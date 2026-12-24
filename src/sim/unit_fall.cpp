// How units fall, as Moho's CUnitMotion drives it (faf-re unit/CUnitMotion.cpp). A killed aircraft:
// CalcMoveAir (0x006BF150 on) puts a dead aircraft still in flight on the Air layer and into
// UMS_Ballistic, draws its tumble from the sim's stream, and lets its flight body fall one
// step; MotionTick then gives each tick to CalcMoveBallistic (0x006C0290), which falls by
// gravity along the last tick's move, turns by the tumble, and stops where the step meets the
// ground or the water (STIMap::SurfaceIntersection). There the unit takes that layer, its
// script hears OnImpact, and it is Crashed: MotionTick moves it no more.
//
// A ground unit let go of in the air (NotifyDetached: a transport's cargo, or a script's
// DetachFrom) falls the same way, from the speed it was carried at. Alive where it lands, it
// drives on from there, unless it can't stand there, is off the map's playable area or isn't
// upright: that kills it. One thrown up (AddImpulse, by a MetaImpact) falls so too, tumbling.

#include "sim/unit.hpp"

#include "core/dmath.hpp"
#include "core/test_status.hpp"
#include "map/terrain.hpp"
#include "sim/air_combat.hpp"
#include "sim/flight_math.hpp"
#include "sim/projectile.hpp"
#include "sim/sim_random.hpp"
#include "sim/sim_state.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>

#include <spdlog/spdlog.h>

extern "C" {
#include <lua.h>
}

namespace osc::sim {

namespace {

constexpr f32 kTwoPi = 6.28318530f;
/// SPhysBody's step in CalcMoveAir and CalcMoveBallistic (kFixedIntegrationDt).
constexpr f32 kBodyStep = 0.1f;
/// CalcMoveBallistic's gravity per tick squared: 0x00E4F950, one ulp above the float nearest
/// 0.01.
constexpr f32 kGravityTickScale = 0x1.47ae16p-7f;
/// Moho's water elevation on a map without water.
constexpr f32 kNoWater = -10000.0f;

const char* motion_state_name(Unit::MotionState state) {
    switch (state) {
    case Unit::MotionState::None: return "None";
    case Unit::MotionState::Ballistic: return "Ballistic";
    case Unit::MotionState::Crashed: return "Crashed";
    }
    return "None";
}

} // namespace

void Unit::set_flight_orientation(const Quaternion& q) {
    set_orientation(q);
    const Vector3 fwd = forward_of(q);
    f32 heading = osc::dmath::atan2(fwd.x, fwd.z);
    if (heading < 0.0f) {
        heading += kTwoPi;
    }
    heading_ = heading;
    const Vector3 right = quat_rotate(q, Vector3{1.0f, 0.0f, 0.0f});
    const Vector3 up = quat_rotate(q, Vector3{0.0f, 1.0f, 0.0f});
    bank_angle_ = osc::dmath::atan2(right.y, up.y);
    pitch_ = osc::dmath::asin(std::clamp(-fwd.y, -1.0f, 1.0f));
}

Vector3 Unit::air_body_offset() const {
    return mult_quad_vec(pending_orientation(), bone_local_transform(-1).position);
}

bool Unit::hovers_instead_of_landing() const {
    return transport_hover_height_ > 0.0f &&
           (has_unit_state("TransportLoading") || !cargo_ids().empty());
}

void Unit::set_motion_state(MotionState next, lua_State* L, const char* from) {
    if (next == motion_state_) {
        return;
    }
    const MotionState old = motion_state_;
    motion_state_ = next;
    if (!L || lua_table_ref() < 0) {
        return;
    }
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
    const int self = lua_gettop(L);
    lua_pushstring(L, "OnMotionStateChange");
    lua_gettable(L, self);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, self);
        lua_pushstring(L, motion_state_name(next));
        lua_pushstring(L, from ? from : motion_state_name(old));
        if (lua_pcall(L, 3, 0, 0) != 0) {
            const char* err = lua_tostring(L, -1);
            const std::string message =
                "OnMotionStateChange error: " + std::string(err ? err : "(unknown)");
            spdlog::warn("{}", message);
            if (test_status::count_lua_failures()) test_status::record_failure(message);
        }
    }
    lua_settop(L, top);
}

