#include "sim/projectile.hpp"
#include "blueprints/blueprint_store.hpp"
#include "sim/army_brain.hpp"
#include "sim/line_collider_grid.hpp"
#include "sim/sim_random.hpp"
#include "core/dmath.hpp"
#include "core/test_status.hpp"
#include "sim/collision.hpp"
#include "sim/collision_cells.hpp"
#include "sim/entity_registry.hpp"
#include "sim/flight_math.hpp"
#include "sim/lua_sim.hpp"
#include "sim/pose.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"
#include "map/terrain.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#include <spdlog/spdlog.h>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

namespace osc::sim {

namespace {

constexpr f32 kDegToRad = 0.017453292f;
/// TurnRate's degrees a second as radians a tick, MotionTick's and UpdateTracking's constant.
constexpr f32 kTurnPerTick = 0.0017453292f;

/// `o` spun by `s` in its own frame, each lane summed as MotionTick's (0x0069C3AC).
Quaternion spun(const Quaternion& o, const Quaternion& s) {
    return {s.x * o.w + s.z * o.y + o.x * s.w - s.y * o.z,
            s.y * o.w + s.x * o.z + o.y * s.w - s.z * o.x,
            s.z * o.w + s.y * o.x + o.z * s.w - s.x * o.y,
            s.w * o.w - s.x * o.x - s.y * o.y - s.z * o.z};
}

/// FAF's patch reads the exe's constant by 0.01, a bit above 0.01f.
f32 sweep_beyond(const EntityRegistry& registry) {
    return registry.faf_exe() ? std::bit_cast<f32>(0x3C23D70Bu) : 0.1f;
}

/// The water's height, or Moho's -10000 on a map without
f32 water_line(const map::Terrain* terrain) {
    return terrain && terrain->has_water() ? terrain->water_elevation() : -10000.0f;
}

/// Whether `e` is on Moho's Air layer, as IgnoresAlly tests it: an aircraft in flight, or a
/// projectile above the water.
bool on_air_layer(const Entity& e) {
    if (e.is_unit()) return static_cast<const Unit&>(e).on_air_layer();
    return e.is_projectile() && !static_cast<const Projectile&>(e).in_water;
}

/// ReTargetOnMiss (Moho's Projectile::Impact, after OnImpact): while the target unit it was fired
/// at is still there, the weapon of `launcher` (`weapon`, -1 for none) hears whether the impact on
/// `hit_id` (0: the ground, the water, the air) of `type` struck it.
void report_impact(lua_State* L, EntityRegistry& registry, EntityId launcher, i32 weapon,
                   EntityId fired_at, EntityId hit_id, const char* type) {
    if (weapon < 0 || !registry.find(fired_at)) return;
    Entity* e = registry.find(launcher);
    if (!e || e->destroyed() || !e->is_unit()) return;
    auto& owner = static_cast<Unit&>(*e);
    if (static_cast<size_t>(weapon) >= owner.weapons().size()) return;
    Weapon::TargetMark target;
    target.entity = fired_at;
    owner.weapons()[static_cast<size_t>(weapon)]->note_impact(
        owner, impact_missed(target, hit_id ? registry.find(hit_id) : nullptr, type, true),
        registry, get_sim(L));
}

/// Moho's CHeightField::GetNormal (faf-re STIMap.cpp, 0x0069A620): the gradient of the ground's
/// height half a unit either side of (x, z), normalized.
Vector3 ground_normal(const map::Terrain& terrain, f32 x, f32 z) {
    const f32 top = terrain.get_terrain_height(x, z - 0.5f);
    const f32 left = terrain.get_terrain_height(x - 0.5f, z);
    const f32 right = terrain.get_terrain_height(x + 0.5f, z);
    const f32 bottom = terrain.get_terrain_height(x, z + 0.5f);
    Vector3 n{left - right, 1.0f, top - bottom};
    const f32 length = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
    return {n.x / length, n.y / length, n.z / length};
}

bool same_bits(f32 a, f32 b) {
    return std::bit_cast<u32>(a) == std::bit_cast<u32>(b);
}

bool same_vec3_bits(const Vector3& a, const Vector3& b) {
    return same_bits(a.x, b.x) && same_bits(a.y, b.y) && same_bits(a.z, b.z);
}

bool same_quat_bits(const Quaternion& a, const Quaternion& b) {
    return same_bits(a.x, b.x) && same_bits(a.y, b.y) && same_bits(a.z, b.z) && same_bits(a.w, b.w);
}

bool fast_enemy_mask_for(const SimState* sim, i32 army, u32& out_mask) {
    if (!sim || army < 0 || static_cast<size_t>(army) >= sim->army_count() ||
        sim->army_count() > 32) {
        return false;
    }
    if (const ArmyBrain* brain = sim->army_at(static_cast<size_t>(army))) {
        out_mask = brain->enemy_mask();
        return true;
    }
    return false;
}

bool aabb_rejects_segment(const Entity& e, f32 seg_min_x, f32 seg_max_x, f32 seg_min_y,
                          f32 seg_max_y, f32 seg_min_z, f32 seg_max_z) {
    if (!e.has_reliable_world_aabb_y()) return false;
    Vector3 bmin, bmax;
    if (!e.cached_world_aabb(bmin, bmax)) return false;
    const f32 pad_x = 1e-3f * (1.0f + (bmax.x - bmin.x));
    const f32 pad_y = 1e-3f * (1.0f + (bmax.y - bmin.y));
    const f32 pad_z = 1e-3f * (1.0f + (bmax.z - bmin.z));
    return bmax.x + pad_x < seg_min_x || bmin.x - pad_x > seg_max_x || bmax.y + pad_y < seg_min_y ||
           bmin.y - pad_y > seg_max_y || bmax.z + pad_z < seg_min_z || bmin.z - pad_z > seg_max_z;
}

Vector3 lerp_vec3(const Vector3& a, const Vector3& b, f32 t) {
    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t};
}

/// Moho's CheckCollision finds no ground past the map's edge. FAF's exe carries the edge's height
/// on outwards (FA-Binary-Patches section/Fixes/ProjectileMapEdgeCollision.cpp).
std::optional<GroundHit> ground_hit(const map::Heightmap& ground, const Vector3& from,
                                    const Vector3& to, bool faf) {
    const map::Segment step = map::segment(from.x, from.y, from.z, to.x, to.y, to.z);
    const f32 moved = step.extent * 2.0f;
    if (const auto hit = ground.intersect(step)) {
        return GroundHit{{hit->x, hit->y, hit->z}, hit->distance, hit->distance / moved};
    }
    if (!faf || (to.x >= 0.0f && to.z >= 0.0f && to.x <= static_cast<f32>(ground.map_width()) &&
                 to.z <= static_cast<f32>(ground.map_height()))) {
        return std::nullopt;
    }
    const f32 edge = ground.get_height(to.x, to.z);
    if (!(edge > to.y)) {
        return std::nullopt;
    }
    const f32 t = from.y > edge ? (from.y - edge) / (from.y - to.y) : 0.0f;
    return GroundHit{
        {(to.x - from.x) * t + from.x, edge, (to.z - from.z) * t + from.z}, t * moved, t};
}

} // namespace

bool ProjectileFlightInputs::exact_equals(const ProjectileFlightInputs& o) const {
    return flags == o.flags && army == o.army && launcher_id == o.launcher_id &&
           target_entity_id == o.target_entity_id && target_point == o.target_point &&
           zig_zag_next_tick == o.zig_zag_next_tick && same_vec3_bits(from, o.from) &&
           same_quat_bits(facing, o.facing) && same_vec3_bits(velocity, o.velocity) &&
           same_vec3_bits(angular_velocity, o.angular_velocity) &&
           same_vec3_bits(target_position, o.target_position) &&
           same_vec3_bits(zig_zag_offset, o.zig_zag_offset) &&
           same_bits(max_zig_zag, o.max_zig_zag) && same_bits(zig_zag_freq, o.zig_zag_freq) &&
           same_bits(acceleration, o.acceleration) &&
           same_bits(ballistic_accel, o.ballistic_accel) && same_bits(max_speed, o.max_speed) &&
           same_bits(turn_rate, o.turn_rate) &&
           same_bits(detonate_above_height, o.detonate_above_height) &&
           same_bits(detonate_below_height, o.detonate_below_height) &&
           same_bits(detonate_above_override, o.detonate_above_override) &&
           same_bits(detonate_below_override, o.detonate_below_override);
}

ProjectileFlightInputs Projectile::capture_flight_inputs() const {
    ProjectileFlightInputs in;
    in.from = pending_position();
    in.facing = pending_orientation();
    in.velocity = velocity;
    in.angular_velocity = angular_velocity;
    in.acceleration = acceleration;
    in.ballistic_accel = ballistic_accel;
    in.max_speed = max_speed;
    in.turn_rate = turn_rate;
    in.detonate_above_height = detonate_above_height;
    in.detonate_below_height = detonate_below_height;
    in.detonate_above_override = detonate_above_override;
    in.detonate_below_override = detonate_below_override;
    in.target_position = target_position;
    in.zig_zag_offset = zig_zag_offset;
    in.max_zig_zag = max_zig_zag;
    in.zig_zag_freq = zig_zag_freq;
    in.target_point = target_point;
    in.zig_zag_next_tick = zig_zag_next_tick;
    in.launcher_id = launcher_id;
    in.target_entity_id = target_entity_id;
    in.army = army();
    in.flags = static_cast<u16>((velocity_align ? 1u : 0u) | (stay_upright ? 2u : 0u) |
                                (stay_underwater ? 4u : 0u) | (in_water ? 8u : 0u) |
                                (collide_surface ? 16u : 0u) | (collide_entity ? 32u : 0u) |
                                (destroy_on_water ? 64u : 0u) | (ignores_ally ? 128u : 0u) |
                                (tracking ? 256u : 0u) | (lead_target ? 512u : 0u) |
                                (keep_last_aim ? 1024u : 0u) | (has_target_position ? 2048u : 0u));
    return in;
}

