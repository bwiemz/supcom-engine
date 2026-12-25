#pragma once

// A winged aircraft's attack runs, as Moho flies them: the combat state
// machine (CUnitMotion::ComputeAirCombatTactics), the airframe's lag in a
// run, and where a bomb must leave to land on its target (CalcBombDrop,
// UnitWeapon::CanFire). docs/plans/2026-10-05-air-attack-runs-design.md.
// And a hovering aircraft's circling (CalcCirclingOrientation; roadmap
// item 6).

#include "core/types.hpp"
#include "sim/unit.hpp"

#include <optional>

namespace osc::map {
class Terrain;
}

namespace osc::sim {

class SimState;
class SimRandom;
struct PhysBody;

/// Moho's EAirCombatState.
enum class AirCombatMode : u8 {
    None = 0,
    Combat = 1,
    NormalTurn = 2,
    CombatTurn = 3,
    CombatTurnB = 4,
    Realign = 5,
    BreakOff = 6,
    ReturnToMap = 7,
};

/// The geometry a tactics step looks at (so the rules can be tested alone).
struct AirTacticsInput {
    Vector3 position;               ///< the aircraft's
    Vector3 nose{0.0f, 0.0f, 1.0f}; ///< its forward axis, flat, of length 1
    Vector3 target;                 ///< the target's position
    bool target_in_air = false;
    bool target_moved = false; ///< between its last two committed positions
    Vector3 target_forward{};  ///< its committed orientation's forward axis
    bool in_map = true;        ///< the aircraft is in the playable area
    bool in_map_by_5 = true;   ///< ... and 5 inside its edge
    u32 tick = 0;
    f32 max_airspeed = 0.0f;       ///< MaxAirspeed x its speed multiplier
    f32 break_off_trigger = 0.0f;  ///< x its script's multiplier
    f32 break_off_distance = 0.0f; ///< x its script's multiplier
};

/// One tick of Moho's ComputeAirCombatTactics: the next combat state, its
/// timeout and the turning count, drawing from `rng` as Moho draws. The
/// result is in `state`; rules are the aircraft's blueprint's.
void air_tactics(AirCombatState& state, const AirCombatRules& rules, const AirTacticsInput& in,
                 SimRandom& rng);

/// The velocity ComputeAirCombatTactics asks in Combat, NormalTurn, the combat turns and Realign,
/// flat, before its height; VecSetLength then makes it `length` long.
struct AirRunWant {
    Vector3 velocity;
    f32 length = 0.0f;
};
/// `ahead`: where a mobile target will be (predict_ahead), none for an immobile one.
AirRunWant air_run_want(AirCombatMode mode, const AirCombatRules& rules, const AirTacticsInput& in,
                        const std::optional<Vector3>& ahead);

/// Moho's CalcBombDrop: where the aircraft must be for a bomb dropped now
/// with its velocity (per second) to land on `target`, falling at
/// `gravity`; none when no fall reaches it.
std::optional<Vector3> calc_bomb_drop(const Vector3& velocity, const Vector3& position,
                                      const Vector3& target, f32 gravity);

/// Moho's bomb release gate (UnitWeapon::CanFire, winged): at the release
/// point, within `threshold` (BombDropThreshold); half that out, only with
/// the point behind or abeam and the target still ahead. faf-re's text has
/// the two outer answers swapped, which drops long before the point; this is
/// the reading under which the bombs land on the target (the design's §3.3).
bool bomb_release_ok(const Vector3& position, f32 heading, const Vector3& release,
                     const Vector3& target, f32 threshold);

/// Unit::PredictAheadBomb: where `target` will be in `seconds`, its velocity turned
/// each tick by its spin.
Vector3 predict_ahead(const Entity& target, f32 seconds);

/// A winged aircraft attacking `target` this tick: its tactics, the velocity
/// they ask (ComputeAirCombatTactics), and the air controller toward it as
/// in any flight (ComputeAirControl, CalcWingedOrientation in its combat
/// state). Sets or clears its MakingAttackRun state.
void fly_attack_run(Unit& unit, const Entity& target, SimState& sim, const map::Terrain* terrain,
                    f32 dt);
/// The same at a point on the ground: a ground attack order's runs.
void fly_attack_run(Unit& unit, const Vector3& at, SimState& sim, const map::Terrain* terrain,
                    f32 dt);

/// The run ended: its combat state goes back to None, and the airframe to
/// the plain flight, at the speed it had.
void end_attack_run(Unit& unit);

/// A hovering aircraft that circles rather than hangs still: a flier in the
/// air, not winged and not HoverOverAttack (Moho's ComputeAirControl; its
/// target or its work decide when), and not flying winged on guard.
bool circles(const Unit& unit);

/// A hovering aircraft (not Air.Winged) on a guard order with nothing to do
/// -- not attacking, building, repairing or ferrying -- flies as a winged
/// one (Moho's ComputeAirControl, 0x006BE6B0: the hover family only
/// `!Guarding || Moving || Ferrying || Attacking || Building || Repairing`).
/// Reclaim and capture don't count. HoverOverAttack doesn't spare it.
bool flies_winged_on_guard(const Unit& unit);

/// Its flight then: fly_air_move toward `goal` with CalcWingedOrientation,
/// guarding. It never circles.
void fly_winged_to(Unit& unit, const Vector3& goal, SimState& sim, const map::Terrain* terrain,
                   f32 dt);

/// Moho's CUnitMotion target out of combat.
struct AirMove {
    Vector3 target{};
    f32 elevation = 0.0f;
    bool top_speed = false;
    bool landing = false;
    bool winged = false; ///< a hovering one's winged flight on guard
};

/// One tick of Moho's CalcMoveAir out of combat; whether it met the ground (ground_collision).
bool fly_air_move(Unit& unit, const AirMove& move, SimState* sim, const map::Terrain* terrain,
                  f32 dt);

/// CUnitMotion::HandleGroundCollision, which retail's CalcMoveAir runs after its step and FAF's
/// does not: whether `body` met the ground (and is pushed out) or, unless it flies in it, water.
bool ground_collision(const Unit& unit, PhysBody& body, const Vector3& turned, f32 height,
                      const map::Terrain& terrain);

/// Moho's re-pick in CalcCirclingOrientation, once `tick` is past the
/// state's timeout. In order, it draws:
/// 1. the way round (only with CirclingDirChange);
/// 2. the height off AttackElevation, within +-CirclingElevationChangeRatio
///    of it;
/// 3. the radius's ratio;
/// 4. the next timeout, CirclingFlightChangeFrequency to twice that on.
void circling_draws(AirCombatState& state, const AirCombatRules& rules, f32 attack_elevation,
                    u32 tick, SimRandom& rng);

/// The geometry one circling tick looks at.
struct CirclingInput {
    Vector3 position;  ///< the aircraft's
    Vector3 center;    ///< what it circles
    f32 radius = 0.0f; ///< its circle's (the ratio applied)
    f32 min_airspeed = 0.0f;
    f32 max_airspeed = 0.0f;
    f32 height = 0.0f; ///< AttackElevation plus the drawn offset
    bool reverse = false;
    bool fly_in_water = false; ///< Air.FlyInWater
};

/// What the circling asks this tick (CalcCirclingOrientation).
struct CirclingSteer {
    Vector3 aim;       ///< the point on the circle it makes for
    Vector3 velocity;  ///< per second: to the aim, at most MaxAirspeed
    Vector3 toward;    ///< the way to the centre, flat
    f32 facing = 0.0f; ///< its nose, at the centre: atan2(x, z)
};

/// Moho's aim: the circle's point a MinAirspeed's step round from where
/// the aircraft is, at its height over the terrain or the water there (the
/// terrain only if it flies in water), at the nearest whole coordinates. Its
/// velocity heads there, in three dimensions.
CirclingSteer circling_steer(const CirclingInput& in, const map::Terrain* terrain);

/// One tick of a hovering aircraft circling: the re-pick, the aim, and the
/// air controller toward it, its nose to the centre (CalcHoverOrientation)
/// under KTurn x CirclingTurnMult.
void fly_circling(Unit& unit, const CircleAround& around, SimState& sim,
                  const map::Terrain* terrain, f32 dt);

/// W9-P5: Pure read-only parallel prepass for aircraft flight kinematics in
/// `Sim::entities_units_par`. Bit-exact to serial `Unit::step_course` / `Navigator::update_air` /
/// `fly_winged_to` / non-RNG `fly_circling` & `fly_attack_run`.
struct AirStepPrepass {
    enum class Kind : u8 { None = 0, NavAir = 1, Winged = 2, Circle = 3, Run = 4 };