void Unit::step_dead_motion(const map::Terrain* terrain, SimRandom& random, lua_State* L,
                            SimState* sim) {
    // MotionTick waits out a unit under construction before any of its motion.
    if (is_being_built_) {
        return;
    }
    switch (motion_state_) {
    case MotionState::Crashed: return;
    case MotionState::Ballistic: fall(terrain, L, sim); return;
    case MotionState::None: break;
    }
    if (!can_fly()) {
        step_dead_on_surface(terrain, random, L, sim);
        return;
    }
    // MotionTick's flier: Immobile or stunned, it stays put; else CalcMoveAir, which lets a
    // dead one fall if it is in the air or would hover rather than land. A landed one stays.
    if (immobile() || stun_ticks_ > 0) {
        raise_motion_horz(MotionHorz::Stopped, L);
        return;
    }
    if (layer_ != "Air" && !hovers_instead_of_landing()) {
        set_orientation(quat_normalized_moho(pending_orientation()));
        return;
    }
    start_fall(terrain, random, L, sim);
}

void Unit::step_dead_on_surface(const map::Terrain* terrain, SimRandom& random, lua_State* L,
                                const SimState* sim) {
    if (!has_motion()) {
        return;
    }
    const bool moho = sim && sim->moho_pathing();
    const bool held = immobile() || stun_ticks_ > 0;
    if (!held) {
        if (!update_ground_under(terrain, L)) {
            return;
        }
        const bool meets = surface_collision_;
        if (meets && snaps_to_ground()) {
            find_raised_platform();
        }
        if (is_hover()) {
            tick_hover(terrain, sim ? sim->tick_count() : 0, random, moho, meets);
        } else if (!snaps_to_ground()) {
            tick_dive(terrain, L, false, !moho);
            if (!in_registry()) {
                return;
            }
        } else if (meets) {
            if (terrain) {
                stand_on_ground(terrain, pending_position(), pending_orientation(), !moho);
            }
            surface_collision_ = false;
        }
    }
    raise_motion_horz(MotionHorz::Stopped, L);
    // MoveTo; a hover's is in its tick_hover. A held unit has one only while it crosses a shore.
    if (moho && in_registry() && (held ? in_layer_transition() : !is_hover())) {
        normalize_pending_orientation();
    }
}

void Unit::draw_tumble(const BodyMass& mass, const Quaternion& facing, SimRandom& random) {
    // A draw per axis, x first, over its inverse inertia, turned to the world.
    const Vector3 range = tumble_range(mass.inv_inertia);
    Vector3 drawn;
    drawn.x = random.range(-range.x, range.x);
    drawn.y = random.range(-range.y, range.y);
    drawn.z = random.range(-range.z, range.z);
    tumble_torque_ = sim::tumble_torque(facing, mass.inv_inertia, drawn);
}

void Unit::throw_up(const Vector3& impulse, const map::Terrain* terrain, SimRandom& random,
                    lua_State* L) {
    if (dying_ || is_being_built_ || !has_motion() || attached()) {
        return;
    }
    run_waiting_manipulators();
    const BodyMass mass = body_mass();
    if (can_fly()) {
        if (mass.mass > 0.0f) {
            air_velocity_.x += impulse.x / mass.mass;
            lift_velocity_ += impulse.y / mass.mass;
            air_velocity_.z += impulse.z / mass.mass;
        }
        return;
    }
    if (!terrain) { // it would fall for ever
        return;
    }
    if (navigator_.busy()) { // CUnitMotion::IsMoving
        in_state_transition_ = true;
    }
    const auto half_as_well = [&](const Vector3& had) {
        return Vector3{impulse.x + had.x * 0.5f, impulse.y + had.y * 0.5f,
                       impulse.z + had.z * 0.5f};
    };
    motion_velocity_ = half_as_well(motion_velocity_);
    motion_accel_ = half_as_well(motion_accel_);
    fall_orientation_ = orientation();
    draw_tumble(mass, fall_orientation_, random);
    if (layer_ != "Air") {
        set_layer_with_callback("Air", L);
    }
    set_motion_state(MotionState::Ballistic, L);
    if (!in_registry()) {
        return;
    }
    // A tick of it at once, which its fall goes on from.
    const Vector3& at = position();
    const Vector3& v = motion_velocity_;
    set_position({at.x + v.x * kBodyStep, at.y + v.y * kBodyStep, at.z + v.z * kBodyStep});
    set_orientation(orientation());
    advance_coords();
    surface_collision_ = false;
    pushed_ = true;
}

