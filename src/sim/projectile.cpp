#include "sim/projectile.hpp"
#include "blueprints/blueprint_store.hpp"
#include "sim/sim_random.hpp"
#include "core/dmath.hpp"
#include "core/test_status.hpp"
#include "sim/collision.hpp"
#include "sim/entity_registry.hpp"
#include "sim/flight_math.hpp"
#include "sim/lua_sim.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"
#include "map/terrain.hpp"

#include <algorithm>
#include <array>
#include <cmath>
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

/// The water's height, or Moho's -10000 on a map without
f32 water_line(const map::Terrain* terrain) {
    return terrain && terrain->has_water() ? terrain->water_elevation() : -10000.0f;
}

/// Whether `e` is on Moho's Air layer, as IgnoresAlly tests it: an aircraft in flight, or a
/// projectile above the water.
bool on_air_layer(const Entity& e) {
    if (e.is_unit()) return static_cast<const Unit&>(e).is_air_unit();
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

} // namespace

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

void Projectile::update(f64 dt, EntityRegistry& registry, lua_State* L, const map::Terrain* terrain,
                        u32 tick) {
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

    // SetScaleVelocity: an effect that grows or shrinks as it flies.
    if (scale_velocity.x != 0 || scale_velocity.y != 0 || scale_velocity.z != 0) {
        const auto grown = [dt](f32 s, f32 v) {
            return std::max(0.0f, s + v * static_cast<f32>(dt));
        };
        set_scale(grown(scale_x(), scale_velocity.x), grown(scale_y(), scale_velocity.y),
                  grown(scale_z(), scale_velocity.z));
    }

    std::optional<PathImpact> impact = collide(from, registry, L, terrain);
    if (destroyed() || !in_registry()) return;

    // Air bursts (Moho's detonate band, which CheckCollision tests last and which
    // stands in place of anything else this tick met): flak on reaching its target's
    // height (DetonatesAtTargetHeight sets it), a shell coming down to its burst height.
    if (auto burst = detonate_band(from, terrain)) impact = burst;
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

namespace {

Vector3 lerp(const Vector3& a, const Vector3& b, f32 t) {
    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t};
}

} // namespace

std::optional<Projectile::PathImpact> Projectile::collide(const Vector3& from,
                                                          EntityRegistry& registry, lua_State* L,
                                                          const map::Terrain* terrain) {
    const Vector3 to = pending_position();

    // The surface, with CollideSurface (Moho's CheckCollision): the water, then the ground.
    // Crossing the water's surface changes its layer and tells its script (a torpedo dropped
    // from the air starts tracking as it enters): retail's first, whatever else the step meets;
    // FAF's patched exe last, and not if the ground came first (FA-Binary-Patches
    // hooks/FixCollisions.cpp). A shell that DestroyOnWater ends where it crosses, as it goes
    // in (retail) or either way (FAF's); the ground, if nearer, instead.
    f32 surface_t = 2.0f;
    const char* surface_type = nullptr;
    bool ground = false;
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
            in_water = crossing == Crossing::Enter;
            return call_script(L, registry, in_water ? "OnEnterWater" : "OnExitWater");
        };
        if (crossing != Crossing::None && !faf && !change_layer()) return std::nullopt;
        // Along the step's line from where it was (0 when level with the water). One behind
        // the step's start ends nothing: Moho's interpolation there, below 0, is no impact.
        f32 water_t = 0.0f;
        if (crossing != Crossing::None) {
            const f32 dy = to.y - from.y;
            if (dy != 0.0f) water_t = (water - from.y) / dy;
            if (destroy_on_water && (faf || crossing == Crossing::Enter) && water_t >= 0.0f) {
                surface_t = water_t;
                surface_type = "Water";
                ground = false;
            }
        }
        bool ground_first = false;
        if (const auto t = terrain_crossing(*terrain, from, to);
            t && (surface_t > 1.0f || *t < surface_t)) {
            surface_t = *t;
            surface_type = nullptr;
            ground = true;
            ground_first = !(*t > water_t);
        }
        if (crossing != Crossing::None && faf && !ground_first && !change_layer())
            return std::nullopt;
    }

    // What it meets on the way, nearest first, each asked again every tick. Retail's
    // CheckCollision sweeps a tenth of the step past each end (0.1 at 0x00E4F714), FAF's patched
    // exe a hundredth (FixCollisions), and measures the hit from the swept line's start. Its
    // gathers take no prop (GetEntityCollisionsInLine; mask 0xD00 for a short step's sphere,
    // Steam's exe 0x6A434E): a shot passes rocks, trees and wrecks unasked, and only a blast's
    // DamageArea reaches them.
    if (collide_entity) {
        const f32 kSweepBeyond = registry.faf_exe() ? 0.01f : 0.1f;
        const f32 kSweepLength = 1.0f + 2.0f * kSweepBeyond;
        const Vector3 d{to.x - from.x, to.y - from.y, to.z - from.z};
        const Vector3 start{from.x - d.x * kSweepBeyond, from.y - d.y * kSweepBeyond,
                            from.z - d.z * kSweepBeyond};
        const Vector3 end{to.x + d.x * kSweepBeyond, to.y + d.y * kSweepBeyond,
                          to.z + d.z * kSweepBeyond};
        // IgnoresAlly (Moho's CheckCollision, Steam's exe 0x006A468D): a shot that has it goes
        // through what is on the Air layer and isn't its army's enemy, its target apart, before
        // any script is asked. Moho's IsEnemy is no for an entity of no army; with no sim to
        // ask, only its own army isn't. A step under 0.01 Moho gathers by a sphere, with no such
        // test (0x006A42C9).
        const bool passes_allies =
            ignores_ally && army() >= 0 && !(std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z) < 0.01f);
        const SimState* sim = nullptr;
        bool sim_asked = false;
        const auto not_enemy = [&](i32 other) {
            if (other < 0) return true;
            if (!sim_asked) {
                sim = L ? get_sim(L) : nullptr;
                sim_asked = true;
            }
            return sim ? !sim->is_enemy(army(), other) : other == army();
        };
        // `candidates` is completely consumed before any Lua `OnCollisionCheck`
        // callback runs, so reusing a thread-local scratch buffer is re-entrancy safe.
        thread_local std::vector<EntityId> candidates;
        registry.collect_line_colliders(start.x, start.z, end.x, end.z, candidates);

        // `hits` spans Lua `OnCollisionCheck` callbacks below, so keep it on the
        // stack (small-buffer fast path) with a local overflow vector for safety.
        constexpr size_t kInlineHits = 16;
        std::array<std::pair<f32, EntityId>, kInlineHits> inline_hits;
        size_t inline_count = 0;
        std::vector<std::pair<f32, EntityId>> overflow_hits;

        for (const EntityId id : candidates) {
            if (id == entity_id() || id == launcher_id) continue;
            const Entity* e = registry.find(id);
            if (!e || e->destroyed()) continue;
            // A corpse is in the way (Moho's CheckCollision); a unit in a hold isn't.
            if (e->is_unit() && static_cast<const Unit*>(e)->transport_id()) {
                continue;
            }
            if (passes_allies && id != target_entity_id && on_air_layer(*e) &&
                not_enemy(e->army())) {
                continue;
            }
            const auto t =
                segment_enters(e->collision_shape(), e->position(), e->orientation(), start, end);
            if (t && *t * kSweepLength < surface_t) {
                if (overflow_hits.empty() && inline_count < kInlineHits) {
                    inline_hits[inline_count++] = {*t, id};
                } else {
                    if (overflow_hits.empty()) {
                        overflow_hits.reserve(kInlineHits * 2);
                        overflow_hits.assign(inline_hits.begin(),
                                             inline_hits.begin() + inline_count);
                    }
                    overflow_hits.emplace_back(*t, id);
                }
            }
        }
        auto* hit_begin = overflow_hits.empty() ? inline_hits.data() : overflow_hits.data();
        const size_t hit_count = overflow_hits.empty() ? inline_count : overflow_hits.size();
        if (hit_count > 1) {
            std::sort(hit_begin, hit_begin + hit_count);
        }
        for (size_t i = 0; i < hit_count; ++i) {
            const auto [t, id] = hit_begin[i];
            Entity* e = registry.find(id);
            if (!e || e->destroyed()) continue;
            if (!collision_allowed(L, registry, *e)) continue;
            e = registry.find(id);
            if (!e || e->destroyed()) continue;
            return PathImpact{lerp(start, end, t), t * kSweepLength, e, nullptr};
        }
    }

    if (surface_t > 1.0f) {
        return std::nullopt;
    }
    Vector3 at = lerp(from, to, surface_t);
    if (surface_type && terrain) {
        at.y = terrain->water_elevation();
    }
    return PathImpact{at, surface_t, nullptr, ground ? "Terrain" : surface_type};
}