// Helper: push a Vector3 as {[1]=x, [2]=y, [3]=z}
static void push_vec3(lua_State* L, const Vector3& v) {
    lua_newtable(L);
    lua_pushnumber(L, 1);
    lua_pushnumber(L, v.x);
    lua_settable(L, -3);
    lua_pushnumber(L, 2);
    lua_pushnumber(L, v.y);
    lua_settable(L, -3);
    lua_pushnumber(L, 3);
    lua_pushnumber(L, v.z);
    lua_settable(L, -3);
}

void Projectile::set_lifetime(f32 seconds, u32 now) {
    lifetime_end = now + static_cast<u32>(std::llrintf(seconds * 10.0f));
}

bool Projectile::speculate_step(f64 dt, u32 tick, const EntityRegistry& registry,
                                const SimState* sim, const map::Terrain* terrain,
                                const LineColliderGrid* line_grid, u64 snapshot_epoch,
                                ProjectileSpeculativeStep& out) const {
    out.valid = false;
    if (!can_speculate_step(tick)) return false;
    if (sim && sim->army_count() > 32) return false;

    out.inputs = capture_flight_inputs();
    out.snapshot_epoch = snapshot_epoch;
    out.assumed_enemy_mask = 0;
    out.checked_enemy_mask = false;
    out.next_target_position = target_position;
    out.next_has_target_position = has_target_position;
    out.has_spec_target_entity = false;
    out.spec_target_pos = {};
    out.spec_has_target_vel = false;
    out.spec_target_vel = {};
    out.ground.reset();
    out.has_water_crossing = false;
    out.sweep_min = {};
    out.sweep_max = {};
    out.hit_count = 0;
    out.hits_overflowed = false;
    out.has_detonate_burst = false;

    const auto step = static_cast<f32>(dt);
    const Vector3 start_velocity = velocity;
    Vector3 vel = velocity;
    const Vector3 from = pending_position();
    Quaternion facing = pending_orientation();
    Vector3 ang_vel = angular_velocity;

    const auto thrust = [&] {
        const Vector3 ahead = forward_of(facing);
        vel.x += ahead.x * acceleration * step;
        vel.y += ahead.y * acceleration * step;
        vel.z += ahead.z * acceleration * step;
    };

    if (!tracking) {
        vel.y += ballistic_accel * step;
        thrust();
        if (velocity_align) {
            facing = turned_toward(facing, vel, turn_rate * kTurnPerTick);
        }
    } else {
        // Pure read-only mirror of Projectile::steer (skipping OnLostTarget and RNG zig-zag ticks).
        bool has_target = has_target_position;
        Vector3 resolved_target_pos = target_position;
        const Entity* target = nullptr;
        if (target_entity_id) {
            target = registry.find(target_entity_id);
            if (!target || target->destroyed()) {
                // Would invoke OnLostTarget Lua script; handle serially.
                return false;
            }
            resolved_target_pos = target->is_unit()
                                      ? static_cast<const Unit*>(target)->target_point(target_point)
                                      : collision_centre(*target);
            out.has_spec_target_entity = true;
            out.spec_target_pos = resolved_target_pos;
            out.next_target_position = resolved_target_pos;
            out.next_has_target_position = true;
            has_target = true;
        }
        if (!has_target) {
            return false;
        }
        Vector3 aim = resolved_target_pos;
        if (lead_target && max_speed > 0.0f && target) {
            const Vector3 v = target->is_unit() ? static_cast<const Unit*>(target)->velocity()
                              : target->is_projectile()
                                  ? static_cast<const Projectile*>(target)->velocity
                                  : Vector3{};
            out.spec_has_target_vel = true;
            out.spec_target_vel = v;
            const Vector3 aim0 = aim;
            const auto lead_from = [&](const Vector3& at) {
                const f32 dx = from.x - at.x, dy = from.y - at.y, dz = from.z - at.z;
                const f32 t = std::sqrt(dx * dx + dy * dy + dz * dz) / max_speed;
                return Vector3{aim0.x + v.x * t, aim0.y + v.y * t, aim0.z + v.z * t};
            };
            aim = lead_from(lead_from(aim0));
        }
        const f32 water = water_line(terrain);
        if (stay_underwater) aim.y = std::min(aim.y, water - 0.25f);
        Vector3 toward{aim.x - from.x, aim.y - from.y, aim.z - from.z};
        if (max_zig_zag > 0.0f && zig_zag_freq > 0.0f) {
            // zig_zag_next_tick > tick guaranteed by can_speculate_step(tick).
            const f32 dist =
                std::sqrt(toward.x * toward.x + toward.y * toward.y + toward.z * toward.z);
            const f32 blend = std::min(dist / max_zig_zag, 1.0f);
            const Vector3 dir = dist > 0.0f
                                    ? Vector3{toward.x / dist, toward.y / dist, toward.z / dist}
                                    : Vector3{};
            const f32 jx = from.x + dir.x * max_speed + zig_zag_offset.x * blend;
            const f32 jz = from.z + dir.z * max_speed + zig_zag_offset.z * blend;
            const f32 base_y = from.y + dir.y * max_speed;
            f32 jy = base_y + zig_zag_offset.y * blend;
            const f32 ground = (terrain ? terrain->get_terrain_height(jx, jz) : 0.0f) + 0.5f;
            jy = std::max(jy, std::max(base_y, ground));
            if (!stay_underwater) jy = std::max(jy, std::min(base_y, water + 0.5f));
            toward = {jx - from.x, jy - from.y, jz - from.z};
        }
        facing = turned_toward(facing, toward, turn_rate * kTurnPerTick);
        if (stay_underwater && in_water) {
            const Vector3 ahead = forward_of(facing);
            if (ahead.y > 0.0f) {
                const f32 t = (water - from.y) / ahead.y;
                if (t < 1.0f) {
                    Vector3 clipped{ahead.x, ahead.y * t, ahead.z};
                    const f32 len_sq =
                        clipped.x * clipped.x + clipped.y * clipped.y + clipped.z * clipped.z;
                    if (len_sq < 1.0e-6f && len_sq > 0.0f) {
                        const f32 len = std::sqrt(len_sq);
                        clipped = {clipped.x / len, clipped.y / len, clipped.z / len};
                    }
                    facing = coords_orient(clipped);
                }
            }
        }
        if (velocity_align) {
            const Vector3 ahead = forward_of(facing);
            const f32 len_sq = ahead.x * ahead.x + ahead.y * ahead.y + ahead.z * ahead.z;
            const f32 along = len_sq > 0.0f
                                  ? (vel.x * ahead.x + vel.y * ahead.y + vel.z * ahead.z) / len_sq
                                  : 0.0f;
            vel = {ahead.x * along, ahead.y * along, ahead.z * along};
        }
        thrust();
    }

    if (max_speed != 0.0f) {
        const f32 speed = std::sqrt(vel.x * vel.x + vel.y * vel.y + vel.z * vel.z);
        if (speed > max_speed) {
            const f32 cut = max_speed / speed;
            vel = {vel.x * cut, vel.y * cut, vel.z * cut};
        }
    }
    if (stay_upright) facing = coords_orient_moho(forward_moho(facing));

    Vector3 pos = from;
    pos.x += (vel.x + start_velocity.x) * step * 0.5f;
    pos.y += (vel.y + start_velocity.y) * step * 0.5f;
    pos.z += (vel.z + start_velocity.z) * step * 0.5f;

    const f32 spin_sq = ang_vel.x * ang_vel.x + ang_vel.y * ang_vel.y + ang_vel.z * ang_vel.z;
    if (spin_sq > 0.0f) {
        if (velocity_align || tracking || stay_upright) {
            const f32 rate = std::sqrt(spin_sq);
            ang_vel =
                velocity_align || tracking ? Vector3{0.0f, 0.0f, rate} : Vector3{0.0f, rate, 0.0f};
        }
        facing =
            spun(facing,
                 quat_from_axis_angle_moho({ang_vel.x * step, ang_vel.y * step, ang_vel.z * step}));
    }

    if (stay_underwater && in_water && terrain && pos.y > terrain->water_elevation() - 0.01f) {
        pos.y = terrain->water_elevation() - 0.01f;
    }

    out.next_velocity = vel;
    out.next_pos = pos;
    out.next_facing = facing;
    out.next_angular_velocity = ang_vel;
    if (collide_entity &&
        (segment3(from, pos).extent * 2.0f < 0.01f || aims_at_shapeless_projectile(registry))) {
        return false;
    }

    if (terrain && collide_surface) {
        const f32 water = terrain->water_elevation();
        if (terrain->has_water() && ((in_water && pos.y > water) || (!in_water && water > pos.y))) {
            out.has_water_crossing = true;
        } else {
            out.ground = ground_hit(terrain->heightmap(), from, pos, registry.faf_exe());
        }
    }

    if (!out.has_water_crossing && collide_entity) {
        const f32 kSweepBeyond = sweep_beyond(registry);
        const Vector3 d{pos.x - from.x, pos.y - from.y, pos.z - from.z};
        const Vector3 start{from.x - d.x * kSweepBeyond, from.y - d.y * kSweepBeyond,
                            from.z - d.z * kSweepBeyond};
        const Vector3 end{pos.x + d.x * kSweepBeyond, pos.y + d.y * kSweepBeyond,
                          pos.z + d.z * kSweepBeyond};
        const f32 moved = segment3(from, pos).extent * 2.0f;
        out.moved = moved;

        const f32 seg_min_x = std::min(start.x, end.x);
        const f32 seg_max_x = std::max(start.x, end.x);
        const f32 seg_min_y = std::min(start.y, end.y);
        const f32 seg_max_y = std::max(start.y, end.y);
        const f32 seg_min_z = std::min(start.z, end.z);
        const f32 seg_max_z = std::max(start.z, end.z);
        out.sweep_min = {seg_min_x, seg_min_y, seg_min_z};
        out.sweep_max = {seg_max_x, seg_max_y, seg_max_z};

        const bool passes_allies = ignores_ally && army() >= 0;
        u32 fast_enemy_mask = 0;
        const bool use_fast_enemy_mask =
            passes_allies && fast_enemy_mask_for(sim, army(), fast_enemy_mask);
        if (use_fast_enemy_mask) {
            out.assumed_enemy_mask = fast_enemy_mask;
            out.checked_enemy_mask = true;
        }
        const auto not_enemy = [&](i32 other) {
            if (other < 0) return true;
            if (use_fast_enemy_mask && static_cast<u32>(other) < 32u) {
                return ((fast_enemy_mask >> static_cast<u32>(other)) & 1u) == 0;
            }
            return sim ? !sim->is_enemy(army(), other) : other == army();
        };

        const auto test_candidate = [&](const Entity* e) {
            if (!e || e->destroyed()) return;
            const EntityId id = e->entity_id();
            if (id == entity_id() || (id == launcher_id && e->is_unit())) {
                return;
            }
            if (e->is_unit() && static_cast<const Unit*>(e)->transport_id()) return;
            if (passes_allies && id != target_entity_id && on_air_layer(*e) &&
                not_enemy(e->army())) {
                return;
            }
            if (aabb_rejects_segment(*e, seg_min_x, seg_max_x, seg_min_y, seg_max_y, seg_min_z,
                                     seg_max_z)) {
                return;
            }
            const auto contact =
                line_contact(e->collision_shape(), e->position(), e->orientation(), start, end);
            if (contact && (!out.ground || out.ground->interpolation * moved > contact->distance)) {
                if (out.hit_count < ProjectileSpeculativeStep::kMaxInlineHits) {
                    out.hits[out.hit_count++] = {contact->distance, id, contact->at};
                } else {
                    out.hits_overflowed = true;
                }
            }
        };

        if (line_grid && line_grid->initialized()) {
            thread_local std::vector<Entity*> ptr_candidates;
            line_grid->collect_along_segment_y(start.x, start.y, start.z, end.x, end.y, end.z,
                                               ptr_candidates);
            for (const Entity* e : ptr_candidates) {
                test_candidate(e);
            }
        } else {
            thread_local std::vector<EntityId> id_candidates;
            registry.collect_line_colliders(start.x, start.z, end.x, end.z, id_candidates);
            for (const EntityId id : id_candidates) {
                if (id == entity_id()) {
                    continue;
                }
                test_candidate(registry.find(id));
            }
        }
        if (!out.hits_overflowed && out.hit_count > 1) {
            std::sort(out.hits.begin(), out.hits.begin() + out.hit_count);
        }
    }

    if (!out.has_water_crossing && !out.hits_overflowed && out.hit_count == 0) {
        if (auto burst = detonate_band(from, pos, terrain)) {
            out.has_detonate_burst = true;
            out.detonate_at = burst->at;
            out.detonate_interpolation = burst->interpolation;
        }
    }

    out.valid = true;
    return true;
}