void Unit::start_fall(const map::Terrain* terrain, SimRandom& random, lua_State* L,
                      const SimState* sim) {
    if (layer_ != "Air") {
        set_layer_with_callback("Air", L);
    }
    set_motion_state(MotionState::Ballistic, L);
    const BodyMass mass = body_mass();
    draw_tumble(mass, pending_orientation(), random);

    // No control this beat: SPhysBody::IntegrateFreefallStep with no force and no torque.
    const Vector3 pos = pending_position();
    const Vector3 lever = air_body_offset();
    PhysBody body;
    body.mass = mass;
    body.centre = {lever.x + pos.x, lever.y + pos.y, lever.z + pos.z};
    body.orientation = pending_orientation();
    body.velocity = {air_velocity_.x, lift_velocity_, air_velocity_.z};
    body.impulse = air_spin_;
    integrate_freefall(body, Vector3{}, Vector3{}, kBodyStep);
    const Vector3 turned = mult_quad_vec(body.orientation, bone_local_transform(-1).position);
    if (terrain && !(sim && sim->faf_exe())) {
        const Vector3& was = last_position();
        ground_collision(*this, body, turned, was.y - air_floor(terrain, was.x, was.z), *terrain);
    }
    lift_velocity_ = body.velocity.y;
    air_spin_ = body.impulse;
    fall_orientation_ = body.orientation;
    set_flight_orientation(quat_normalized_moho(body.orientation));
    set_position({body.centre.x - turned.x, body.centre.y - turned.y, body.centre.z - turned.z});
}

void Unit::let_go(const Quaternion& holder, bool skip_ballistic, const map::Terrain* terrain,
                  lua_State* L) {
    if (!has_motion()) {
        return;
    }
    // Carried, it had no speed of its own (MotionTick's Attached). It is to go back from its
    // holder.
    motion_velocity_ = {};
    motion_accel_ = {};
    const Vector3 ahead = forward_of(holder);
    const Vector3& at = position();
    set_motion_target({at.x - ahead.x, at.y - ahead.y, at.z - ahead.z});
    surface_collision_ = true;
    if (!skip_ballistic && terrain) { // without any, it would fall for ever
        if (!can_fly()) {
            tumble_torque_ = {}; // it falls as it hung
            set_motion_state(MotionState::Ballistic, L, "Attached");
        }
        if (in_registry() && layer_ != "Air") {
            set_layer_with_callback("Air", L);
        }
    }
    if (in_registry() && can_fly() && is_air_unit()) {
        fly_on_from_here(terrain);
    }
}

void Unit::lose_holder(const map::Terrain* terrain, lua_State* L) {
    set_transport_id(EntityId());
    clear_parent();
    set_unit_state("Attached", false);
    let_go(orientation(), false, terrain, L);
}

bool Unit::survives_landing(const Vector3& from, const map::Terrain* terrain,
                            const SimState& sim) const {
    // OCCUPY_FootprintFits where its last step began; afloat, a place under water is none.
    u8 fits = sim.footprint_fits_at(footprint(), from.x, from.z);
    if (layer_ == "Water") {
        fits &= static_cast<u8>(~blueprints::occupancy::kSub);
    }
    if (fits == 0) {
        return false;
    }
    const Vector3& at = position();
    const bool bounded = sim.has_playable_rect();
    const f32 x0 = bounded ? sim.playable_x0() : 0.0f;
    const f32 z0 = bounded ? sim.playable_z0() : 0.0f;
    const f32 x1 = bounded ? sim.playable_x1() : static_cast<f32>(terrain->map_width());
    const f32 z1 = bounded ? sim.playable_z1() : static_cast<f32>(terrain->map_height());
    if (x0 > at.x || z0 > at.z || at.x > x1 || at.z > z1) {
        return false;
    }
    constexpr f32 kUpright = 0.667f; // the least its up axis may point up
    const Quaternion& q = orientation();
    return 1.0f - 2.0f * (q.x * q.x + q.z * q.z) >= kUpright;
}