std::optional<Projectile::PathImpact> Projectile::detonate_band(const Vector3& from,
                                                                const map::Terrain* terrain) const {
    // CheckCollision's tail (Steam's exe 0x006A476E, faf-re Projectile.cpp): its height over
    // the ground or the water where the step ends (-10000 for no water); the burst point then
    // solved from the ground's height alone, a tenth of the step at the least, all of it at
    // the most. Retail reads the water whenever the map has some (0x006A3D0F); FAF's exe only
    // for a shot that CollideSurface, in its surface pass (0x0069D2B0).
    const Vector3 to = pending_position();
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
    return PathImpact{lerp(from, to, f), f, nullptr, "Air"};
}

void Projectile::record_impact(const Vector3& at, f32 interpolation, const Entity* hit,
                               const char* type, const map::Terrain* terrain) {
    set_position(at);
    const std::string kind = type ? type : impact_type(hit, terrain);
    // Moho's MotionTick: a hit of the ground (IMPACT_Terrain) counts, and one within its bounce
    // limit is no impact. Its velocity, damped, is reflected about the ground's normal there,
    // taken up next step, and it is set a twentieth of a unit back along the way it came.
    if (kind == "Terrain" && terrain && ground_hits++ < bounce_limit) {
        const Vector3 n = ground_normal(*terrain, at.x, at.z);
        const Vector3 d{velocity.x * bounce_damping, velocity.y * bounce_damping,
                        velocity.z * bounce_damping};
        const f32 two_dot = ((n.y * d.y + n.z * d.z) + n.x * d.x) * 2.0f;
        bounce_velocity = {d.x - n.x * two_dot, d.y - n.y * two_dot, d.z - n.z * two_dot};
        bounce_pending = true;
        Vector3 back{-velocity.x, -velocity.y, -velocity.z};
        const f32 length = std::sqrt(back.x * back.x + back.y * back.y + back.z * back.z);
        if (length > 0.0f) back = {back.x / length, back.y / length, back.z / length};
        else back = {};
        set_position({at.x + back.x * 0.05f, at.y + back.y * 0.05f, at.z + back.z * 0.05f});
        return;
    }
    impact_interpolation = interpolation;
    impact_entity_id = hit ? hit->entity_id() : EntityId();
    impact_kind = kind;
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

bool Projectile::call_script(lua_State* L, EntityRegistry& registry, const char* method) {
    const EntityId id = entity_id();
    if (!L || lua_table_ref() < 0) return true;
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
    lua_pushstring(L, method);
    lua_gettable(L, -2);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, top + 1);
        if (lua_pcall(L, 1, 0, 0) != 0) {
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