void Projectile::update(f64 dt, EntityRegistry& registry, lua_State* L, const map::Terrain* terrain,
                        u32 tick, const LineColliderGrid* line_grid,
                        const ProjectileSpeculativeStep* spec, u64 cur_proj_epoch,
                        bool spec_delta_verified) {
    // Moho's MotionTick: a hit its last step found impacts now, in place of a step. Its Impact
    // (0x0069DEC0) only clears the impact after OnImpact: a shot its script spares steps on from
    // where it struck the next tick, as any other.
    if (impact_waiting()) {
        Entity* hit = impact_entity_id ? registry.find(impact_entity_id) : nullptr;
        const std::string type = impact_kind;
        impact_interpolation = -1.0f;
        impact_entity_id = EntityId();
        impact_kind.clear();
        on_impact(L, hit && !hit->destroyed() ? hit : nullptr, registry, terrain, type.c_str());
        return;
    }
    if (launch_tick == 0) {
        launch_tick = tick;
        launch_position = pending_position();
        launch_orientation = pending_orientation();
    }
    if (spec && spec->valid && !bounce_pending && !parent_entity_id() &&
        !(collide_entity && aims_at_shapeless_projectile(registry)) &&
        (spec_delta_verified || spec->snapshot_epoch == cur_proj_epoch) &&
        !(tracking && max_zig_zag > 0.0f && zig_zag_freq > 0.0f && zig_zag_next_tick <= tick)) {
        bool enemy_mask_ok = true;
        if (spec->checked_enemy_mask) {
            u32 cur_mask = 0;
            const SimState* sim_ptr = sim_state() ? sim_state() : (L ? get_sim(L) : nullptr);
            enemy_mask_ok = fast_enemy_mask_for(sim_ptr, army(), cur_mask) &&
                            cur_mask == spec->assumed_enemy_mask;
        }
        bool tracking_target_ok = true;
        if (tracking && spec->has_spec_target_entity) {
            const Entity* target = target_entity_id ? registry.find(target_entity_id) : nullptr;
            if (!target || target->destroyed()) {
                tracking_target_ok = false;
            } else {
                const Vector3 cur_pos =
                    target->is_unit() ? static_cast<const Unit*>(target)->target_point(target_point)
                                      : collision_centre(*target);
                if (!same_vec3_bits(cur_pos, spec->spec_target_pos)) {
                    tracking_target_ok = false;
                } else if (spec->spec_has_target_vel) {
                    const Vector3 cur_vel =
                        target->is_unit()         ? static_cast<const Unit*>(target)->velocity()
                        : target->is_projectile() ? static_cast<const Projectile*>(target)->velocity
                                                  : Vector3{};
                    if (!same_vec3_bits(cur_vel, spec->spec_target_vel)) {
                        tracking_target_ok = false;
                    }
                }
            }
        }
        if (enemy_mask_ok && tracking_target_ok &&
            spec->inputs.exact_equals(capture_flight_inputs())) {
            const Vector3 from = pending_position();
            const Vector3 pos = spec->next_pos;
            if (tracking && spec->has_spec_target_entity) {
                target_position = spec->next_target_position;
                has_target_position = spec->next_has_target_position;
            }
            velocity = spec->next_velocity;
            angular_velocity = spec->next_angular_velocity;
            set_position(pos);
            set_orientation(spec->next_facing);
            set_pending_velocity_scale(1.0f);
            if (scale_velocity.x != 0 || scale_velocity.y != 0 || scale_velocity.z != 0) {
                const auto grown = [dt](f32 s, f32 v) {
                    return std::max(0.0f, s + v * static_cast<f32>(dt));
                };
                set_scale(grown(scale_x(), scale_velocity.x), grown(scale_y(), scale_velocity.y),
                          grown(scale_z(), scale_velocity.z));
            }

            std::optional<PathImpact> impact;
            if (spec->has_water_crossing || spec->hits_overflowed) {
                impact = collide(from, registry, L, terrain, line_grid);
            } else {
                for (u8 i = 0; i < spec->hit_count; ++i) {
                    const ProjectileLineHit& hit = spec->hits[i];
                    Entity* e = registry.find(hit.id);
                    if (!e || e->destroyed()) continue;
                    if (!collision_allowed(L, registry, *e)) continue;
                    e = registry.find(hit.id);
                    if (!e || e->destroyed()) continue;
                    impact = PathImpact{hit.at, hit.distance / spec->moved, e, nullptr};
                    break;
                }
                if (destroyed() || !in_registry()) return;
                if (!impact && spec->ground) {
                    impact = PathImpact{spec->ground->at, spec->ground->interpolation, nullptr,
                                        "Terrain"};
                }
                if (spec->hit_count > 0) {
                    impact = with_detonate_band(from, terrain, impact);
                } else if (spec->has_detonate_burst) {
                    impact =
                        PathImpact{spec->detonate_at, spec->detonate_interpolation, nullptr, "Air"};
                }
            }
            if (destroyed() || !in_registry()) return;
            if (impact) {
                record_impact(impact->at, impact->interpolation, impact->hit, impact->type,
                              terrain);
                return;
            }
            if (tick >= lifetime_end) {
                const bool under =
                    terrain && terrain->has_water() && pos.y < terrain->water_elevation();
                record_impact(pos, 1.0f, nullptr, under ? "Underwater" : "Air", terrain);
            }
            return;
        }
    }
    if (bounce_pending) {
        velocity = bounce_velocity;
        bounce_pending = false;
    }

    // Moho's MotionTick (faf-re Projectile.cpp): a shot thrusts the way it
    // faces. One that doesn't track falls (Moho runs the ballistic step only
    // `if (!mTrackTarget)`: FAF's torpedoes say UseGravity and sank to the
    // seabed under their sub), and with VelocityAlign turns after its
    // velocity; one that tracks turns toward its target first
    // (UpdateTracking). Its speed is capped, and it moves by the mean of its
    // old and new velocity (a shell's fall stays on the parabola its launch
    // angle was solved for).
    const auto step = static_cast<f32>(dt);
    const Vector3 start_velocity = velocity;
    const Vector3 from = pending_position();
    Quaternion facing = pending_orientation();
    const auto thrust = [&] {
        const Vector3 ahead = forward_of(facing);
        velocity.x += ahead.x * acceleration * step;
        velocity.y += ahead.y * acceleration * step;
        velocity.z += ahead.z * acceleration * step;
    };
    if (!tracking) {
        velocity.y += ballistic_accel * step;
        thrust();
        if (velocity_align) {
            facing = turned_toward(facing, velocity, turn_rate * kTurnPerTick);
        }
    } else {
        if (!steer(facing, registry, L, terrain, tick)) return; // its script destroyed it
        thrust();
    }
    if (max_speed != 0.0f) {
        const f32 speed =
            std::sqrt(velocity.x * velocity.x + velocity.y * velocity.y + velocity.z * velocity.z);
        if (speed > max_speed) {
            const f32 cut = max_speed / speed;
            velocity = {velocity.x * cut, velocity.y * cut, velocity.z * cut};
        }
    }
    if (stay_upright) facing = coords_orient_moho(forward_moho(facing));

    auto pos = from;
    pos.x += (velocity.x + start_velocity.x) * step * 0.5f;
    pos.y += (velocity.y + start_velocity.y) * step * 0.5f;
    pos.z += (velocity.z + start_velocity.z) * step * 0.5f;

    // SetLocalAngularVelocity: it spins in its own frame, about its forward
    // axis if it aligns or tracks, its up axis if it stays upright, with the
    // rate it was given.
    const f32 spin_sq = angular_velocity.x * angular_velocity.x +
                        angular_velocity.y * angular_velocity.y +
                        angular_velocity.z * angular_velocity.z;
    if (spin_sq > 0.0f) {
        if (velocity_align || tracking || stay_upright) {
            const f32 rate = std::sqrt(spin_sq);
            angular_velocity =
                velocity_align || tracking ? Vector3{0.0f, 0.0f, rate} : Vector3{0.0f, rate, 0.0f};
        }
        facing = spun(
            facing, quat_from_axis_angle_moho({angular_velocity.x * step, angular_velocity.y * step,
                                               angular_velocity.z * step}));
    }

    // A torpedo in the water stays just under its surface; one above it
    // (launched from a surfaced sub) is free to fall in (Moho clamps only
    // below the water, to a hundredth under).
    if (stay_underwater && in_water && terrain && pos.y > terrain->water_elevation() - 0.01f)
        pos.y = terrain->water_elevation() - 0.01f;
    set_position(pos);
    set_orientation(facing);
    set_pending_velocity_scale(1.0f);

    // SetScaleVelocity: an effect that grows or shrinks as it flies.
    if (scale_velocity.x != 0 || scale_velocity.y != 0 || scale_velocity.z != 0) {
        const auto grown = [dt](f32 s, f32 v) {
            return std::max(0.0f, s + v * static_cast<f32>(dt));
        };
        set_scale(grown(scale_x(), scale_velocity.x), grown(scale_y(), scale_velocity.y),
                  grown(scale_z(), scale_velocity.z));
    }

    std::optional<PathImpact> impact = collide(from, registry, L, terrain, line_grid);
    if (destroyed() || !in_registry()) return;
    if (impact) {
        record_impact(impact->at, impact->interpolation, impact->hit, impact->type, terrain);
        return;
    }

    // Its time up, it bursts where this tick's move took it, an 'Air' (or
    // 'Underwater') impact: Moho's MotionTick tests the lifetime after
    // CheckCollision.
    if (tick >= lifetime_end) {
        const bool under = terrain && terrain->has_water() && pos.y < terrain->water_elevation();
        record_impact(pos, 1.0f, nullptr, under ? "Underwater" : "Air", terrain);
    }
}

