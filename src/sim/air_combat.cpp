#include "sim/air_combat.hpp"

#include "core/dmath.hpp"
#include "map/terrain.hpp"
#include "sim/build_placement.hpp"
#include "sim/flight_math.hpp"
#include "sim/pose.hpp"
#include "sim/sim_random.hpp"
#include "sim/sim_state.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>

namespace osc::sim {

bool ground_collision(const Unit& unit, PhysBody& body, const Vector3& turned, f32 height,
                      const map::Terrain& terrain) {
    const f32 size = unit.size_z() > unit.size_x() ? unit.size_z() : unit.size_x();
    if (height > size * 2.0f) {
        return false;
    }
    struct Probe {
        Vector3 at;
        f32 reach = 0.0f;
    };
    std::array<Probe, 8> probes{};
    u32 count = 0;
    const CollisionShape& shape = unit.collision_shape();
    if (shape.type == CollisionShapeType::BOX) {
        const f32 x[2] = {shape.cx - shape.sx, shape.cx + shape.sx};
        const f32 y[2] = {shape.cy - shape.sy, shape.cy + shape.sy};
        const f32 z[2] = {shape.cz - shape.sz, shape.cz + shape.sz};
        for (u32 i = 0; i < 8; ++i) {
            probes[i] = {{x[i & 1], y[(i >> 1) & 1], z[i >> 2]}, 0.0f};
        }
        count = 8;
    } else if (shape.type == CollisionShapeType::SPHERE) {
        probes[0] = {{shape.cx, shape.cy, shape.cz}, shape.sx};
        count = 1;
    }
    const Vector3 origin{body.centre.x - turned.x, body.centre.y - turned.y,
                         body.centre.z - turned.z};
    const f32 water = terrain.has_water() ? terrain.water_elevation() : -10000.0f;
    const f32 offset = unit.air_combat_rules().ground_collision_offset;
    std::array<GroundContact, 8> contacts{};
    u32 touching = 0;
    bool wet = false;
    for (u32 i = 0; i < count; ++i) {
        const Vector3 at = transform_point_moho(body.orientation, origin, probes[i].at);
        const f32 ground = terrain.get_terrain_height(at.x, at.z);
        if ((probes[i].reach + ground) - offset >= at.y) {
            contacts[touching++] = {at, ground};
        }
        if (!unit.fly_in_water() && water >= at.y) {
            wet = true;
        }
    }
    if (touching > 0) {
        ground_response(body, contacts.data(), touching);
    }
    return touching > 0 || wet;
}

namespace {

struct AirControlOut {
    Vector3 next_air_vel{};
    Vector3 next_air_spin{};
    Quaternion next_ori{};
    f32 next_lift_vel = 0.0f;
    f32 next_altitude = 0.0f;
    Vector3 next_pos{};
    f32 next_airspeed = 0.0f;
    bool touched = false;
};

AirControlOut compute_air_control(const Unit& unit, const Vector3& force, f32 lift, f32 damping,
                                  const AirAxes& axes, bool winged, f32 turn_mult, f32 turn_add,
                                  const SimState* sim, const map::Terrain* terrain, f32 dt) {
    const AirCombatRules& r = unit.air_combat_rules();
    const EntityRegistry* registry = sim ? &sim->entity_registry() : nullptr;
    const f32 inv_load = 1.0f / (registry ? unit.transport_load_factor(*registry) : 1.0f);
    const Vector3 pos = unit.pending_position();
    const Vector3 bone_pos = unit.bone_local_transform(-1).position;
    const Vector3 lever = mult_quad_vec(unit.pending_orientation(), bone_pos);
    PhysBody body;
    body.mass = unit.body_mass();
    body.centre = {lever.x + pos.x, lever.y + pos.y, lever.z + pos.z};
    body.orientation = unit.pending_orientation();
    body.velocity = {unit.air_velocity().x, unit.lift_velocity(), unit.air_velocity().z};
    body.impulse = unit.air_spin();
    AirGains gains;
    gains.k_move = r.k_move;
    gains.k_lift_damping = r.k_lift_damping;
    gains.lift = r.k_lift * inv_load;
    gains.turn = r.k_turn * inv_load * turn_mult + turn_add;
    gains.roll = r.k_roll * inv_load;
    gains.k_turn_damping = r.k_turn_damping;
    gains.k_roll_damping = r.k_roll_damping;
    gains.damping = damping;
    const Vector3 steer{force.x, unit.lift_steer(lift, winged, terrain), force.z};
    const AirControl control = air_control_of(body, attitude_of(axes), steer, gains);
    const Vector3 was = body.velocity;
    integrate_freefall(body, control.force, control.torque, dt);

    const f32 half = dt * 0.5f;
    const f32 floor_here = unit.air_floor(terrain, pos.x + (body.velocity.x + was.x) * half,
                                          pos.z + (body.velocity.z + was.z) * half);
    const Vector3 turned = mult_quad_vec(body.orientation, bone_pos);
    const bool collides = terrain && !(sim && sim->faf_exe()) &&
                          unit.collision_shape().type != CollisionShapeType::NONE;
    bool touched = false;
    if (collides) {
        touched = ground_collision(unit, body, turned,
                                   pos.y - unit.air_floor(terrain, pos.x, pos.z), *terrain);
    }
    Vector3 next{body.centre.x - turned.x, body.centre.y - turned.y, body.centre.z - turned.z};
    f32 lift_velocity = body.velocity.y;
    if (!collides && pos.y + (body.velocity.y + was.y) * half < floor_here) {
        lift_velocity = std::max(lift_velocity, 0.0f);
        next.y = floor_here + (lever.y - turned.y);
    }
    const f32 altitude = next.y - floor_here;
    return {
        {body.velocity.x, 0.0f, body.velocity.z},
        body.impulse,
        body.orientation,
        lift_velocity,
        altitude,
        next,
        std::sqrt(body.velocity.x * body.velocity.x + body.velocity.z * body.velocity.z),
        touched,
    };
}

/// ComputeAirControl's step toward `force`, `lift` and `axes`, integrated as CalcMoveAir does:
/// the body set at the collision box's centre, then the unit put back under it.
bool air_control(Unit& unit, const Vector3& force, f32 lift, f32 damping, const AirAxes& axes,
                 bool winged, f32 turn_mult, f32 turn_add, SimState* sim,
                 const map::Terrain* terrain, f32 dt) {
    const AirControlOut out = compute_air_control(unit, force, lift, damping, axes, winged,
                                                  turn_mult, turn_add, sim, terrain, dt);
    unit.set_air_velocity(out.next_air_vel);
    unit.set_air_spin(out.next_air_spin);
    unit.set_flight_orientation(out.next_ori);
    unit.set_lift_velocity(out.next_lift_vel);
    unit.set_current_altitude(out.next_altitude);
    unit.set_position(out.next_pos);
    unit.set_current_airspeed(out.next_airspeed);
    return out.touched;
}

Vector3 flat_nose(const Unit& unit) {
    const Vector3 nose = forward_moho(unit.pending_orientation());
    return normalized_moho({nose.x, 0.0f, nose.z});
}

/// VecSetLength: `v` scaled to `length`, unless it has none.
void set_length(Vector3& v, f32 length) {
    const f32 len_sq = (v.x * v.x + v.y * v.y) + v.z * v.z;
    if (len_sq > 0.0f) {
        const f32 scale = length / std::sqrt(len_sq);
        v = {v.x * scale, v.y * scale, v.z * scale};
    }
}

/// CalcMoveAir's move: ComputeAirControl steers by it, CalcAirMovementDampingFactor measures it.
struct AirWant {
    Vector3 want;
    Vector3 raw;
    f32 dist = 0.0f;
    f32 height = 0.0f;
};

AirWant air_want(Unit& unit, const AirMove& move, SimState* sim, const map::Terrain* terrain,
                 f32 dt) {
    const Vector3 pos = unit.pending_position();
    const f32 top = unit.max_airspeed() * unit.speed_mult();
    AirWant w;
    w.want = {move.target.x - pos.x, 0.0f, move.target.z - pos.z};
    w.dist = std::sqrt(w.want.x * w.want.x + w.want.z * w.want.z);
    set_length(w.want, move.top_speed ? top : std::min(w.dist, top));
    w.raw = w.want;
    const u32 tick = sim ? sim->tick_count() : unit.next_lift_tick();
    const f32 slow = unit.track_lift_ground(terrain, w.dist, tick, dt, move.landing);
    w.want.x *= slow;
    w.want.z *= slow;
    w.height = pos.y - unit.air_floor(terrain, pos.x, pos.z);
    w.want.y = unit.lift_ground() + move.elevation - pos.y;
    if (move.landing && w.want.y < 0.0f) {
        static const CategoryName kTransportation{"TRANSPORTATION"};
        w.want.y = unit.has_category(kTransportation) ? std::min(w.want.y, -3.0f)
                                                      : std::min(w.want.y * 0.5f, -0.25f);
    }
    if (!(move.landing && move.elevation == 0.0f) && move.elevation > 0.0f &&
        w.height < move.elevation * 0.5f) {
        const Vector3 v0 = unit.air_velocity();
        const f32 lv = unit.lift_velocity();
        if (top * 0.08f > std::sqrt(v0.x * v0.x + lv * lv + v0.z * v0.z)) {
            const f32 ratio = std::min(w.height / move.elevation, 1.0f);
            w.want.x *= ratio;
            w.want.z *= ratio;
        }
    }
    return w;
}

/// Moho's RandomUniformIntRange: [lo, hi); lo when the range is empty.
i32 uniform(SimRandom& rng, i32 lo, i32 hi) {
    return hi <= lo ? lo : static_cast<i32>(rng.next_int(lo, hi - 1));
}

/// Whether `p` is in the playable area, `margin` inside its edge (the whole
/// map counts when there is none).
bool in_map(const SimState& sim, const Unit& unit, const Vector3& p, f32 margin) {
    const ArmyBrain* brain =
        unit.army() >= 0 ? sim.army_at(static_cast<size_t>(unit.army())) : nullptr;
    return within_map(sim, p.x, p.z, margin, brain && brain->use_whole_map());
}

/// Unit::GetVelocity as it stands: off the air layer the motion's mVelocity, which here a unit
/// carried or driving without path tables doesn't keep.
const Vector3& velocity_now(const Unit& unit) {
    const SimState* sim = unit.sim_state();
    const bool kept = sim && sim->moho_pathing() && sim->path_tables() && !unit.transport_id() &&
                      !unit.parent_entity_id();
    return kept && !unit.on_air_layer() ? unit.motion_velocity() : unit.tick_velocity();
}

} // namespace

void air_tactics(AirCombatState& st, const AirCombatRules& r, const AirTacticsInput& in,
                 SimRandom& rng) {
    using M = AirCombatMode;
    const auto prev = static_cast<M>(st.state);
    const f32 dx = in.target.x - in.position.x;
    const f32 dy = in.target.y - in.position.y;
    const f32 dz = in.target.z - in.position.z;
    const f32 horz = std::sqrt(dx * dx + dz * dz);
    const f32 dist = std::sqrt(horz * horz + dy * dy); // 3-D, as Moho's break-off test
    const f32 hx = osc::dmath::sin(in.heading);
    const f32 hz = osc::dmath::cos(in.heading);

    const auto break_off = [&] {
        st.state = static_cast<u8>(M::BreakOff);
        const f32 speed = std::max(in.max_airspeed, 1e-3f);
        const auto lo = static_cast<i32>(std::ceil(in.break_off_distance / speed * 10.0f));
        const auto hi = static_cast<i32>(static_cast<f32>(lo) * r.random_break_off_distance_mult);
        st.timeout_tick = in.tick + static_cast<u32>(std::max(0, uniform(rng, lo, hi)));
    };

    if (prev == M::ReturnToMap && !in.in_map_by_5) return;
    // The target's bearing against the nose, flat (none straight overhead).
    const f32 hdot = horz > 0.0f ? (dx * hx + dz * hz) / horz : 0.0f;
    const bool aligned = hdot > (prev == M::CombatTurn ? 0.0f : 0.866f);
    if (in.target_in_air && !in.in_map) {
        st.state = static_cast<u8>(M::ReturnToMap);
        return;
    }
    if ((prev == M::Combat && in.break_off_trigger > dist) ||
        (r.break_off_if_near_new_target && prev == M::None && in.break_off_distance > horz) ||
        (prev == M::NormalTurn && hdot < 0.0f) ||
        st.sustained_turn_ticks >
            static_cast<i32>(std::floor(r.sustained_turn_threshold * 10.0f))) {
        break_off();
        return;
    }
    const bool timeout_active = st.timeout_tick >= in.tick;
    if (timeout_active && (!aligned || prev == M::BreakOff)) return;
    if (!aligned) {
        bool roll = true;
        if (prev == M::NormalTurn) {
            // Still ahead in three dimensions: the turn goes on.
            const f32 dot3 = dist > 0.0f ? (dx * hx + dz * hz) / dist : 0.0f;
            if (dot3 >= 0.0f) roll = false;
        }
        if (roll) {
            st.state = static_cast<u8>(
                uniform(rng, static_cast<i32>(M::CombatTurn), static_cast<i32>(M::BreakOff)));
            const auto lo =
                static_cast<i32>(std::floor(r.random_min_change_combat_state_time * 10.0f));
            const auto hi =
                static_cast<i32>(std::floor(r.random_max_change_combat_state_time * 10.0f));
            st.timeout_tick = in.tick + static_cast<u32>(std::max(0, uniform(rng, lo, hi)));
        }
        return;
    }
    st.state = static_cast<u8>(M::Combat);
    // An aircraft on its tail, going its way: the chase.
    if (in.target_in_air && in.target_moved &&
        osc::dmath::sin(in.target_heading) * hx + osc::dmath::cos(in.target_heading) * hz > 0.0f)
        st.state = static_cast<u8>(M::NormalTurn);
}

std::optional<Vector3> calc_bomb_drop(const Vector3& v, const Vector3& p, const Vector3& t,
                                      f32 gravity) {
    const f32 g = std::abs(gravity);
    if (g <= 0.0f) return std::nullopt;
    const f32 h = p.y - t.y;      // its height over the target, up
    const f32 vy = std::abs(v.y); // Moho takes the vertical speed's size
    const f32 disc = (h >= 0.0f ? 2.0f : -2.0f) * std::abs(h) * g + vy * vy;
    if (disc < 0.0f) return std::nullopt;
    const f32 root = std::sqrt(disc);
    f32 time = (vy - root) / g;
    if (time < 0.0f) time = (vy + root) / g;
    if (time < 0.0f) return std::nullopt;
    // release = target - (g t^2/2 + v t), gravity pointing down
    return Vector3{t.x - v.x * time, t.y - (-g * time * time * 0.5f + v.y * time),
                   t.z - v.z * time};
}

bool bomb_release_ok(const Vector3& position, f32 heading, const Vector3& release,
                     const Vector3& target, f32 threshold) {
    const f32 rx = release.x - position.x;
    const f32 rz = release.z - position.z;
    const f32 dist = std::sqrt(rx * rx + rz * rz);
    if (dist > threshold) return false;        // not at the release point yet
    if (2.0f * dist <= threshold) return true; // right on it
    const f32 fx = osc::dmath::sin(heading);
    const f32 fz = osc::dmath::cos(heading);
    if (rx * fx + rz * fz > 0.0f) return false; // the point is still ahead
    const f32 tx = target.x - position.x;
    const f32 tz = target.z - position.z;
    return tx * fx + tz * fz >= 0.866f; // and the target still before the nose
}

Vector3 predict_ahead(const Entity& target, f32 seconds) {
    Vector3 at = target.position();
    if (!target.is_unit()) {
        return at;
    }
    const auto& unit = static_cast<const Unit&>(target);
    if (!unit.has_motion()) {
        return at;
    }
    PhysBody body;
    body.mass = unit.body_mass();
    body.orientation = unit.pending_orientation();
    body.impulse = unit.air_spin();
    const Quaternion turn = quat_euler_roll({0.0f, 1.0f, 0.0f}, world_spin(body).y * 0.1f);
    Vector3 step = velocity_now(unit);
    f32 left = seconds * 10.0f;
    while (left > 0.0f) {
        step = mult_quad_vec(turn, step);
        const f32 share = std::min(left, 1.0f);
        at.x += step.x * share;
        at.z += step.z * share;
        left -= 1.0f;
    }
    return at;
}

namespace {

/// fly_attack_run at `at`: `target`'s position, or a ground attack's point
/// (no target).
void fly_run(Unit& unit, const Entity* target, const Vector3& at, SimState& sim,
             const map::Terrain* terrain, f32 dt) {
    using M = AirCombatMode;
    AirCombatState& st = unit.air_combat();
    const AirCombatRules& r = unit.air_combat_rules();
    const Vector3 pos = unit.pending_position();
    const f32 to_x = at.x - pos.x;
    const f32 to_z = at.z - pos.z;
    unit.track_lift_ground(terrain, std::sqrt(to_x * to_x + to_z * to_z), sim.tick_count(), dt);
    st.flying = true;

    const Unit* target_unit =
        target && target->is_unit() ? static_cast<const Unit*>(target) : nullptr;
    AirTacticsInput in;
    in.position = pos;
    in.heading = unit.heading();
    in.target = at;
    in.target_in_air = target_unit && target_unit->layer() == "Air";
    if (target_unit) {
        const Vector3& v = target_unit->velocity();
        in.target_moved = v.x != 0.0f || v.y != 0.0f || v.z != 0.0f;
        in.target_heading = target_unit->heading();
    }
    in.in_map = in_map(sim, unit, pos, 0.0f);
    in.in_map_by_5 = in_map(sim, unit, pos, 5.0f);
    in.tick = sim.tick_count();
    in.max_airspeed = unit.max_airspeed() * unit.speed_mult();
    in.break_off_trigger = r.break_off_trigger * unit.break_off_trigger_mult();
    in.break_off_distance = r.break_off_distance * unit.break_off_distance_mult();
    air_tactics(st, r, in, sim.random());
    const auto mode = static_cast<M>(st.state);

    const Vector3 nose = flat_nose(unit);
    const f32 top = in.max_airspeed;
    const f32 dist = std::sqrt((in.target.x - pos.x) * (in.target.x - pos.x) +
                               (in.target.y - pos.y) * (in.target.y - pos.y) +
                               (in.target.z - pos.z) * (in.target.z - pos.z));
    Vector3 want{in.target.x - pos.x, 0.0f, in.target.z - pos.z};
    f32 length = top;
    bool do_set_length = true;
    switch (mode) {
    case M::Combat:
    case M::NormalTurn:
        if (target_unit && target_unit->is_mobile()) {
            const f32 ahead = r.predict_ahead_for_bomb_drop > 0.0f && !in.target_in_air
                                  ? r.predict_ahead_for_bomb_drop
                                  : 1.0f;
            const Vector3 aim = predict_ahead(*target_unit, ahead);
            want = {aim.x - pos.x, 0.0f, aim.z - pos.z};
        }
        // A moving one, as retail trails it; faf-re's text reads the test the other way.
        if (mode == M::NormalTurn && in.target_in_air && in.target_moved) {
            length = std::max(r.min_airspeed, dist);
        }
        break;
    case M::CombatTurn:
    case M::CombatTurnB:
        length = r.min_airspeed;
        ++st.sustained_turn_ticks;
        break;
    case M::Realign: ++st.sustained_turn_ticks; break;
    case M::BreakOff:
        want = {nose.x * top, 0.0f, nose.z * top};
        do_set_length = false;
        st.sustained_turn_ticks = 0;
        break;
    case M::ReturnToMap:
        if (sim.has_playable_rect()) {
            want = {(sim.playable_x0() + sim.playable_x1()) * 0.5f - pos.x, 0.0f,
                    (sim.playable_z0() + sim.playable_z1()) * 0.5f - pos.z};
        } else {
            want = {};
        }
        st.sustained_turn_ticks = 0;
        break;
    case M::None: length = std::min(std::sqrt(want.x * want.x + want.z * want.z), top); break;
    }

    // CalcDesiredTargetElevation, over the ground where it is headed.
    const f32 floor_there = unit.air_floor(terrain, pos.x + want.x, pos.z + want.z);
    const f32 altitude =
        in.target_in_air && target_unit
            ? std::max(target_unit->elevation_target(), 0.5f * unit.elevation_target()) +
                  floor_there
            : (mode == M::Combat ? r.attack_elevation : unit.elevation_target()) + floor_there;
    want.y = altitude - pos.y;
    if (do_set_length) {
        set_length(want, length);
    }

    const f32 want_len = std::sqrt(want.x * want.x + want.y * want.y + want.z * want.z);
    const Vector3 selected = normalized_moho(want);
    const f32 limited = std::min(std::sqrt(want.x * want.x + want.z * want.z), top);
    const f32 thrust =
        static_cast<u8>(mode) <= static_cast<u8>(M::NormalTurn)
            ? winged_thrust(nose, selected, limited, unit.start_turn_distance(), unit.guarding())
            : 1.0f;
    const Vector3 force{nose.x * limited * thrust, 0.0f, nose.z * limited * thrust};
    const f32 elevation = unit.elevation_target();
    const f32 height = pos.y - unit.air_floor(terrain, pos.x, pos.z);
    const f32 lean =
        unit.has_unit_state("MovingDown") && elevation > 0.0f ? height / elevation : 1.0f;
    const f32 turn_speed =
        (mode == M::CombatTurn ? r.combat_turn_speed : unit.turn_rate_rad()) * unit.turn_mult();
    const AirAxes axes = winged_axes(nose, selected, limited, unit.start_turn_distance(),
                                     turn_speed, r.bank_factor, lean, mode == M::NormalTurn);
    f32 turn_add = 0.0f;
    if (mode == M::Combat || mode == M::NormalTurn) {
        turn_add = axes.wing_blend;
    } else if (mode == M::CombatTurn) {
        turn_add = r.tight_turn_multiplier * axes.wing_blend;
    }
    static const CategoryName kTargetChaser{"TARGETCHASER"};
    const f32 damping = unit.has_category(kTargetChaser)
                            ? 1.0f
                            : air_move_damping(want_len, top, r.k_move, r.k_move_damping);
    air_control(unit, force, want.y, damping, axes, true, 1.0f, turn_add, &sim, terrain, dt);
    unit.set_unit_state("MakingAttackRun",
                        mode == M::Combat || mode == M::NormalTurn || mode == M::BreakOff);
}

} // namespace

void fly_attack_run(Unit& unit, const Entity& target, SimState& sim, const map::Terrain* terrain,
                    f32 dt) {
    fly_run(unit, &target, target.position(), sim, terrain, dt);
}

void fly_attack_run(Unit& unit, const Vector3& at, SimState& sim, const map::Terrain* terrain,
                    f32 dt) {
    fly_run(unit, nullptr, at, sim, terrain, dt);
}

void end_attack_run(Unit& unit) {
    AirCombatState& st = unit.air_combat();
    if (st.state == 0 && !st.flying && !unit.has_unit_state("MakingAttackRun")) return;
    st = AirCombatState{};
    unit.set_unit_state("MakingAttackRun", false);
}

bool circles(const Unit& unit) {
    // ComputeAirControl tests HoverOverAttack before anything else (FAF's
    // exe, 0x006BE83D: `cmp byte [Air+0x79], 0`), so such an aircraft never
    // circles, target or not. faf-re's text gates only the work half.
    const AirCombatRules& r = unit.air_combat_rules();
    return unit.can_fly() && unit.is_air_unit() && !r.winged && !r.hover_over_attack &&
           !unit.is_dying() && !unit.is_being_built() && !flies_winged_on_guard(unit);
}

bool flies_winged_on_guard(const Unit& unit) {
    const AirCombatRules& r = unit.air_combat_rules();
    if (!unit.can_fly() || !unit.is_air_unit() || r.winged || unit.is_dying() ||
        unit.is_being_built())
        return false;
    // UNITSTATE_Guarding lasts the guard task's life; an attack it breaks
    // off for is its own order here, at the head of the queue.
    if (!unit.guarding()) {
        return false;
    }
    const UnitCommand& head = unit.command_queue().front();
    const bool helps = head.from_guard && head.type == CommandType::Repair;
    // The walk to its work is a move task's, which makes it Moving.
    if (head.type != CommandType::Guard &&
        !(helps && !(head.approached && unit.navigator().is_moving()))) {
        return false;
    }
    return !unit.is_building() && !unit.is_repairing() && !unit.has_silo_assist() &&
           !unit.has_unit_state("Ferrying") && !unit.has_unit_state("Attacking");
}

void fly_winged_to(Unit& unit, const Vector3& goal, SimState& sim, const map::Terrain* terrain,
                   f32 dt) {
    unit.air_combat().flying = true;
    AirMove move;
    move.target = goal;
    move.elevation = unit.elevation_target();
    move.winged = true;
    fly_air_move(unit, move, &sim, terrain, dt);
}

bool fly_air_move(Unit& unit, const AirMove& move, SimState* sim, const map::Terrain* terrain,
                  f32 dt) {
    const AirCombatRules& r = unit.air_combat_rules();
    const f32 top = unit.max_airspeed() * unit.speed_mult();
    const AirWant w = air_want(unit, move, sim, terrain, dt);
    const Vector3& want = w.want;
    const Vector3& raw = w.raw;
    const f32 dist = w.dist;
    const f32 height = w.height;
    if (dist > unit.start_turn_distance()) {
        unit.set_unit_state("CannotFindPlaceToLand", false);
    }

    const Quaternion body = unit.pending_orientation();
    const Vector3 nose = flat_nose(unit);
    const f32 want_len = std::sqrt(want.x * want.x + want.y * want.y + want.z * want.z);
    const f32 start_turn = unit.start_turn_distance();
    Vector3 facing = raw;
    if (dist <= start_turn) {
        const Vector3& f = unit.air_facing();
        facing = f.x != 0.0f || f.y != 0.0f || f.z != 0.0f ? normalized_moho(f) : nose;
    }
    Vector3 force{want.x, 0.0f, want.z};
    AirAxes axes;
    const bool winged = r.winged || move.winged;
    if (winged) {
        const f32 limited = std::min(std::sqrt(want.x * want.x + want.z * want.z), top);
        const bool near = start_turn > limited;
        const bool guarding = unit.guarding();
        Vector3 selected = facing;
        if (!near || guarding) {
            selected = normalized_moho(want);
            const f32 thrust = winged_thrust(nose, selected, limited, start_turn, guarding);
            force = {nose.x * limited * thrust, 0.0f, nose.z * limited * thrust};
        }
        const f32 elevation = unit.elevation_target();
        const f32 lean =
            unit.has_unit_state("MovingDown") && elevation > 0.0f ? height / elevation : 1.0f;
        axes = winged_axes(nose, selected, limited, start_turn,
                           unit.turn_rate_rad() * unit.turn_mult(), r.bank_factor, lean);
    } else {
        const f32 elevation = unit.elevation_target();
        axes = hover_axes(body, unit.air_dv(), r.bank_factor, r.bank_forward,
                          elevation > 0.0f ? height / elevation : 1.0f, facing);
    }

    static const CategoryName kTargetChaser{"TARGETCHASER"};
    const f32 damping = unit.has_category(kTargetChaser)
                            ? 1.0f
                            : air_move_damping(want_len, top, r.k_move, r.k_move_damping);
    return air_control(unit, force, want.y, damping, axes, winged, 1.0f, 0.0f, sim, terrain, dt);
}

void circling_draws(AirCombatState& st, const AirCombatRules& r, f32 attack_elevation, u32 tick,
                    SimRandom& rng) {
    if (tick <= st.timeout_tick) return;
    // Moho's ScaleRandomUInt32ToRange, (draw x n) >> 32; the others CRandomStream::FRand's.
    const auto scaled = [&](u32 n) {
        return static_cast<u32>((static_cast<u64>(rng.next_u32()) * n) >> 32);
    };
    if (r.circling_dir_change) st.circle_reverse = scaled(100) > 50;
    const f32 most = r.circling_elevation_ratio * attack_elevation;
    st.circle_elevation = rng.range(-most, most);
    st.circle_radius_ratio = rng.range(r.circling_radius_min, r.circling_radius_max);
    // Floored, as Moho's conversions are (not rounded).
    const auto longest = static_cast<i32>(std::floor(r.circling_change_frequency * 2.0f * 10.0f));
    const auto shortest = static_cast<i32>(std::floor(r.circling_change_frequency * 10.0f));
    st.timeout_tick = tick + static_cast<u32>(shortest) +
                      scaled(static_cast<u32>(std::max(longest - shortest, 0)));
}

CirclingSteer circling_steer(const CirclingInput& in, const map::Terrain* terrain) {
    // The way to the centre, flat; due east when it is overhead.
    Vector3 toward{in.center.x - in.position.x, 0.0f, in.center.z - in.position.z};
    if (toward.z * toward.z + toward.x * toward.x < 0.000001f) {
        toward = {1.0f, 0.0f, 0.0f};
    }
    wm3_normalize(toward);
    // A quarter turn of it, the way round, by Moho's +-90 degree yaw quaternions (their lanes
    // from fcos and fsin) through MultQuadVec.
    constexpr f32 kHalfRoot2 = 0.70710677f;
    const f32 s = in.reverse ? -kHalfRoot2 : kHalfRoot2;
    const Vector3 g = mult_quad_vec({s * 0.0f, s, s * 0.0f, kHalfRoot2}, toward);
    // A MinAirspeed's step that way, put out on the circle.
    Vector3 off{g.x * in.min_airspeed + in.position.x - in.center.x,
                g.y * in.min_airspeed + in.position.y - in.position.y,
                g.z * in.min_airspeed + in.position.z - in.center.z};
    set_length(off, in.radius);
    CirclingSteer out;
    out.aim = {off.x + in.center.x, 0.0f, off.z + in.center.z};
    // faf-re STIMap::GetElevation(int, int): the water's surface over a seabed.
    const f32 ax = std::nearbyint(out.aim.x);
    const f32 az = std::nearbyint(out.aim.z);
    f32 ground = 0.0f;
    if (terrain) {
        ground = in.fly_in_water ? terrain->get_terrain_height(ax, az)
                                 : terrain->get_surface_height(ax, az);
    }
    out.aim.y = in.height + ground;
    Vector3 v{out.aim.x - in.position.x, out.aim.y - in.position.y, out.aim.z - in.position.z};
    const f32 len = std::sqrt((v.z * v.z + v.y * v.y) + v.x * v.x);
    set_length(v, in.max_airspeed > len ? len : in.max_airspeed);
    out.velocity = v;
    out.toward = toward;
    out.facing = osc::dmath::atan2(toward.x, toward.z);
    return out;
}

void fly_circling(Unit& unit, const CircleAround& around, SimState& sim,
                  const map::Terrain* terrain, f32 dt) {
    AirCombatState& st = unit.air_combat();
    const AirCombatRules& r = unit.air_combat_rules();
    const Vector3 pos = unit.pending_position();
    if (!st.flying) {
        // The circling takes over from where it is (Moho's motion target,
        // once stopped).
        st.flying = true;
        st.circle_anchor = pos;
    }
    circling_draws(st, r, r.attack_elevation, sim.tick_count(), sim.random());

    // Its circle: a target weapon's MaxRadius, wider or narrower against
    // an aircraft; else StartTurnDistance. The ratio scales either.
    f32 radius = unit.start_turn_distance() * st.circle_radius_ratio;
    if (around.weapon_radius > 0.0f) {
        radius = around.weapon_radius * st.circle_radius_ratio;
        if (around.target_in_air) {
            radius *= r.circling_radius_vs_air_mult;
        }
    }
    CirclingInput in;
    in.position = pos;
    in.center = around.center;
    in.radius = radius;
    in.min_airspeed = r.circling_min_airspeed;
    in.max_airspeed = unit.max_airspeed();
    in.height = r.attack_elevation + st.circle_elevation;
    in.reverse = st.circle_reverse;
    in.fly_in_water = unit.fly_in_water();
    AirMove move;
    move.target = around.move_goal;
    move.elevation = unit.elevation_target();
    move.top_speed = around.top_speed;
    const AirWant w = air_want(unit, move, &sim, terrain, dt);
    const CirclingSteer steer = circling_steer(in, terrain);

    const f32 top = unit.max_airspeed() * unit.speed_mult();
    static const CategoryName kTargetChaser{"TARGETCHASER"};
    const f32 want_len = std::sqrt(w.want.x * w.want.x + w.want.y * w.want.y + w.want.z * w.want.z);
    const f32 damping = unit.has_category(kTargetChaser)
                            ? 1.0f
                            : air_move_damping(want_len, top, r.k_move, r.k_move_damping);
    const f32 elevation = unit.elevation_target();
    const AirAxes axes =
        hover_axes(unit.pending_orientation(), unit.air_dv(), r.bank_factor, r.bank_forward,
                   elevation > 0.0f ? w.height / elevation : 1.0f, steer.toward);
    air_control(unit, steer.velocity, steer.velocity.y, damping, axes, false, r.circling_turn_mult,
                0.0f, &sim, terrain, dt);
}

namespace {

inline bool air_same_f32(f32 a, f32 b) noexcept {
    return std::bit_cast<u32>(a) == std::bit_cast<u32>(b);
}
inline bool air_same_v3(const Vector3& a, const Vector3& b) noexcept {
    return air_same_f32(a.x, b.x) && air_same_f32(a.y, b.y) && air_same_f32(a.z, b.z);
}
inline bool air_same_shape(const CollisionShape& a, const CollisionShape& b) noexcept {
    return a.type == b.type && air_same_v3({a.cx, a.cy, a.cz}, {b.cx, b.cy, b.cz}) &&
           air_same_v3({a.sx, a.sy, a.sz}, {b.sx, b.sy, b.sz});
}
inline bool air_same_q(const Quaternion& a, const Quaternion& b) noexcept {
    return air_same_f32(a.x, b.x) && air_same_f32(a.y, b.y) && air_same_f32(a.z, b.z) &&
           air_same_f32(a.w, b.w);
}

u32 air_state_bits(const Unit& u) noexcept {
    return (u.has_unit_state(UnitState::MovingDown) ? 1u : 0u) |
           (u.has_unit_state(UnitState::ForceSpeedThrough) ? 2u : 0u) |
           (u.has_unit_state(UnitState::CannotFindPlaceToLand) ? 4u : 0u) |
           (u.has_unit_state(UnitState::Ferrying) ? 8u : 0u) |
           (u.has_unit_state(UnitState::Refueling) ? 16u : 0u) |
           (u.has_unit_state(UnitState::MakingAttackRun) ? 32u : 0u);
}

bool compute_speed_through_readonly(const Unit& u) {
    if (u.has_unit_state(UnitState::Refueling)) {
        return u.navigator().speed_through_goal();
    }
    const auto busy = [](CommandType type) {
        return type == CommandType::Move || type == CommandType::Attack ||
               type == CommandType::Patrol || type == CommandType::Guard;
    };
    bool through = u.has_unit_state(UnitState::ForceSpeedThrough) ||
                   u.has_unit_state(UnitState::CannotFindPlaceToLand);
    const auto& q = u.command_queue();
    if (!through && !q.empty()) {
        const UnitCommand& current = q.front();
        static const CategoryName kExperimental{"EXPERIMENTAL"};
        if (u.guarding() && u.can_fly() && !u.has_unit_state(UnitState::Ferrying) &&
            !u.has_category(kExperimental)) {
            through = true;
        } else {
            through = q.size() > 1 && busy(current.type) && busy(q[1].type);
        }
    }
    return through;
}

AirWant compute_air_want_readonly(const Unit& unit, const AirMove& move,
                                  const map::Terrain* terrain, f32 dt, f32& out_lift_ground,
                                  bool& out_lift_ground_set) {
    const Vector3 pos = unit.pending_position();
    const f32 top = unit.max_airspeed() * unit.speed_mult();
    AirWant w;
    w.want = {move.target.x - pos.x, 0.0f, move.target.z - pos.z};
    w.dist = std::sqrt(w.want.x * w.want.x + w.want.z * w.want.z);
    set_length(w.want, move.top_speed ? top : std::min(w.dist, top));
    w.raw = w.want;
    const f32 slow = unit.track_lift_ground_readonly(terrain, w.dist, dt, move.landing,
                                                     out_lift_ground, out_lift_ground_set);
    w.want.x *= slow;
    w.want.z *= slow;
    w.height = pos.y - unit.air_floor(terrain, pos.x, pos.z);
    w.want.y = out_lift_ground + move.elevation - pos.y;
    if (move.landing && w.want.y < 0.0f) {
        static const CategoryName kTransportation{"TRANSPORTATION"};
        w.want.y = unit.has_category(kTransportation) ? std::min(w.want.y, -3.0f)
                                                      : std::min(w.want.y * 0.5f, -0.25f);
    }
    if (!(move.landing && move.elevation == 0.0f) && move.elevation > 0.0f &&
        w.height < move.elevation * 0.5f) {
        const Vector3 v0 = unit.air_velocity();
        const f32 lv = unit.lift_velocity();
        if (top * 0.08f > std::sqrt(v0.x * v0.x + lv * lv + v0.z * v0.z)) {
            const f32 ratio = std::min(w.height / move.elevation, 1.0f);
            w.want.x *= ratio;
            w.want.z *= ratio;
        }
    }
    return w;
}

void compute_air_move_into(const Unit& unit, const AirMove& move, const Vector3& eff_air_facing,
                           const SimState& sim, const map::Terrain* terrain, f32 dt,
                           AirStepPrepass& out) {
    const AirCombatRules& r = unit.air_combat_rules();
    const f32 top = unit.max_airspeed() * unit.speed_mult();
    out.next_lift_tick = sim.tick_count();
    const AirWant w = compute_air_want_readonly(unit, move, terrain, dt, out.next_lift_ground,
                                                out.next_lift_ground_set);
    const Vector3& want = w.want;
    const Vector3& raw = w.raw;
    const f32 dist = w.dist;
    const f32 height = w.height;
    out.set_cannot_land_false = dist > unit.start_turn_distance();

    const Quaternion body = unit.pending_orientation();
    const Vector3 nose = flat_nose(unit);
    const f32 want_len = std::sqrt(want.x * want.x + want.y * want.y + want.z * want.z);
    const f32 start_turn = unit.start_turn_distance();
    Vector3 facing = raw;
    if (dist <= start_turn) {
        const Vector3& f = eff_air_facing;
        facing = f.x != 0.0f || f.y != 0.0f || f.z != 0.0f ? normalized_moho(f) : nose;
    }
    Vector3 force{want.x, 0.0f, want.z};
    AirAxes axes;
    const bool winged = r.winged || move.winged;
    if (winged) {
        const f32 limited = std::min(std::sqrt(want.x * want.x + want.z * want.z), top);
        const bool near = start_turn > limited;
        const bool guarding = unit.guarding();
        Vector3 selected = facing;
        if (!near || guarding) {
            selected = normalized_moho(want);
            const f32 thrust = winged_thrust(nose, selected, limited, start_turn, guarding);
            force = {nose.x * limited * thrust, 0.0f, nose.z * limited * thrust};
        }
        const f32 elevation = unit.elevation_target();
        const f32 lean = unit.has_unit_state(UnitState::MovingDown) && elevation > 0.0f
                             ? height / elevation
                             : 1.0f;
        axes = winged_axes(nose, selected, limited, start_turn,
                           unit.turn_rate_rad() * unit.turn_mult(), r.bank_factor, lean);
    } else {
        const f32 elevation = unit.elevation_target();
        axes = hover_axes(body, unit.air_dv(), r.bank_factor, r.bank_forward,
                          elevation > 0.0f ? height / elevation : 1.0f, facing);
    }

    static const CategoryName kTargetChaser{"TARGETCHASER"};
    const f32 damping = unit.has_category(kTargetChaser)
                            ? 1.0f
                            : air_move_damping(want_len, top, r.k_move, r.k_move_damping);
    const AirControlOut ctrl = compute_air_control(unit, force, want.y, damping, axes, winged, 1.0f,
                                                   0.0f, &sim, terrain, dt);
    out.next_air_vel = ctrl.next_air_vel;
    out.next_air_spin = ctrl.next_air_spin;
    out.next_ori = ctrl.next_ori;
    out.next_lift_vel = ctrl.next_lift_vel;
    out.next_altitude = ctrl.next_altitude;
    out.next_pos = ctrl.next_pos;
    out.next_airspeed = ctrl.next_airspeed;
}

/// Mirror of `air_tactics` that returns false whenever any RNG draw would be needed.
bool air_tactics_no_rng(AirCombatState& st, const AirCombatRules& r, const AirTacticsInput& in) {
    using M = AirCombatMode;
    const auto prev = static_cast<M>(st.state);
    const f32 dx = in.target.x - in.position.x;
    const f32 dy = in.target.y - in.position.y;
    const f32 dz = in.target.z - in.position.z;
    const f32 horz = std::sqrt(dx * dx + dz * dz);
    const f32 dist = std::sqrt(horz * horz + dy * dy);
    const f32 hx = osc::dmath::sin(in.heading);
    const f32 hz = osc::dmath::cos(in.heading);

    if (prev == M::ReturnToMap && !in.in_map_by_5) return true;
    const f32 hdot = horz > 0.0f ? (dx * hx + dz * hz) / horz : 0.0f;
    const bool aligned = hdot > (prev == M::CombatTurn ? 0.0f : 0.866f);
    if (in.target_in_air && !in.in_map) {
        st.state = static_cast<u8>(M::ReturnToMap);
        return true;
    }
    if ((prev == M::Combat && in.break_off_trigger > dist) ||
        (r.break_off_if_near_new_target && prev == M::None && in.break_off_distance > horz) ||
        (prev == M::NormalTurn && hdot < 0.0f) ||
        st.sustained_turn_ticks >
            static_cast<i32>(std::floor(r.sustained_turn_threshold * 10.0f))) {
        // break_off() draws RNG when hi > lo; defer to serial for exact RNG stream.
        return false;
    }
    const bool timeout_active = st.timeout_tick >= in.tick;
    if (timeout_active && (!aligned || prev == M::BreakOff)) return true;
    if (!aligned) {
        bool roll = true;
        if (prev == M::NormalTurn) {
            const f32 dot3 = dist > 0.0f ? (dx * hx + dz * hz) / dist : 0.0f;
            if (dot3 >= 0.0f) roll = false;
        }
        if (roll) {
            return false; // draws RNG
        }
        return true;
    }
    st.state = static_cast<u8>(M::Combat);
    if (in.target_in_air && in.target_moved &&
        osc::dmath::sin(in.target_heading) * hx + osc::dmath::cos(in.target_heading) * hz > 0.0f)
        st.state = static_cast<u8>(M::NormalTurn);
    return true;
}

} // namespace

bool compute_air_step_prepass(const Unit& unit, const SimState& sim, const map::Terrain* terrain,
                              f32 dt, AirStepPrepass& out) {
    out.kind = AirStepPrepass::Kind::None;
    if (!unit.is_air_unit() || !unit.can_fly() || unit.is_crashing() || unit.is_dying() ||
        unit.is_being_built() || unit.destroyed() || unit.parent_entity_id() ||
        unit.transport_id() || unit.immobile() || unit.is_stunned() || unit.in_layer_transition() ||
        !unit.cargo_ids().empty()) {
        return false;
    }
    // Avoid speculating if fuel could run out this tick and trigger Lua OnRunOutOfFuel.
    if (unit.fuel_ratio() >= 0.0f && unit.fuel_use_time() > 0.0f &&
        unit.fuel_ratio() <= 1.0f / (unit.fuel_use_time() * 10.0f) + 1e-4f) {
        return false;
    }

    const AirCourse& course = unit.air_course();
    out.snapshot_tick = sim.tick_count();
    out.snapshot_state_mask = air_state_bits(unit);
    out.snapshot_lift_ground_set = unit.lift_ground_set();
    out.snapshot_lift_ground = unit.lift_ground();
    out.snapshot_speed_mult = unit.speed_mult();
    out.snapshot_turn_mult = unit.turn_mult();
    out.snapshot_max_airspeed = unit.max_airspeed();
    out.snapshot_elevation_target = unit.elevation_target();
    out.snapshot_pos = unit.pending_position();
    out.snapshot_ori = unit.pending_orientation();
    out.snapshot_air_vel = unit.air_velocity();
    out.snapshot_air_spin = unit.air_spin();
    out.snapshot_lift_vel = unit.lift_velocity();
    out.snapshot_air_dv = unit.air_dv();
    out.snapshot_air_facing = unit.air_facing();
    out.snapshot_shape = unit.collision_shape();
    out.set_cannot_land_false = false;
    out.set_air_facing = false;
    out.set_making_attack_run = false;
    out.making_attack_run = false;

    if (course.kind == AirCourse::Kind::None) {
        const Navigator& nav = unit.navigator();
        if (!unit.nav_requested() || !nav.busy() ||
            nav.status() == Navigator::Status::WaitingForPath) {
            return false;
        }
        const auto& wps = nav.waypoints();
        const size_t wi = nav.waypoint_index();
        if (wps.empty() || wi >= wps.size()) {
            return false;
        }
        const Vector3 wp = sim.keep_motion_target(wps[wi], unit.army());
        const bool is_final = (wi == wps.size() - 1);
        const bool speed_through = compute_speed_through_readonly(unit);
        out.snapshot_wp_index = wi;
        out.snapshot_wp_count = wps.size();
        out.snapshot_goal = wps[wi];
        out.snapshot_motion_target = wp;
        out.snapshot_speed_through = nav.speed_through_goal();
        const Vector3* hold = nav.air_hold();
        out.snapshot_air_hold_set = hold != nullptr;
        out.snapshot_air_hold = hold ? *hold : Vector3{};
        out.nav_speed_through = speed_through;

        Vector3 eff_facing = out.snapshot_air_facing;
        if (!hold || hold->x != wp.x || hold->z != wp.z) {
            const f32 fx = wp.x - out.snapshot_pos.x;
            const f32 fz = wp.z - out.snapshot_pos.z;
            const f32 far = std::sqrt(fx * fx + fz * fz);
            if (far > unit.start_turn_distance()) {
                eff_facing = {fx / far, 0.0f, fz / far};
                out.set_air_facing = true;
                out.new_air_facing = eff_facing;
            }
        }
        AirMove move;
        move.target = wp;
        move.elevation = out.snapshot_elevation_target;
        move.top_speed = speed_through || !is_final;
        compute_air_move_into(unit, move, eff_facing, sim, terrain, dt, out);

        const f32 dist2 = (wp.x - out.next_pos.x) * (wp.x - out.next_pos.x) +
                          (wp.z - out.next_pos.z) * (wp.z - out.next_pos.z);
        f32 tolerance = 0.25f;
        if (!is_final) {
            tolerance = 1.5f; // Navigator::WAYPOINT_TOLERANCE
        } else if (speed_through) {
            const AirCombatRules& r = unit.air_combat_rules();
            tolerance = std::max(tolerance, out.snapshot_max_airspeed * out.snapshot_speed_mult *
                                                (r.winged ? 1.0f : 0.25f));
        }
        out.nav_arrived_final = false;
        out.nav_clear_wps = false;
        out.nav_inc_wp = false;
        if (dist2 <= tolerance * tolerance) {
            if (is_final) {
                out.nav_arrived_final = true;
                out.nav_clear_wps = !speed_through;
            } else {
                out.nav_inc_wp = true;
            }
        }
        out.kind = AirStepPrepass::Kind::NavAir;
        return true;
    }

    if (course.kind == AirCourse::Kind::Winged) {
        out.snapshot_goal = course.at;
        AirMove move;
        move.target = course.at;
        move.elevation = out.snapshot_elevation_target;
        move.winged = true;
        compute_air_move_into(unit, move, out.snapshot_air_facing, sim, terrain, dt, out);
        out.kind = AirStepPrepass::Kind::Winged;
        return true;
    }

    if (course.kind == AirCourse::Kind::Circle) {
        AirCombatState st = unit.air_combat();
        if (sim.tick_count() > st.timeout_tick) {
            return false; // circling_draws will draw RNG
        }
        out.snapshot_combat = st;
        out.snapshot_circle = course.around;
        if (!st.flying) {
            st.flying = true;
            st.circle_anchor = out.snapshot_pos;
        }
        const AirCombatRules& r = unit.air_combat_rules();
        const CircleAround& around = course.around;
        f32 radius = unit.start_turn_distance() * st.circle_radius_ratio;
        if (around.weapon_radius > 0.0f) {
            radius = around.weapon_radius * st.circle_radius_ratio;
            if (around.target_in_air) {
                radius *= r.circling_radius_vs_air_mult;
            }
        }
        CirclingInput in;
        in.position = out.snapshot_pos;
        in.center = around.center;
        in.radius = radius;
        in.min_airspeed = r.circling_min_airspeed;
        in.max_airspeed = out.snapshot_max_airspeed;
        in.height = r.attack_elevation + st.circle_elevation;
        in.reverse = st.circle_reverse;
        in.fly_in_water = unit.fly_in_water();

        AirMove move;
        move.target = around.move_goal;
        move.elevation = out.snapshot_elevation_target;
        move.top_speed = around.top_speed;
        out.next_lift_tick = sim.tick_count();
        const AirWant w = compute_air_want_readonly(unit, move, terrain, dt, out.next_lift_ground,
                                                    out.next_lift_ground_set);
        const CirclingSteer steer = circling_steer(in, terrain);
        const f32 top = out.snapshot_max_airspeed * out.snapshot_speed_mult;
        static const CategoryName kTargetChaser{"TARGETCHASER"};
        const f32 want_len =
            std::sqrt(w.want.x * w.want.x + w.want.y * w.want.y + w.want.z * w.want.z);
        const f32 damping = unit.has_category(kTargetChaser)
                                ? 1.0f
                                : air_move_damping(want_len, top, r.k_move, r.k_move_damping);
        const AirAxes axes = hover_axes(
            out.snapshot_ori, out.snapshot_air_dv, r.bank_factor, r.bank_forward,
            out.snapshot_elevation_target > 0.0f ? w.height / out.snapshot_elevation_target : 1.0f,
            steer.toward);
        const AirControlOut ctrl =
            compute_air_control(unit, steer.velocity, steer.velocity.y, damping, axes, false,
                                r.circling_turn_mult, 0.0f, &sim, terrain, dt);
        out.next_air_vel = ctrl.next_air_vel;
        out.next_air_spin = ctrl.next_air_spin;
        out.next_ori = ctrl.next_ori;
        out.next_lift_vel = ctrl.next_lift_vel;
        out.next_altitude = ctrl.next_altitude;
        out.next_pos = ctrl.next_pos;
        out.next_airspeed = ctrl.next_airspeed;
        out.next_combat = st;
        out.kind = AirStepPrepass::Kind::Circle;
        return true;
    }

    if (course.kind == AirCourse::Kind::Run) {
        using M = AirCombatMode;
        const Entity* target = nullptr;
        Vector3 at = course.at;
        if (course.target_id) {
            target = sim.entity_registry().find(course.target_id);
            if (!target || target->destroyed()) return false;
            at = target->position();
        }
        const Unit* target_unit =
            target && target->is_unit() ? static_cast<const Unit*>(target) : nullptr;
        AirCombatState st = unit.air_combat();
        out.snapshot_combat = st;
        out.snapshot_target_id = course.target_id;
        out.snapshot_target_pos = at;
        out.snapshot_target_in_air = target_unit && target_unit->layer_enum() == UnitLayer::Air;
        out.snapshot_target_mobile = target_unit && target_unit->is_mobile();
        out.snapshot_target_vel = target_unit ? target_unit->velocity() : Vector3{};
        out.snapshot_target_step = target_unit ? velocity_now(*target_unit) : Vector3{};
        out.snapshot_target_spin = target_unit ? target_unit->air_spin() : Vector3{};
        out.snapshot_target_body = target_unit ? target_unit->pending_orientation() : Quaternion{};
        out.snapshot_target_heading = target_unit ? target_unit->heading() : 0.0f;
        out.snapshot_target_elevation = target_unit ? target_unit->elevation_target() : 0.0f;

        const AirCombatRules& r = unit.air_combat_rules();
        const Vector3 pos = out.snapshot_pos;
        const f32 to_x = at.x - pos.x;
        const f32 to_z = at.z - pos.z;
        out.next_lift_tick = sim.tick_count();
        (void)unit.track_lift_ground_readonly(terrain, std::sqrt(to_x * to_x + to_z * to_z), dt,
                                              false, out.next_lift_ground,
                                              out.next_lift_ground_set);
        st.flying = true;

        AirTacticsInput in;
        in.position = pos;
        in.heading = unit.heading();
        in.target = at;
        in.target_in_air = out.snapshot_target_in_air;
        if (target_unit) {
            const Vector3& v = out.snapshot_target_vel;
            in.target_moved = v.x != 0.0f || v.y != 0.0f || v.z != 0.0f;
            in.target_heading = out.snapshot_target_heading;
        }
        in.in_map = in_map(sim, unit, pos, 0.0f);
        in.in_map_by_5 = in_map(sim, unit, pos, 5.0f);
        in.tick = sim.tick_count();
        in.max_airspeed = out.snapshot_max_airspeed * out.snapshot_speed_mult;
        in.break_off_trigger = r.break_off_trigger * unit.break_off_trigger_mult();
        in.break_off_distance = r.break_off_distance * unit.break_off_distance_mult();
        if (!air_tactics_no_rng(st, r, in)) {
            return false;
        }
        const auto mode = static_cast<M>(st.state);

        const Vector3 nose = flat_nose(unit);
        const f32 top = in.max_airspeed;
        const f32 dist = std::sqrt((in.target.x - pos.x) * (in.target.x - pos.x) +
                                   (in.target.y - pos.y) * (in.target.y - pos.y) +
                                   (in.target.z - pos.z) * (in.target.z - pos.z));
        Vector3 want{in.target.x - pos.x, 0.0f, in.target.z - pos.z};
        f32 length = top;
        bool do_set_length = true;
        switch (mode) {
        case M::Combat:
        case M::NormalTurn:
            if (target_unit && out.snapshot_target_mobile) {
                const f32 ahead = r.predict_ahead_for_bomb_drop > 0.0f && !in.target_in_air
                                      ? r.predict_ahead_for_bomb_drop
                                      : 1.0f;
                const Vector3 aim = predict_ahead(*target_unit, ahead);
                want = {aim.x - pos.x, 0.0f, aim.z - pos.z};
            }
            if (mode == M::NormalTurn && in.target_in_air && in.target_moved) {
                length = std::max(r.min_airspeed, dist);
            }
            break;
        case M::CombatTurn:
        case M::CombatTurnB:
            length = r.min_airspeed;
            ++st.sustained_turn_ticks;
            break;
        case M::Realign: ++st.sustained_turn_ticks; break;
        case M::BreakOff:
            want = {nose.x * top, 0.0f, nose.z * top};
            do_set_length = false;
            st.sustained_turn_ticks = 0;
            break;
        case M::ReturnToMap:
            if (sim.has_playable_rect()) {
                want = {(sim.playable_x0() + sim.playable_x1()) * 0.5f - pos.x, 0.0f,
                        (sim.playable_z0() + sim.playable_z1()) * 0.5f - pos.z};
            } else {
                want = {};
            }
            st.sustained_turn_ticks = 0;
            break;
        case M::None: length = std::min(std::sqrt(want.x * want.x + want.z * want.z), top); break;
        }

        const f32 floor_there = unit.air_floor(terrain, pos.x + want.x, pos.z + want.z);
        const f32 altitude =
            in.target_in_air && target_unit
                ? std::max(out.snapshot_target_elevation, 0.5f * out.snapshot_elevation_target) +
                      floor_there
                : (mode == M::Combat ? r.attack_elevation : out.snapshot_elevation_target) +
                      floor_there;
        want.y = altitude - pos.y;
        if (do_set_length) {
            set_length(want, length);
        }

        const f32 want_len = std::sqrt(want.x * want.x + want.y * want.y + want.z * want.z);
        const Vector3 selected = normalized_moho(want);
        const f32 limited = std::min(std::sqrt(want.x * want.x + want.z * want.z), top);
        const f32 thrust = static_cast<u8>(mode) <= static_cast<u8>(M::NormalTurn)
                               ? winged_thrust(nose, selected, limited, unit.start_turn_distance(),
                                               unit.guarding())
                               : 1.0f;
        const Vector3 force{nose.x * limited * thrust, 0.0f, nose.z * limited * thrust};
        const f32 elevation = out.snapshot_elevation_target;
        const f32 height = pos.y - unit.air_floor(terrain, pos.x, pos.z);
        const f32 lean = unit.has_unit_state(UnitState::MovingDown) && elevation > 0.0f
                             ? height / elevation
                             : 1.0f;
        const f32 turn_speed =
            (mode == M::CombatTurn ? r.combat_turn_speed : unit.turn_rate_rad()) *
            out.snapshot_turn_mult;
        const AirAxes axes = winged_axes(nose, selected, limited, unit.start_turn_distance(),
                                         turn_speed, r.bank_factor, lean, mode == M::NormalTurn);
        f32 turn_add = 0.0f;
        if (mode == M::Combat || mode == M::NormalTurn) {
            turn_add = axes.wing_blend;
        } else if (mode == M::CombatTurn) {
            turn_add = r.tight_turn_multiplier * axes.wing_blend;
        }
        static const CategoryName kTargetChaser{"TARGETCHASER"};
        const f32 damping = unit.has_category(kTargetChaser)
                                ? 1.0f
                                : air_move_damping(want_len, top, r.k_move, r.k_move_damping);
        const AirControlOut ctrl = compute_air_control(unit, force, want.y, damping, axes, true,
                                                       1.0f, turn_add, &sim, terrain, dt);
        out.next_air_vel = ctrl.next_air_vel;
        out.next_air_spin = ctrl.next_air_spin;
        out.next_ori = ctrl.next_ori;
        out.next_lift_vel = ctrl.next_lift_vel;
        out.next_altitude = ctrl.next_altitude;
        out.next_pos = ctrl.next_pos;
        out.next_airspeed = ctrl.next_airspeed;
        out.next_combat = st;
        out.set_making_attack_run = true;
        out.making_attack_run = mode == M::Combat || mode == M::NormalTurn || mode == M::BreakOff;
        out.kind = AirStepPrepass::Kind::Run;
        return true;
    }

    return false;
}

bool apply_air_step_prepass(Unit& unit, SimState& sim, const AirStepPrepass& pre) {
    if (pre.kind == AirStepPrepass::Kind::None || !unit.is_air_unit() || unit.transport_id() ||
        unit.is_dying() || unit.is_being_built() || unit.destroyed() || !unit.cargo_ids().empty() ||
        pre.snapshot_tick != sim.tick_count() || pre.snapshot_state_mask != air_state_bits(unit) ||
        pre.snapshot_lift_ground_set != unit.lift_ground_set() ||
        !air_same_f32(pre.snapshot_lift_ground, unit.lift_ground()) ||
        !air_same_f32(pre.snapshot_speed_mult, unit.speed_mult()) ||
        !air_same_f32(pre.snapshot_turn_mult, unit.turn_mult()) ||
        !air_same_f32(pre.snapshot_max_airspeed, unit.max_airspeed()) ||
        !air_same_f32(pre.snapshot_elevation_target, unit.elevation_target()) ||
        !air_same_v3(pre.snapshot_pos, unit.pending_position()) ||
        !air_same_q(pre.snapshot_ori, unit.pending_orientation()) ||
        !air_same_v3(pre.snapshot_air_vel, unit.air_velocity()) ||
        !air_same_v3(pre.snapshot_air_spin, unit.air_spin()) ||
        !air_same_f32(pre.snapshot_lift_vel, unit.lift_velocity()) ||
        !air_same_v3(pre.snapshot_air_dv, unit.air_dv()) ||
        !air_same_v3(pre.snapshot_air_facing, unit.air_facing()) ||
        !air_same_shape(pre.snapshot_shape, unit.collision_shape())) {
        return false;
    }

    const AirCourse& course = unit.air_course();
    if (pre.kind == AirStepPrepass::Kind::NavAir) {
        if (course.kind != AirCourse::Kind::None || !unit.nav_requested()) return false;
        const Navigator& nav = unit.navigator();
        if (!nav.busy() || nav.status() == Navigator::Status::WaitingForPath ||
            nav.waypoint_index() != pre.snapshot_wp_index ||
            nav.waypoints().size() != pre.snapshot_wp_count ||
            nav.speed_through_goal() != pre.snapshot_speed_through ||
            !air_same_v3(nav.waypoints()[pre.snapshot_wp_index], pre.snapshot_goal) ||
            !air_same_v3(sim.keep_motion_target(pre.snapshot_goal, unit.army()),
                         pre.snapshot_motion_target)) {
            return false;
        }
        const Vector3* hold = nav.air_hold();
        if ((hold != nullptr) != pre.snapshot_air_hold_set ||
            (hold && !air_same_v3(*hold, pre.snapshot_air_hold))) {
            return false;
        }
        unit.navigator().set_ended(false);
        if (!unit.has_unit_state(UnitState::Refueling)) {
            unit.navigator().set_speed_through_goal(pre.nav_speed_through);
        }
        if (pre.set_air_facing) {
            unit.set_air_facing(pre.new_air_facing);
        }
        unit.apply_lift_ground_state(pre.next_lift_tick, pre.next_lift_ground,
                                     pre.next_lift_ground_set);
        if (pre.set_cannot_land_false) {
            unit.set_unit_state(UnitState::CannotFindPlaceToLand, false);
        }
        unit.set_air_velocity(pre.next_air_vel);
        unit.set_air_spin(pre.next_air_spin);
        unit.set_flight_orientation(pre.next_ori);
        unit.set_lift_velocity(pre.next_lift_vel);
        unit.set_current_altitude(pre.next_altitude);
        unit.set_position(pre.next_pos);
        unit.set_current_airspeed(pre.next_airspeed);
        unit.navigator().apply_air_prepass(pre.snapshot_motion_target, pre.nav_arrived_final,
                                           pre.nav_clear_wps, pre.nav_inc_wp);
        unit.navigator().set_ended(!unit.navigator().busy());
        if (unit.navigator().ended()) {
            unit.wake_orders();
        }
        return true;
    }

    if (pre.kind == AirStepPrepass::Kind::Winged) {
        if (course.kind != AirCourse::Kind::Winged || !air_same_v3(course.at, pre.snapshot_goal)) {
            return false;
        }
        unit.navigator().set_ended(false);
        unit.air_combat().flying = true;
        unit.apply_lift_ground_state(pre.next_lift_tick, pre.next_lift_ground,
                                     pre.next_lift_ground_set);
        if (pre.set_cannot_land_false) {
            unit.set_unit_state(UnitState::CannotFindPlaceToLand, false);
        }
        unit.set_air_velocity(pre.next_air_vel);
        unit.set_air_spin(pre.next_air_spin);
        unit.set_flight_orientation(pre.next_ori);
        unit.set_lift_velocity(pre.next_lift_vel);
        unit.set_current_altitude(pre.next_altitude);
        unit.set_position(pre.next_pos);
        unit.set_current_airspeed(pre.next_airspeed);
        return true;
    }

    if (pre.kind == AirStepPrepass::Kind::Circle) {
        if (course.kind != AirCourse::Kind::Circle) return false;
        const AirCombatState& cur_st = unit.air_combat();
        if (cur_st.state != pre.snapshot_combat.state ||
            cur_st.flying != pre.snapshot_combat.flying ||
            cur_st.timeout_tick != pre.snapshot_combat.timeout_tick ||
            cur_st.circle_reverse != pre.snapshot_combat.circle_reverse ||
            !air_same_f32(cur_st.circle_elevation, pre.snapshot_combat.circle_elevation) ||
            !air_same_f32(cur_st.circle_radius_ratio, pre.snapshot_combat.circle_radius_ratio) ||
            !air_same_v3(course.around.center, pre.snapshot_circle.center) ||
            !air_same_v3(course.around.move_goal, pre.snapshot_circle.move_goal) ||
            !air_same_f32(course.around.weapon_radius, pre.snapshot_circle.weapon_radius) ||
            course.around.target_in_air != pre.snapshot_circle.target_in_air ||
            course.around.top_speed != pre.snapshot_circle.top_speed) {
            return false;
        }
        unit.navigator().set_ended(false);
        unit.air_combat() = pre.next_combat;
        unit.apply_lift_ground_state(pre.next_lift_tick, pre.next_lift_ground,
                                     pre.next_lift_ground_set);
        unit.set_air_velocity(pre.next_air_vel);
        unit.set_air_spin(pre.next_air_spin);
        unit.set_flight_orientation(pre.next_ori);
        unit.set_lift_velocity(pre.next_lift_vel);
        unit.set_current_altitude(pre.next_altitude);
        unit.set_position(pre.next_pos);
        unit.set_current_airspeed(pre.next_airspeed);
        return true;
    }

    if (pre.kind == AirStepPrepass::Kind::Run) {
        if (course.kind != AirCourse::Kind::Run || course.target_id != pre.snapshot_target_id) {
            return false;
        }
        const AirCombatState& cur_st = unit.air_combat();
        if (cur_st.state != pre.snapshot_combat.state ||
            cur_st.flying != pre.snapshot_combat.flying ||
            cur_st.timeout_tick != pre.snapshot_combat.timeout_tick ||
            cur_st.sustained_turn_ticks != pre.snapshot_combat.sustained_turn_ticks) {
            return false;
        }
        if (course.target_id) {
            const Entity* target = sim.entity_registry().find(course.target_id);
            if (!target || target->destroyed() ||
                !air_same_v3(target->position(), pre.snapshot_target_pos)) {
                return false;
            }
            const Unit* tu = target->is_unit() ? static_cast<const Unit*>(target) : nullptr;
            if ((tu && tu->layer_enum() == UnitLayer::Air) != pre.snapshot_target_in_air ||
                (tu && tu->is_mobile()) != pre.snapshot_target_mobile) {
                return false;
            }
            if (tu && (!air_same_v3(tu->velocity(), pre.snapshot_target_vel) ||
                       !air_same_v3(velocity_now(*tu), pre.snapshot_target_step) ||
                       !air_same_v3(tu->air_spin(), pre.snapshot_target_spin) ||
                       !air_same_q(tu->pending_orientation(), pre.snapshot_target_body) ||
                       !air_same_f32(tu->heading(), pre.snapshot_target_heading) ||
                       !air_same_f32(tu->elevation_target(), pre.snapshot_target_elevation))) {
                return false;
            }
        } else if (!air_same_v3(course.at, pre.snapshot_target_pos)) {
            return false;
        }
        unit.navigator().set_ended(false);
        unit.air_combat() = pre.next_combat;
        unit.apply_lift_ground_state(pre.next_lift_tick, pre.next_lift_ground,
                                     pre.next_lift_ground_set);
        unit.set_air_velocity(pre.next_air_vel);
        unit.set_air_spin(pre.next_air_spin);
        unit.set_flight_orientation(pre.next_ori);
        unit.set_lift_velocity(pre.next_lift_vel);
        unit.set_current_altitude(pre.next_altitude);
        unit.set_position(pre.next_pos);
        unit.set_current_airspeed(pre.next_airspeed);
        if (pre.set_making_attack_run) {
            unit.set_unit_state(UnitState::MakingAttackRun, pre.making_attack_run);
        }
        return true;
    }

    return false;
}

} // namespace osc::sim