    Kind kind = Kind::None;
    bool set_cannot_land_false = false;
    bool set_air_facing = false;
    bool set_making_attack_run = false;
    bool making_attack_run = false;
    bool nav_speed_through = false;
    bool nav_arrived_final = false;
    bool nav_clear_wps = false;
    bool nav_inc_wp = false;

    // Input snapshot for bit-exact serial validation.
    u32 snapshot_tick = 0;
    u32 snapshot_state_mask = 0;
    bool snapshot_lift_ground_set = false;
    bool snapshot_air_hold_set = false;
    bool snapshot_speed_through = false;
    bool snapshot_target_in_air = false;
    bool snapshot_target_mobile = false;
    bool snapshot_target_moved = false;
    f32 snapshot_lift_ground = 0.0f;
    f32 snapshot_speed_mult = 1.0f;
    f32 snapshot_turn_mult = 1.0f;
    f32 snapshot_max_airspeed = 0.0f;
    f32 snapshot_elevation_target = 0.0f;
    f32 snapshot_target_elevation = 0.0f;
    Vector3 snapshot_pos{};
    Quaternion snapshot_ori{};
    Vector3 snapshot_air_vel{};
    Vector3 snapshot_air_spin{};
    f32 snapshot_lift_vel = 0.0f;
    Vector3 snapshot_air_dv{};
    Vector3 snapshot_air_facing{};
    Vector3 snapshot_air_hold{};
    Vector3 snapshot_goal{};
    Vector3 snapshot_motion_target{};
    EntityId snapshot_target_id{};
    Vector3 snapshot_target_pos{};
    Vector3 snapshot_target_step{};
    Vector3 snapshot_target_spin{};
    Quaternion snapshot_target_body{};
    Quaternion snapshot_target_ori{};
    size_t snapshot_wp_index = 0;
    size_t snapshot_wp_count = 0;
    AirCombatState snapshot_combat{};
    CircleAround snapshot_circle{};
    CollisionShape snapshot_shape{};

    // Outputs to commit serially.
    u32 next_lift_tick = 0;
    f32 next_lift_ground = 0.0f;
    bool next_lift_ground_set = false;
    Vector3 new_air_facing{};
    Vector3 next_air_vel{};
    Vector3 next_air_spin{};
    Quaternion next_ori{};
    f32 next_lift_vel = 0.0f;
    f32 next_altitude = 0.0f;
    Vector3 next_pos{};
    f32 next_airspeed = 0.0f;
    AirCombatState next_combat{};
};

/// Compute read-only aircraft step prepass into `out`. Returns true if `out` is valid.
bool compute_air_step_prepass(const Unit& unit, const SimState& sim, const map::Terrain* terrain,
                              f32 dt, AirStepPrepass& out);

/// Validate and commit a precomputed `AirStepPrepass` on `unit`. Returns true if committed.
bool apply_air_step_prepass(Unit& unit, SimState& sim, const AirStepPrepass& pre);

} // namespace osc::sim