bool Projectile::steer(Quaternion& facing, EntityRegistry& registry, lua_State* L,
                       const map::Terrain* terrain, u32 tick) {
    // Its aim: its target's aim spot (a unit's target point, anything
    // else's middle) while it has one, a ground target always. Once its
    // target is gone it has none: the script decides (Projectile.lua's
    // OnLostTarget shortens a homing shot's life) and it stops tracking,
    // steering this once more at the last aim if it was sent at something on
    // the ground or the water.
    bool has_target = has_target_position;
    if (target_entity_id) {
        auto* target = registry.find(target_entity_id);
        if (target && !target->destroyed()) {
            target_position = target->is_unit()
                                  ? static_cast<const Unit*>(target)->target_point(target_point)
                                  : collision_centre(*target);
            has_target_position = true;
            has_target = true;
        } else {
            target_entity_id = EntityId();
            has_target_position = false;
            has_target = false;
        }
    }
    if (!has_target) {
        if (tracking) {
            if (!call_script(L, registry, "OnLostTarget")) return false;
            tracking = false;
        }
        if (!keep_last_aim) return true;
    }
    const Vector3 pos = pending_position();
    Vector3 aim = target_position;

    // LeadTarget: where its target will be by the time it gets there at its
    // top speed, the time found twice over, both times from the aim
    if (lead_target && max_speed > 0.0f && target_entity_id) {
        if (const Entity* target = registry.find(target_entity_id)) {
            const Vector3 v = target->is_unit() ? static_cast<const Unit*>(target)->velocity()
                              : target->is_projectile()
                                  ? static_cast<const Projectile*>(target)->velocity
                                  : Vector3{};
            const Vector3 aim0 = aim;
            const auto lead_from = [&](const Vector3& at) {
                const f32 dx = pos.x - at.x, dy = pos.y - at.y, dz = pos.z - at.z;
                const f32 t = std::sqrt(dx * dx + dy * dy + dz * dz) / max_speed;
                return Vector3{aim0.x + v.x * t, aim0.y + v.y * t, aim0.z + v.z * t};
            };
            aim = lead_from(lead_from(aim0));
        }
    }

    // A torpedo aims at most a quarter under the surface, so one launched
    // above the water dives into it (Moho's underwater aim clamp, M206o).
    const f32 water = water_line(terrain);
    if (stay_underwater) aim.y = std::min(aim.y, water - 0.25f);

    Vector3 toward{aim.x - pos.x, aim.y - pos.y, aim.z - pos.z};

    // Zig-zag: a random offset, redrawn every ZigZagFrequency (in whole
    // ticks), weighted down within MaxZigZag of the aim, on a point its top
    // speed ahead; never under the ground, nor (unless it keeps under) the
    // water.
    if (max_zig_zag > 0.0f && zig_zag_freq > 0.0f) {
        if (zig_zag_next_tick <= tick) {
            SimRandom& rng = registry.sim_random();
            zig_zag_offset.x = rng.range(-max_zig_zag, max_zig_zag);
            zig_zag_offset.y = rng.range(-max_zig_zag, max_zig_zag);
            zig_zag_offset.z = rng.range(-max_zig_zag, max_zig_zag);
            zig_zag_next_tick = tick + static_cast<u32>(static_cast<i32>(zig_zag_freq * 10.0f));
        }
        const f32 dist = std::sqrt(toward.x * toward.x + toward.y * toward.y + toward.z * toward.z);
        const f32 blend = std::min(dist / max_zig_zag, 1.0f);
        const Vector3 dir =
            dist > 0.0f ? Vector3{toward.x / dist, toward.y / dist, toward.z / dist} : Vector3{};
        const f32 jx = pos.x + dir.x * max_speed + zig_zag_offset.x * blend;
        const f32 jz = pos.z + dir.z * max_speed + zig_zag_offset.z * blend;
        const f32 base_y = pos.y + dir.y * max_speed;
        f32 jy = base_y + zig_zag_offset.y * blend;
        const f32 ground = (terrain ? terrain->get_terrain_height(jx, jz) : 0.0f) + 0.5f;
        jy = std::max(jy, std::max(base_y, ground));
        if (!stay_underwater) jy = std::max(jy, std::min(base_y, water + 0.5f));
        toward = {jx - pos.x, jy - pos.y, jz - pos.z};
    }

    // It turns at most TurnRate degrees a second
    facing = turned_toward(facing, toward, turn_rate * kTurnPerTick);

    // Under the water, one rising toward the surface levels off at it
    if (stay_underwater && in_water) {
        const Vector3 ahead = forward_of(facing);
        if (ahead.y > 0.0f) {
            const f32 t = (water - pos.y) / ahead.y;
            if (t < 1.0f) {
                Vector3 clipped{ahead.x, ahead.y * t, ahead.z};
                const f32 len_sq =
                    clipped.x * clipped.x + clipped.y * clipped.y + clipped.z * clipped.z;
                if (len_sq < 1.0e-6f && len_sq > 0.0f) {
                    const f32 len = std::sqrt(len_sq);
                    clipped = {clipped.x / len, clipped.y / len, clipped.z / len};
                }
                facing = coords_orient(clipped);
            }
        }
    }

    // VelocityAlign: what of its velocity lies along its new facing
    if (velocity_align) {
        const Vector3 ahead = forward_of(facing);
        const f32 len_sq = ahead.x * ahead.x + ahead.y * ahead.y + ahead.z * ahead.z;
        const f32 along =
            len_sq > 0.0f
                ? (velocity.x * ahead.x + velocity.y * ahead.y + velocity.z * ahead.z) / len_sq
                : 0.0f;
        velocity = {ahead.x * along, ahead.y * along, ahead.z * along};
    }
    return true;
}