void Unit::fall(const map::Terrain* terrain, lua_State* L, SimState* sim) {
    // In the air its velocity is its last tick's move (Unit::GetVelocity), and gravity adds a
    // tick's pull to it.
    const Vector3& now = position();
    const Vector3& was = last_position();
    const Vector3 velocity{now.x - was.x, now.y - was.y + -Projectile::GRAVITY * kGravityTickScale,
                           now.z - was.z};
    const Vector3 from = pending_position();
    const Vector3 to{from.x + velocity.x, from.y + velocity.y, from.z + velocity.z};

    const bool tumbles =
        tumble_torque_.x != 0.0f || tumble_torque_.y != 0.0f || tumble_torque_.z != 0.0f;
    if (tumbles) {
        const SpinStep spin = integrate_angular_impulse(
            fall_orientation_, air_spin_, body_mass().inv_inertia, tumble_torque_, kBodyStep);
        air_spin_ = spin.momentum;
        fall_orientation_ = spin.orientation;
    }

    // Its scripts, told of the landing, may destroy it.
    const auto gone = [this, was_in = in_registry()] { return was_in && !in_registry(); };

    // The step as a line from where it is: Moho's Segment3 from its two ends. An amphibious unit
    // meets the ground alone; the rest the water too.
    const map::Segment step = map::segment(from.x, from.y, from.z, to.x, to.y, to.z);
    const bool amphibious = motion_type_ == "RULEUMT_Amphibious";
    std::optional<map::SurfaceHit> hit;
    if (terrain) {
        hit = amphibious ? terrain->heightmap().intersect(step) : terrain->surface_intersect(step);
    }
    const f32 water = terrain && terrain->has_water() ? terrain->water_elevation() : kNoWater;
    const std::string old_layer = layer_;
    std::string new_layer = layer_;
    Vector3 at = to;
    if (!hit) {
        // No hit: the layer by the heights under where it was.
        const f32 ground = terrain ? terrain->get_terrain_height(from.x, from.z) : kNoWater;
        if (amphibious) {
            if (ground >= from.y) new_layer = water > ground ? "Seabed" : "Land";
        } else if (water >= from.y) {
            new_layer = "Water";
        } else if (ground >= from.y) {
            new_layer = "Land";
        }
    } else {
        at = {hit->x, hit->y, hit->z};
        if (water >= at.y) {
            new_layer = amphibious ? "Seabed" : "Water";
        } else {
            new_layer = "Land";
        }
    }
    if (new_layer != old_layer) {
        set_layer_with_callback(new_layer, L);
        if (!gone() && !dying_ && sim && terrain && !survives_landing(from, terrain, *sim)) {
            sim->kill_unit(*this, "");
        }
        if (gone()) {
            return;
        }
        if (dying_) {
            // The surface it met is its script's to play out, before it moves there.
            if (sim) {
                sim->crash_impact(*this, new_layer == "Land" ? "Terrain" : "Water");
            }
            set_motion_state(MotionState::Crashed, L);
        } else {
            set_motion_state(MotionState::None, L);
            motion_pos_ = at;
        }
    }
    if (gone()) {
        return;
    }
    set_position(at);
    set_flight_orientation(
        quat_normalized_moho(tumbles ? fall_orientation_ : pending_orientation()));
    // Without Moho's motion no step to come puts it on the slope it landed on.
    if (motion_state_ == MotionState::None && terrain && snaps_to_ground() && !is_hover() &&
        !(sim && sim->moho_pathing())) {
        stand_on_ground(terrain, pending_position(), pending_orientation());
    }
}

} // namespace osc::sim