void Projectile::arm_lost_target_aim(const EntityRegistry& registry) {
    // Moho's Projectile constructor: a homing shot sent at something neither
    // in the air nor under the water steers on at where it last was.
    keep_last_aim = false;
    if (!tracking || !target_entity_id) {
        return;
    }
    const Entity* target = registry.find(target_entity_id);
    if (!target || !target->is_unit()) return;
    const std::string layer = static_cast<const Unit*>(target)->layer();
    keep_last_aim = layer != "Air" && layer != "Sub";
}

std::optional<Projectile::PathImpact> Projectile::collide(const Vector3& from,
                                                          EntityRegistry& registry, lua_State* L,
                                                          const map::Terrain* terrain,
                                                          const LineColliderGrid* line_grid) {
    const Vector3 to = pending_position();

    // The surface, with CollideSurface (Moho's CheckCollision): the water, then the ground.
    // Crossing the water's surface changes its layer and tells its script (a torpedo dropped
    // from the air starts tracking as it enters): retail's first, whatever else the step meets;
    // FAF's patched exe last, and not if the ground came first (FA-Binary-Patches
    // hooks/FixCollisions.cpp). A shell that DestroyOnWater ends where it crosses, as it goes
    // in (retail) or either way (FAF's); the ground, if nearer, instead.
    const f32 moved = segment3(from, to).extent * 2.0f;
    std::optional<PathImpact> surface;
    if (terrain && collide_surface) {
        const bool faf = registry.faf_exe();
        const f32 water = terrain->water_elevation();
        enum class Crossing : u8 { None, Enter, Exit };
        Crossing crossing = Crossing::None;
        if (terrain->has_water()) {
            if (in_water) {
                if (to.y > water) crossing = Crossing::Exit;
            } else if (water > to.y) {
                crossing = Crossing::Enter;
            }
        }
        const auto change_layer = [&] {
            const char* was = layer();
            in_water = crossing == Crossing::Enter;
            if (SimState* s = sim_state()) {
                s->note_proj_collider_changed(*this);
                s->bump_target_world_epoch();
            }
            return tell_layer_change(L, registry, was) &&
                   call_script(L, registry, in_water ? "OnEnterWater" : "OnExitWater");
        };
        if (crossing != Crossing::None && !faf && !change_layer()) return std::nullopt;
        // Where the step's line from where it was meets the water's plane (where it was, if level
        // with it). One behind the step's start ends nothing: Moho's interpolation there, below 0,
        // is no impact.
        f32 water_distance = 0.0f;
        if (crossing != Crossing::None) {
            PathImpact met{from, 0.0f, nullptr, "Water"};
            const Vector3 way = normalized_moho({to.x - from.x, to.y - from.y, to.z - from.z});
            if (way.y != 0.0f) {
                water_distance = (water - from.y) / way.y;
                met.at = {from.x + way.x * water_distance, from.y + way.y * water_distance,
                          from.z + way.z * water_distance};
                met.interpolation = water_distance / moved;
            }
            if (destroy_on_water && (faf || crossing == Crossing::Enter) &&
                met.interpolation >= 0.0f) {
                surface = met;
            }
        }
        bool ground_first = false;
        if (const auto hit = ground_hit(terrain->heightmap(), from, to, faf);
            hit && (!surface || surface->interpolation * moved > hit->distance)) {
            surface = PathImpact{hit->at, hit->interpolation, nullptr, "Terrain"};
            ground_first = !(hit->distance > water_distance);
        }
        if (crossing != Crossing::None && faf && !ground_first && !change_layer()) {
            return std::nullopt;
        }
    }

    if (collide_entity && aims_at_shapeless_projectile(registry)) {
        if (auto met = meet_shapeless_target(*registry.find(target_entity_id), from, registry, L)) {
            return met;
        }
        return surface;
    }

    // What it meets on the way, nearest first, each asked again every tick. Retail's
    // CheckCollision sweeps a tenth of the step past each end (0.1 at 0x00E4F714), FAF's patched
    // exe a hundredth (FixCollisions), and measures the hit from the swept line's start. Its
    // gathers take no prop (GetEntityCollisionsInLine; mask 0xD00 for a short step's sphere,
    // Steam's exe 0x6A434E): a shot passes rocks, trees and wrecks unasked, and only a blast's
    // DamageArea reaches them.
    std::optional<PathImpact> impact = surface;
    if (collide_entity && moved < 0.01f) {
        if (!surface) {
            if (auto hit = short_step_hit(from, registry, L)) {
                return hit;
            }
        }
    } else if (collide_entity) {
        const f32 kSweepBeyond = sweep_beyond(registry);
        const Vector3 d{to.x - from.x, to.y - from.y, to.z - from.z};
        const Vector3 start{from.x - d.x * kSweepBeyond, from.y - d.y * kSweepBeyond,
                            from.z - d.z * kSweepBeyond};
        const Vector3 end{to.x + d.x * kSweepBeyond, to.y + d.y * kSweepBeyond,
                          to.z + d.z * kSweepBeyond};
        const f32 seg_min_x = std::min(start.x, end.x);
        const f32 seg_max_x = std::max(start.x, end.x);
        const f32 seg_min_y = std::min(start.y, end.y);
        const f32 seg_max_y = std::max(start.y, end.y);
        const f32 seg_min_z = std::min(start.z, end.z);
        const f32 seg_max_z = std::max(start.z, end.z);

        // IgnoresAlly (Moho's CheckCollision, Steam's exe 0x006A468D): a shot that has it goes
        // through what is on the Air layer and isn't its army's enemy, its target apart, before
        // any script is asked. Moho's IsEnemy is no for an entity of no army; with no sim to
        // ask, only its own army isn't.
        const bool passes_allies = ignores_ally && army() >= 0;
        const SimState* sim_ptr = sim_state() ? sim_state() : (L ? get_sim(L) : nullptr);
        u32 fast_enemy_mask = 0;
        const bool use_fast_enemy_mask =
            passes_allies && fast_enemy_mask_for(sim_ptr, army(), fast_enemy_mask);
        const auto not_enemy = [&](i32 other) {
            if (other < 0) return true;
            if (use_fast_enemy_mask && static_cast<u32>(other) < 32u) {
                return ((fast_enemy_mask >> static_cast<u32>(other)) & 1u) == 0;
            }
            return sim_ptr ? !sim_ptr->is_enemy(army(), other) : other == army();
        };

        // `hits` spans Lua `OnCollisionCheck` callbacks below, so keep it on the
        // stack (small-buffer fast path) with a local overflow vector for safety.
        constexpr size_t kInlineHits = 16;
        std::array<ProjectileLineHit, kInlineHits> inline_hits;
        size_t inline_count = 0;
        std::vector<ProjectileLineHit> overflow_hits;

        const auto test_candidate = [&](const Entity* e) {
            if (!e || e->destroyed()) return;
            const EntityId id = e->entity_id();
            if (id == entity_id() || (id == launcher_id && e->is_unit())) {
                return;
            }
            // A corpse is in the way (Moho's CheckCollision); a unit in a hold isn't.
            if (e->is_unit() && static_cast<const Unit*>(e)->transport_id()) {
                return;
            }
            if (passes_allies && id != target_entity_id && on_air_layer(*e) &&
                not_enemy(e->army())) {
                return;
            }
            if (aabb_rejects_segment(*e, seg_min_x, seg_max_x, seg_min_y, seg_max_y, seg_min_z,
                                     seg_max_z)) {
                return;
            }
            const auto contact =
                line_contact(e->collision_shape(), e->position(), e->orientation(), start, end);
            if (contact && (!surface || surface->interpolation * moved > contact->distance)) {
                const ProjectileLineHit hit{contact->distance, id, contact->at};
                if (overflow_hits.empty() && inline_count < kInlineHits) {
                    inline_hits[inline_count++] = hit;
                } else {
                    if (overflow_hits.empty()) {
                        overflow_hits.reserve(kInlineHits * 2);
                        overflow_hits.assign(inline_hits.begin(),
                                             inline_hits.begin() + inline_count);
                    }
                    overflow_hits.push_back(hit);
                }
            }
        };

        // Scratch candidate buffers are completely consumed before any Lua `OnCollisionCheck`
        // callback runs, so reusing a thread-local buffer is re-entrancy safe.
        if (line_grid && line_grid->initialized()) {
            thread_local std::vector<Entity*> ptr_candidates;
            line_grid->collect_along_segment_y(start.x, start.y, start.z, end.x, end.y, end.z,
                                               ptr_candidates);
            for (const Entity* e : ptr_candidates) {
                test_candidate(e);
            }
        } else {
            thread_local std::vector<EntityId> candidates;
            registry.collect_line_colliders(start.x, start.z, end.x, end.z, candidates);
            for (const EntityId id : candidates) {
                if (id == entity_id()) {
                    continue;
                }
                test_candidate(registry.find(id));
            }
        }
        auto* hit_begin = overflow_hits.empty() ? inline_hits.data() : overflow_hits.data();
        const size_t hit_count = overflow_hits.empty() ? inline_count : overflow_hits.size();
        if (hit_count > 1) {
            std::sort(hit_begin, hit_begin + hit_count);
        }
        for (size_t i = 0; i < hit_count; ++i) {
            const ProjectileLineHit hit = hit_begin[i];
            Entity* e = registry.find(hit.id);
            if (!e || e->destroyed()) continue;
            if (!collision_allowed(L, registry, *e)) continue;
            e = registry.find(hit.id);
            if (!e || e->destroyed()) continue;
            impact = PathImpact{hit.at, hit.distance / moved, e, nullptr};
            break;
        }
    }
    return with_detonate_band(from, terrain, impact);
}

bool Projectile::aims_at_shapeless_projectile(const EntityRegistry& registry) const {
    const Entity* target = target_entity_id ? registry.find(target_entity_id) : nullptr;
    return target && target->is_projectile() &&
           target->collision_shape().type == CollisionShapeType::NONE;
}

std::optional<Projectile::PathImpact> Projectile::meet_shapeless_target(Entity& target,
                                                                        const Vector3& from,
                                                                        EntityRegistry& registry,
                                                                        lua_State* L) {
    const Vector3 to = pending_position();
    const Segment3 step = segment3(from, to);
    const Vector3& at = target.position();
    const Vector3& dir = step.direction;
    const f32 along = (dir.x * (at.x - step.origin.x) + dir.y * (at.y - step.origin.y)) +
                      dir.z * (at.z - step.origin.z);
    const f32 t = -step.extent < along ? (along < step.extent ? along : step.extent) : -step.extent;
    const Vector3 closest{step.origin.x + t * dir.x, step.origin.y + t * dir.y,
                          step.origin.z + t * dir.z};
    const Vector3 gap{closest.x - at.x, closest.y - at.y, closest.z - at.z};
    const f32 apart = (gap.x * gap.x + gap.y * gap.y) + gap.z * gap.z;
    const Vector3 v = static_cast<const Projectile&>(target).frame_velocity();
    const f32 reach = ((v.x * v.x + v.y * v.y) + v.z * v.z) + 0.5f;
    if (!(reach >= apart) || !collision_allowed(L, registry, target)) {
        return std::nullopt;
    }
    const Vector3 in{closest.x - from.x, closest.y - from.y, closest.z - from.z};
    const Vector3 span{to.x - from.x, to.y - from.y, to.z - from.z};
    f32 f = std::sqrt(((in.x * in.x + in.y * in.y) + in.z * in.z) /
                      ((span.x * span.x + span.y * span.y) + span.z * span.z));
    f = 1.0f > f ? f : 1.0f;
    if (0.0f > f) {
        f = 0.0f;
    }
    return PathImpact{to, f, &target, "Projectile"};
}

std::optional<Projectile::PathImpact>
Projectile::short_step_hit(const Vector3& from, EntityRegistry& registry, lua_State* L) {
    std::vector<EntityId> met;
    const auto gather = [&](const Entity& e) {
        if (collides_sphere(e, from, 1.0f)) {
            met.push_back(e.entity_id());
        }
    };
    if (const CollisionCells& cells = registry.collision_cells(); cells.initialized()) {
        cells.for_each_in_rect(
            CollisionCells::box_rect(from.x - 1.0f, from.z - 1.0f, from.x + 1.0f, from.z + 1.0f),
            true, false, true, gather);
    } else {
        std::vector<EntityId> near;
        registry.collect_line_colliders(from.x - 1.0f, from.z - 1.0f, from.x + 1.0f, from.z + 1.0f,
                                        near);
        for (const EntityId id : near) {
            if (const Entity* e = registry.find(id)) {
                gather(*e);
            }
        }
    }
    const Entity* launcher = launcher_id ? registry.find(launcher_id) : nullptr;
    for (const EntityId id : met) {
        Entity* e = registry.find(id);
        if (!e || e == this || (e->is_unit() ? e : nullptr) == launcher) {
            continue;
        }
        if (e->is_unit() && static_cast<const Unit*>(e)->transport_id()) {
            continue;
        }
        if (collision_allowed(L, registry, *e)) {
            return PathImpact{from, 0.0f, e, nullptr};
        }
    }
    return std::nullopt;
}

std::optional<Projectile::PathImpact>
Projectile::with_detonate_band(const Vector3& from, const map::Terrain* terrain,
                               const std::optional<PathImpact>& impact) const {
    auto burst = detonate_band(from, terrain);
    if (!burst) {
        return impact;
    }
    if (impact) {
        burst->hit = impact->hit;
    }
    return burst;
}

std::optional<Projectile::PathImpact> Projectile::detonate_band(const Vector3& from,
                                                                const Vector3& to,
                                                                const map::Terrain* terrain) const {
    // CheckCollision's tail (Steam's exe 0x006A476E, faf-re Projectile.cpp): its height over
    // the ground or the water where the step ends (-10000 for no water); the burst point then
    // solved from the ground's height alone, a tenth of the step at the least, all of it at
    // the most. Retail reads the water whenever the map has some (0x006A3D0F); FAF's exe only
    // for a shot that CollideSurface, in its surface pass (0x0069D2B0).
    const f32 ground = terrain ? terrain->get_terrain_height(to.x, to.z) : 0.0f;
    const bool faf = registry() && registry()->faf_exe();
    const f32 water = terrain && terrain->has_water() && (!faf || collide_surface)
                          ? terrain->water_elevation()
                          : -10000.0f;
    const f32 height = to.y - std::max(ground, water);
    const f32 above =
        detonate_above_override < 0.0f ? detonate_above_height : detonate_above_override;
    const f32 below =
        detonate_below_override < 0.0f ? detonate_below_height : detonate_below_override;
    const f32 dy = to.y - from.y;
    f32 f = 0.0f;
    if (below > 0.0f && below > height && dy < 0.0f) {
        f = (below + ground - from.y) / dy;
    } else if (above > 0.0f && height > above && dy > 0.0f) {
        f = (above + ground - from.y) / dy;
    } else {
        return std::nullopt;
    }
    f = f < 1.0f ? f : 1.0f; // NaN too
    f = std::max(f, 0.1f);
    return PathImpact{lerp_vec3(from, to, f), f, nullptr, "Air"};
}

void Projectile::record_impact(const Vector3& at, f32 interpolation, const Entity* hit,
                               const char* type, const map::Terrain* terrain) {
    set_position(at);
    const std::string kind = type ? type : impact_type(hit, terrain);
    // Moho's MotionTick: a hit of the ground (IMPACT_Terrain) counts, and one within its bounce
    // limit is no impact. Its velocity, damped, is reflected about the ground's normal there,
    // taken up next step, and it is set a twentieth of a unit back along the way it came.
    f32 turn = interpolation;
    if (kind == "Terrain" && terrain && ground_hits++ < bounce_limit) {
        const Vector3 n = ground_normal(*terrain, at.x, at.z);
        const Vector3 d{velocity.x * bounce_damping, velocity.y * bounce_damping,
                        velocity.z * bounce_damping};
        const f32 two_dot = ((n.y * d.y + n.z * d.z) + n.x * d.x) * 2.0f;
        bounce_velocity = {d.x - n.x * two_dot, d.y - n.y * two_dot, d.z - n.z * two_dot};
        bounce_pending = true;
        Vector3 back{-velocity.x, -velocity.y, -velocity.z};
        const f32 length = std::sqrt(back.x * back.x + back.y * back.y + back.z * back.z);
        if (length > 0.0f) {
            const f32 inverse = 1.0f / length;
            back = {back.x * inverse, back.y * inverse, back.z * inverse};
        } else {
            back = {};
        }
        set_position({at.x + back.x * 0.05f, at.y + back.y * 0.05f, at.z + back.z * 0.05f});
        interpolation *= 0.95f;
        turn = -1.0f;
    } else {
        impact_interpolation = interpolation;
        impact_entity_id = hit ? hit->entity_id() : EntityId();
        impact_kind = kind;
    }
    set_orientation(quat_lerp_moho(orientation(), pending_orientation(), turn));
    set_pending_velocity_scale(interpolation > 0.001f ? 1.0f / interpolation : 1000.0f);
}

Vector3 Projectile::frame_velocity() const {
    const Vector3& now = position();
    const Vector3& was = last_position();
    return {(now.x - was.x) * velocity_scale, (now.y - was.y) * velocity_scale,
            (now.z - was.z) * velocity_scale};
}

void Projectile::set_pending_velocity_scale(f32 scale) {
    pending_velocity_scale = scale;
    if (std::bit_cast<u32>(scale) != std::bit_cast<u32>(velocity_scale)) {
        mark_coord_dirty();
    }
}

void Projectile::advance_coords() {
    Entity::advance_coords();
    velocity_scale = pending_velocity_scale;
}

bool Projectile::needs_coord_advance() const {
    return Entity::needs_coord_advance() ||
           std::bit_cast<u32>(velocity_scale) != std::bit_cast<u32>(pending_velocity_scale);
}

bool Projectile::collision_allowed(lua_State* L, EntityRegistry& registry, Entity& other) {
    if (!L) return true;
    const EntityId self_id = entity_id();
    const EntityId other_id = other.entity_id();
    // What is struck is asked, OnCollisionCheck(self, other) with `other`
    // the projectile; the projectile itself is not (faf-re Projectile::
    // CheckCollision calls only the collided entity's script). As Moho's
    // RunScript (0x0069F6B0), none, or an error in it, is no collision: a bare
    // Entity, whose class has none, isn't hit. (An entity of the engine's with
    // no script at all, which Moho can't have, is.) Retail's comment: "If we
    // return false the thing hitting us has no idea that it came into contact
    // with us". FAF's torpedo answers false to anything but an anti-torpedo
    // projectile hitting it, and had been asked about every ship it ran into.
    const auto check = [&](EntityId self, EntityId with) {
        const Entity* a = registry.find(self);
        const Entity* b = registry.find(with);
        if (!a || !b || a->destroyed() || b->destroyed()) return false;
        if (a->lua_table_ref() < 0 || b->lua_table_ref() < 0) return true;
        const int top = lua_gettop(L);
        lua_rawgeti(L, LUA_REGISTRYINDEX, a->lua_table_ref());
        lua_pushstring(L, "OnCollisionCheck");
        lua_gettable(L, -2);
        bool allowed = false;
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, top + 1);
            lua_rawgeti(L, LUA_REGISTRYINDEX, b->lua_table_ref());
            if (lua_pcall(L, 2, 1, 0) == 0) {
                allowed = lua_toboolean(L, -1) != 0;
            } else {
                const char* err = lua_tostring(L, -1);
                const std::string message =
                    std::string("OnCollisionCheck error: ") + (err ? err : "(unknown)");
                spdlog::warn("{}", message);
                if (test_status::count_lua_failures()) test_status::record_failure(message);
            }
        }
        lua_settop(L, top);
        return allowed;
    };
    return check(other_id, self_id);
}

namespace {

/// Transient per-sim cache of parsed `ProjectilePhysicsTemplate`s, populated
/// only once `SimState::tick()` has frozen `__blueprints` on beat 1. Keyed by
/// the unique `InternedString` address (`&Entity::blueprint_id()`).
struct PhysicsTemplateCache {
    const SimState* sim = nullptr;
    const lua_State* main_lua = nullptr;
    u32 sim_generation = 0;
    u32 last_beat = 0;
    std::unordered_map<const std::string*, ProjectilePhysicsTemplate> by_id;
};

PhysicsTemplateCache& physics_template_cache() {
    thread_local PhysicsTemplateCache cache;
    return cache;
}

} // namespace

void clear_projectile_physics_cache() {
    PhysicsTemplateCache& cache = physics_template_cache();
    cache.by_id.clear();
    cache.sim = nullptr;
    cache.main_lua = nullptr;
    cache.sim_generation = 0;
    cache.last_beat = 0;
}

ProjectilePhysicsTemplate parse_projectile_physics_template(lua_State* L,
                                                            std::string_view blueprint_id) {
    ProjectilePhysicsTemplate tmpl;
    if (!L || blueprint_id.empty()) return tmpl;
    const int top = lua_gettop(L);
    if (!blueprints::push_blueprint(L, blueprint_id)) return tmpl;
    tmpl.found_blueprint = true;
    lua_pushstring(L, "Physics");
    lua_rawget(L, -2);
    if (!lua_istable(L, -1)) {
        lua_settop(L, top);
        return tmpl;
    }
    tmpl.has_physics = true;
    const int physics = lua_gettop(L);
    const auto field = [&](const char* key) {
        lua_pushstring(L, key);
        lua_rawget(L, physics);
        return lua_type(L, -1);
    };
    const auto flag = [&](const char* key, u32 bit, bool& out) {
        if (field(key) == LUA_TBOOLEAN) {
            out = lua_toboolean(L, -1) != 0;
            tmpl.present |= bit;
        }
        lua_pop(L, 1);
    };
    const auto number = [&](const char* key, u32 bit, f32& out) {
        if (field(key) == LUA_TNUMBER) {
            out = static_cast<f32>(lua_tonumber(L, -1));
            tmpl.present |= bit;
        }
        lua_pop(L, 1);
    };
    const auto plain_number = [&](const char* key, f32& out) {
        if (field(key) == LUA_TNUMBER) out = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    };

    using P = ProjectilePhysicsTemplate;
    flag("VelocityAlign", P::kVelocityAlign, tmpl.velocity_align);
    flag("StayUpright", P::kStayUpright, tmpl.stay_upright);
    number("Acceleration", P::kAcceleration, tmpl.acceleration);
    number("MaxSpeed", P::kMaxSpeed, tmpl.max_speed);
    flag("TrackTarget", P::kTrackTarget, tmpl.tracking);
    number("TurnRate", P::kTurnRate, tmpl.turn_rate);
    flag("LeadTarget", P::kLeadTarget, tmpl.lead_target);
    number("MaxZigZag", P::kMaxZigZag, tmpl.max_zig_zag);
    number("ZigZagFrequency", P::kZigZagFrequency, tmpl.zig_zag_freq);
    flag("StayUnderwater", P::kStayUnderwater, tmpl.stay_underwater);
    // Where it ends of itself: on the water (209 retail shells), or
    // bursting at a height above the surface.
    flag("DestroyOnWater", P::kDestroyOnWater, tmpl.destroy_on_water);
    number("DetonateAboveHeight", P::kDetonateAboveHeight, tmpl.detonate_above_height);
    number("DetonateBelowHeight", P::kDetonateBelowHeight, tmpl.detonate_below_height);
    // Strategic missiles rise from their silos through the ground.
    flag("CollideSurface", P::kCollideSurface, tmpl.collide_surface);
    // And some hit no entity (Moho's mDoCollision, from Physics.CollideEntity:
    // FAF's UEF build beams end on dummy projectiles made inside the unit
    // being built, which would otherwise hit it and be gone at once).
    flag("CollideEntity", P::kCollideEntity, tmpl.collide_entity);
    flag("UseGravity", P::kUseGravity, tmpl.use_gravity);
    tmpl.realistic_ordinance = field("RealisticOrdinance") != LUA_TNIL && lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    number("Lifetime", P::kLifetime, tmpl.lifetime);
    number("InitialSpeed", P::kInitialSpeed, tmpl.initial_speed);
    plain_number("RotationalVelocity", tmpl.spin);
    plain_number("RotationalVelocityRange", tmpl.spin_range);
    plain_number("TurnRateRange", tmpl.turn_rate_range);
    plain_number("MaxSpeedRange", tmpl.max_speed_range);
    plain_number("AccelerationRange", tmpl.acceleration_range);
    plain_number("LifetimeRange", tmpl.lifetime_range);
    plain_number("MinBounceCount", tmpl.min_bounces);
    plain_number("MaxBounceCount", tmpl.max_bounces);
    number("BounceVelDamp", P::kBounceVelDamp, tmpl.bounce_damping);
    plain_number("InitialSpeedRange", tmpl.initial_speed_range);

    lua_settop(L, top);
    return tmpl;
}

Projectile::BlueprintPhysics
Projectile::apply_physics_template(const ProjectilePhysicsTemplate& tmpl, SimRandom* rng) {
    BlueprintPhysics found;
    velocity_align = true;
    if (!tmpl.has_physics) return found;

    using P = ProjectilePhysicsTemplate;
    const u32 p = tmpl.present;
    if (p & P::kVelocityAlign) velocity_align = tmpl.velocity_align;
    if (p & P::kStayUpright) stay_upright = tmpl.stay_upright;
    if (p & P::kAcceleration) acceleration = tmpl.acceleration;
    if (p & P::kMaxSpeed) max_speed = tmpl.max_speed;
    if (p & P::kTrackTarget) tracking = tmpl.tracking;
    if (p & P::kTurnRate) turn_rate = tmpl.turn_rate;
    if (p & P::kLeadTarget) lead_target = tmpl.lead_target;
    if (p & P::kMaxZigZag) max_zig_zag = tmpl.max_zig_zag;
    if (p & P::kZigZagFrequency) zig_zag_freq = tmpl.zig_zag_freq;
    if (p & P::kStayUnderwater) stay_underwater = tmpl.stay_underwater;
    if (p & P::kDestroyOnWater) destroy_on_water = tmpl.destroy_on_water;
    if (p & P::kDetonateAboveHeight) detonate_above_height = tmpl.detonate_above_height;
    if (p & P::kDetonateBelowHeight) detonate_below_height = tmpl.detonate_below_height;
    if (p & P::kCollideSurface) collide_surface = tmpl.collide_surface;
    if (p & P::kCollideEntity) collide_entity = tmpl.collide_entity;
    if (p & P::kUseGravity) found.use_gravity = tmpl.use_gravity;
    found.realistic_ordinance = tmpl.realistic_ordinance;
    if (p & P::kLifetime) found.lifetime = tmpl.lifetime;
    found.initial_speed = (p & P::kInitialSpeed) ? tmpl.initial_speed : 1.0f;

    // Moho's Projectile draws in this order, GetAngularVelocity then RandomSymmetricAround, even
    // for a range of 0.
    if (rng) {
        Vector3 axis{rng->gaussian(), rng->gaussian(), rng->gaussian()};
        wm3_normalize(axis);
        const f32 rate = (tmpl.spin + rng->range(-tmpl.spin_range, tmpl.spin_range)) * kDegToRad;
        angular_velocity = {axis.x * rate, axis.y * rate, axis.z * rate};
        turn_rate += rng->range(-tmpl.turn_rate_range, tmpl.turn_rate_range);
        max_speed += rng->range(-tmpl.max_speed_range, tmpl.max_speed_range);
        acceleration += rng->range(-tmpl.acceleration_range, tmpl.acceleration_range);
        found.lifetime += rng->range(-tmpl.lifetime_range, tmpl.lifetime_range);
    }
    // Its bounces (Moho's RProjectileBlueprintPhysics defaults 0, 0 and 0.5): a pick in
    // [MinBounceCount, MaxBounceCount), as Moho scales one draw by the span.
    if (p & P::kBounceVelDamp) bounce_damping = tmpl.bounce_damping;
    const auto low = static_cast<i32>(tmpl.min_bounces);
    const auto span = static_cast<u32>(static_cast<i32>(tmpl.max_bounces) - low);
    bounce_limit = low;
    if (rng) {
        bounce_limit += static_cast<i32>((static_cast<u64>(span) * rng->next_u32()) >> 32);
        if (found.realistic_ordinance && launcher_id) {
            if (tmpl.spin_range > 0.0f) {
                found.launch_jitter.x = rng->range(-tmpl.spin_range, tmpl.spin_range);
                found.launch_jitter.z = rng->range(-tmpl.spin_range, tmpl.spin_range);
            }
        } else {
            found.initial_speed += rng->range(-tmpl.initial_speed_range, tmpl.initial_speed_range);
        }
        // Display's DrawScale and its rate, drawn by Moho whatever their ranges.
        rng->next_u32();
        rng->next_u32();
    }
    return found;
}

Projectile::BlueprintPhysics Projectile::apply_blueprint_physics(lua_State* L, SimRandom* rng) {
    const std::string& bp_id = blueprint_id();
    if (!L || bp_id.empty()) {
        velocity_align = true;
        return {};
    }

    // Gate caching strictly on post-beat-1 lua_freeze so pre-beat-1 blueprint
    // mods and standalone Lua tests never observe stale cached values.
    if (const SimState* sim = get_sim(L); sim && sim->beat_count() >= 1) {
        PhysicsTemplateCache& cache = physics_template_cache();
        const u32 gen = SimState::sim_generation();
        const lua_State* main_lua = sim->lua_state();
        const u32 beat = sim->beat_count();
        if (cache.sim != sim || cache.sim_generation != gen || cache.main_lua != main_lua ||
            beat < cache.last_beat) {
            cache.by_id.clear();
            cache.sim = sim;
            cache.main_lua = main_lua;
            cache.sim_generation = gen;
        }
        cache.last_beat = beat;

        const std::string* key = &bp_id; // InternedString unique pointer identity
        if (const auto it = cache.by_id.find(key); it != cache.by_id.end()) {
            return apply_physics_template(it->second, rng);
        }
        const ProjectilePhysicsTemplate tmpl = parse_projectile_physics_template(L, bp_id);
        if (tmpl.found_blueprint) {
            cache.by_id.emplace(key, tmpl);
        }
        return apply_physics_template(tmpl, rng);
    }

    return apply_physics_template(parse_projectile_physics_template(L, bp_id), rng);
}

const std::unordered_set<std::string>& Projectile::categories() const {
    // One with no blueprint (or none read yet) is just a projectile.
    static const std::unordered_set<std::string> kBare{"ALLPROJECTILES"};
    return info_ ? info_->categories : kBare;
}

const char* Projectile::impact_type(const Entity* target, const map::Terrain* terrain) const {
    const Vector3 pos = pending_position();
    const bool wet = terrain && terrain->has_water();
    const bool under = wet && (stay_underwater || pos.y < terrain->water_elevation() - 0.5f);
    if (target) {
        if (target->is_unit()) {
            const std::string& layer = static_cast<const Unit*>(target)->layer();
            if (layer == "Air") return "UnitAir";
            if (layer == "Sub" || layer == "Seabed") return "UnitUnderwater";
            return "Unit";
        }
        if (target->is_prop()) return "Prop";
        if (target->is_shield()) return "Shield";
        if (target->is_projectile()) return under ? "ProjectileUnderwater" : "Projectile";
        return "Unit";
    }
    if (wet && terrain->get_terrain_height(pos.x, pos.z) < terrain->water_elevation())
        return under ? "Underwater" : "Water";
    return "Terrain";
}

bool Projectile::call_script(lua_State* L, EntityRegistry& registry, const char* method,
                             const char* first, const char* second) {
    const EntityId id = entity_id();
    if (!L || lua_table_ref() < 0) return true;
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
    lua_pushstring(L, method);
    lua_gettable(L, -2);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, top + 1);
        int args = 1;
        for (const char* arg : {first, second}) {
            if (arg) {
                lua_pushstring(L, arg);
                ++args;
            }
        }
        if (lua_pcall(L, args, 0, 0) != 0) {
            const char* err = lua_tostring(L, -1);
            const std::string message =
                std::string("Projectile ") + method + " error: " + (err ? err : "(unknown)");
            spdlog::warn("{}", message);
            if (test_status::count_lua_failures()) test_status::record_failure(message);
        }
    }
    lua_settop(L, top);
    return registry.find(id) != nullptr;
}

bool Projectile::tell_layer_change(lua_State* L, EntityRegistry& registry, const char* was) {
    return call_script(L, registry, "OnLayerChange", layer(), was);
}

void Projectile::on_impact(lua_State* L, Entity* target, EntityRegistry& registry,
                           const map::Terrain* terrain, const char* type_override) {
    if (!L) {
        registry.destroy(*this);
        return;
    }
    const EntityId id = entity_id();
    const EntityId target_id = target ? target->entity_id() : EntityId();
    const char* type = type_override ? type_override : impact_type(target, terrain);
    // Its scripts may destroy it: what ReTargetOnMiss's report needs, first. Moho reads the
    // shot's target as it lands (a script may have changed it); a bomb, which the engine sends at
    // no unit, keeps the one it was fired at.
    const EntityId launcher = launcher_id;
    const i32 listener = impact_listener_weapon;
    const EntityId fired_at = target_entity_id ? target_entity_id : impact_listener_target;

    bool scripted = false;
    if (lua_table_ref() >= 0) {
        const int top = lua_gettop(L);
        lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
        lua_pushstring(L, "OnImpact");
        lua_gettable(L, -2);
        scripted = lua_isfunction(L, -1);
        lua_settop(L, top);
    }
    // Moho's Projectile::Impact deals no damage: a scripted projectile's OnImpact deals it.
    if (!scripted || engine_damage) {
        deal_engine_damage(L, target, registry);
    }
    if (!scripted) report_impact(L, registry, launcher, listener, fired_at, target_id, type);

    if (scripted) {
        Entity* self = registry.find(id);
        if (!self) {
            return;
        }
        const int top = lua_gettop(L);
        lua_rawgeti(L, LUA_REGISTRYINDEX, self->lua_table_ref());
        lua_pushstring(L, "OnImpact");
        lua_gettable(L, -2);
        lua_pushvalue(L, top + 1);
        lua_pushstring(L, type);
        Entity* hit = target_id ? registry.find(target_id) : nullptr;
        if (hit && !hit->destroyed() && hit->lua_table_ref() >= 0)
            lua_rawgeti(L, LUA_REGISTRYINDEX, hit->lua_table_ref());
        else lua_pushnil(L);
        const bool ok = lua_pcall(L, 3, 0, 0) == 0;
        if (!ok) {
            const char* err = lua_tostring(L, -1);
            const std::string message =
                std::string("Projectile OnImpact error: ") + (err ? err : "(unknown)");
            spdlog::warn("{}", message);
            if (test_status::count_lua_failures()) test_status::record_failure(message);
        }
        lua_settop(L, top);
        report_impact(L, registry, launcher, listener, fired_at, target_id, type);
        // Its script destroys it, now or later, or spares it: retail's OnImpactDestroy spares a
        // DestroyOnImpact = false shot (a UEF cruise missile) that struck an anti-missile.
        if (ok) return;
    }

    // No script to finish it (or it broke): it goes now.
    if (Entity* self = registry.find(id)) {
        registry.destroy(*self);
    }
}

void Projectile::deal_engine_damage(lua_State* L, Entity* target, EntityRegistry& registry) {
    auto pos = pending_position();

    // Resolve launcher's Lua ref once (avoids stale pointer if launcher is
    // destroyed during DamageArea/Damage pcall in a future code path)
    int launcher_ref = -2; // LUA_NOREF
    if (launcher_id) {
        Entity* launcher = registry.find(launcher_id);
        if (launcher && !launcher->destroyed() && launcher->lua_table_ref() >= 0)
            launcher_ref = launcher->lua_table_ref();
    }

    if (damage_radius > 0) {
        // Area damage: DamageArea(instigator, position, radius, damage,
        //                         damageType, damageFriendly)
        lua_pushstring(L, "DamageArea");
        lua_rawget(L, LUA_GLOBALSINDEX);
        if (lua_isfunction(L, -1)) {
            // instigator
            if (launcher_ref >= 0) {
                lua_rawgeti(L, LUA_REGISTRYINDEX, launcher_ref);
            } else {
                lua_pushnil(L);
            }
            // position
            push_vec3(L, pos);
            // radius
            lua_pushnumber(L, damage_radius);
            // damage
            lua_pushnumber(L, damage_amount);
            // damageType
            lua_pushstring(L, damage_type.c_str());
            // damageFriendly
            lua_pushboolean(L, 0);
            if (lua_pcall(L, 6, 0, 0) != 0) {
                spdlog::warn("Projectile DamageArea error: {}",
                             lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
    } else if (target && !target->destroyed()) {
        // Single-target damage: Damage(instigator, target, amount, vector,
        //                               damageType) — FA canonical 5-arg form
        lua_pushstring(L, "Damage");
        lua_rawget(L, LUA_GLOBALSINDEX);
        if (lua_isfunction(L, -1)) {
            // instigator
            if (launcher_ref >= 0) {
                lua_rawgeti(L, LUA_REGISTRYINDEX, launcher_ref);
            } else {
                lua_pushnil(L);
            }
            // target
            if (target->lua_table_ref() >= 0) {
                lua_rawgeti(L, LUA_REGISTRYINDEX, target->lua_table_ref());
            } else {
                lua_pushnil(L);
            }
            // amount
            lua_pushnumber(L, damage_amount);
            // vector (impact position)
            push_vec3(L, pos);
            // damageType
            lua_pushstring(L, damage_type.c_str());
            if (lua_pcall(L, 5, 0, 0) != 0) {
                spdlog::warn("Projectile Damage error: {}",
                             lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
    }
}

bool Projectile::has_live_target(const EntityRegistry& registry) const {
    if (!target_entity_id) {
        return has_target_position;
    }
    const Entity* target = registry.find(target_entity_id);
    if (!target || target->destroyed()) return false;
    return !target->is_unit() || !static_cast<const Unit*>(target)->is_dying();
}

} // namespace osc::sim
