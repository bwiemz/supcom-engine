#pragma once

#include "core/types.hpp"
#include "sim/entity.hpp" // Vector3
#include "sim/path_navigator.hpp"
#include "sim/path_spline.hpp"
#include "sim/prepare_move.hpp"

#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace osc {
class WorkerPool;
}

namespace osc::map {
class Pathfinder;
class Terrain;
}

namespace osc::sim {
class ArmyBrain;
class PathTables;
class SimState;
class Unit;
struct UnitStepPrepass;

class Navigator : private path::PathNavigator::Owner {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    /// Idle: no goal. Moving: following a path. WaitingForPath: the per-tick
    /// pathfinding budget was spent; the goal is kept and callers retry
    /// set_goal next tick (see is_moving()).
    enum class Status : u8 { Idle, Moving, WaitingForPath };

    /// Set goal with A* pathfinding (preferred). With Moho pathing, `square` is the goal itself,
    /// the cells the move ends on (an attack task's SetWeaponGoal), and `pos` stands in for it
    /// elsewhere. `anew`: a task's CAiNavigatorLand::SetGoal, which searches again for the goal
    /// it has while it steers; otherwise an order asking again for its goal, which is kept.
    void set_goal(const Vector3& pos, const map::Pathfinder* pathfinder, const Vector3& current_pos,
                  const std::string& layer, f32 draft = 0, bool amphibious = false,
                  const OccupancyRect* square = nullptr, bool anew = false);

    /// Set goal with straight-line movement (legacy/fallback).
    void set_goal(const Vector3& pos);
    /// Where an aircraft flies for the goal it was just given, not a unit it follows
    /// (CAiNavigatorAir::SetGoal's mGoalPos and mCurrentTargetPos).
    void set_air_target(const Vector3& at);

    /// `keep_spline`: a spline it is on stays, for its steering to brake along
    /// (steer_no_waypoints).
    void abort_move(bool keep_spline = false);

    const Vector3& goal() const { return goal_; }
    /// CAiNavigatorLand::GetGoalPos, its x and z: the centre of the goal cell its move took
    /// for `unit`'s footprint, or where `unit` is while it has no move. An aircraft's
    /// (CAiNavigatorAir's) is the last set_air_target, height and all.
    Vector3 goal_pos(const Unit& unit) const;
    /// The goal's cells when set_goal was given them (with Moho pathing), else null.
    const OccupancyRect* square() const { return moho_square_set_ ? &moho_square_ : nullptr; }
    /// The waypoint it drives at now, while it has one.
    const Vector3* waypoint() const {
        return waypoint_index_ < waypoints_.size() ? &waypoints_[waypoint_index_] : nullptr;
    }
    const std::vector<Vector3>& waypoints() const { return waypoints_; }
    size_t waypoint_index() const { return waypoint_index_; }
    /// Commit waypoint progression computed by W9-P5 parallel air flight prepass.
    void apply_air_prepass(const Vector3& wp, bool arrived_final, bool clear_wps, bool inc_wp) {
        air_hold_ = wp;
        air_hold_set_ = true;
        if (arrived_final) {
            set_status(Status::Idle);
            if (clear_wps) {
                waypoints_.clear();
                waypoint_index_ = 0;
            }
        } else if (inc_wp) {
            ++waypoint_index_;
        }
    }
    Status status() const { return status_; }
    /// True only while following a path. False while waiting for one, so the
    /// usual `if (!is_moving() || goal changed) set_goal(...)` retries it.
    bool is_moving() const { return status_ == Status::Moving; }
    /// True while a move is in progress or pending a path -- i.e. the goal
    /// has not been reached. Use this, not is_moving(), to detect arrival.
    bool busy() const { return status_ != Status::Idle; }
    /// A move it follows, or with Moho pathing one that waits for its path: CAiNavigatorLand's
    /// status other than Idle.
    bool under_way() const { return is_moving() || moho_active(); }
    /// The move ended, there or given up (Moho's AINAVEVENT_Succeeded or Failed): in its unit's
    /// last motion step, or with Moho pathing in this tick's army phase.
    bool ended() const { return ended_; }
    void set_ended(bool e) { ended_ = e; }

    /// Moho pathing's CAiNavigatorLand::Execute, run in its army's phase.
    /// When `cache` is provided, prepare_move shares results across units through it
    /// instead of allocating a per-unit PrepareMoveMemo.
    void navigate(Unit& unit, PrepareMoveCache* cache = nullptr);

    /// Internal helpers for `navigate_units_parallel()` (strictly single-unit state).
    bool moho_pending() const { return moho_pending_; }
    /// CAiNavigatorLand's AINAVSTATUS_Thinking, with Moho pathing: from a new goal to its first
    /// waypoint, not while it searches again on the way.
    bool moho_thinking() const { return moho_pending_ || (moho_active_ && !moho_steering_); }
    /// Whether `pos` differs from where the unit was at its last navigate (NavUnit::moved).
    bool moved_since_navigate(const Vector3& pos) const {
        return pos.x != last_pos_.x || pos.y != last_pos_.y || pos.z != last_pos_.z;
    }
    struct ParallelNavResult {
        bool need_queue = false;
        bool has_path = false;
        bool new_status = false; ///< commit_moho_status() would change it
    };
    /// What navigate() has to do for it: nothing, or something others may see or that wants the
    /// sim to itself (in turn), or its path navigator's step alone (navigate_moho_deferred()).
    enum class NavTurn : u8 { None, InTurn, Apart };
    /// Changes nothing; several threads may ask at once, of `cache` too.
    NavTurn nav_turn(const Unit& unit, const PathTables& tables, const map::Terrain& map,
                     PrepareMoveCache& cache) const;
    ParallelNavResult navigate_moho_deferred(Unit& unit, ArmyBrain& army, const PathTables& tables,
                                             const map::Terrain& map);
    void commit_moho_status(bool has_path) {
        set_status(has_path ? Status::Moving : Status::WaitingForPath);
    }

    /// Move the unit toward its goal at up to `max_speed`. Returns true until
    /// the goal is reached (including while waiting for a throttled path,
    /// without moving). If terrain is provided, sets its Y to the surface.
    /// A surface unit drives (see drive()); an aircraft here goes straight.
    bool update(Unit& unit, f32 max_speed, f64 dt, const map::Terrain* terrain = nullptr);

    /// Air-specific movement: heading-based steering, acceleration, altitude management.
    /// Reads/writes air state on the Unit. Returns true if still moving.
    bool update_air(Unit& unit, f64 dt,
                    const map::Terrain* terrain = nullptr);

    /// Moho's CUnitMotion target once a move is done; none after an abort.
    const Vector3* air_hold() const { return air_hold_set_ ? &air_hold_ : nullptr; }
    void set_air_hold(const Vector3& at) {
        air_hold_ = at;
        air_hold_set_ = true;
    }

    bool speed_through_goal() const { return speed_through_goal_; }
    /// Moho's CAiSteeringImpl::CalcAtTopSpeed1: a target in the goal takes it at once.
    void set_speed_through_goal(bool b);

    /// `owner`: the unit it moves, whose starts and stops the sim hears of.
    void set_sim_state(SimState* sim, Entity* owner = nullptr) {
        sim_ = sim;
        owner_ = owner;
        moho_.set_owner(this);
    }
    bool takes_moho_goals() const;
    SimState* sim_state() const { return sim_; }

    /// Following, or about to follow, a path as Moho's units do (roadmap
    /// item 4c-2c; SimState::moho_pathing).
    bool moho_active() const { return moho_active_ || moho_pending_; }
    bool drove_moho() const { return drove_moho_; }
    const path::PathNavigator& moho_path() const { return moho_; }
    path::PathNavigator& moho_path() { return moho_; }
    /// Its Moho pathing state (whether it is following, its waypoint and
    /// its path navigator's), for the sync checksum.
    void fingerprint_moho(Fnv& f) const;
    /// Its spline gear (backing up), for the sync checksum.
    void fingerprint_gear(Fnv& f) const;

    // Steering (M203c; Moho's CAiSteeringImpl, see steering.hpp).
    /// A meeting the unit expects on the path ahead (Moho's
    /// COLLISIONTYPE_1): the unit it would meet, the tick and the spot.
    /// With Moho pathing, also what its steering does about it (Moho's
    /// ECollisionType): 2 step aside, 4 brake, 5 brake for the other.
    struct Collision {
        EntityId other{};
        i32 tick = 0;
        Vector3 at{};
        u8 type = 0;
    };
    const Collision& collision() const { return collision_; }
    bool has_collision() const { return static_cast<bool>(collision_.other); }
    void set_collision(const Collision& c) {
        collision_ = c;
        steer_epoch_ += 2;
    }
    void clear_collision() {
        collision_ = {};
        steer_epoch_ += 2;
    }
    u32 steer_epoch() const { return steer_epoch_; }
    u32 spline_epoch() const { return spline_epoch_; }
    /// The tick its next check is due (0: now). A new path is checked at
    /// once, then again as the path ahead runs out.
    i32 next_check() const { return next_check_; }
    void set_next_check(i32 tick) { next_check_ = tick; }
    /// Where it expects to be each of the next `nodes` ticks: its waypoints
    /// sampled from `from` at its speed, rising toward `top_speed` at
    /// `accel` a second (Moho's spline nodes, without their turns). Empty
    /// when it has no path.
    void path_ahead(const Vector3& from, f32 speed, f32 top_speed, f32 accel, int nodes,
                    std::vector<Vector3>& out) const;
    // Moho's steering on its spline (CAiSteeringImpl), with Moho pathing: the
    // steering pass (steering.cpp) drives it, the motion step stands the unit on
    // the node it hands over.
    /// The navigator set a new waypoint (SetWaypoints' mNeedsWaypointRefresh), taken once.
    bool waypoint_refresh() const { return waypoint_refresh_; }
    bool take_waypoint_refresh() { return std::exchange(waypoint_refresh_, false); }
    /// mDestination: the waypoint it steers for, set as it takes a new one.
    const Vector3* steer_destination() const { return steer_dest_set_ ? &steer_dest_ : nullptr; }
    void set_steer_destination(const Vector3& to) {
        steer_dest_ = to;
        steer_dest_set_ = true;
    }
    /// The target outside the goal is driven through (IAiSteering::GetVal's PT_1).
    bool through_target() const { return through_target_; }
    /// UpdatePath: a new spline toward `to`; `carry_on` from the last one's continuation.
    void spline_generate(const Unit& unit, const Vector3& to, path::PathType type, bool carry_on);
    /// Thread-safe read-only spline generation into a caller-owned `path::Spline`
    /// (for parallel steering pre-pass; does not mutate `this` or `unit`).
    path::Spline compute_spline_readonly(const Unit& unit, const Vector3& to, path::PathType type,
                                         bool carry_on) const;
    /// Adopt a spline built by `compute_spline_readonly` with the exact same inputs.
    void adopt_spline(path::Spline&& s);
    /// UpdatePath(4) / Update(3): brake to a stop where it goes.
    void spline_brake(const Unit& unit, int mode);
    /// Stop: no spline, and no node to stand on.
    void spline_stop();
    bool has_spline() const { return has_spline_; }
    const path::Spline& spline() const { return spline_; }
    /// The motion holds a node to stand on (CUnitMotion::IsMoving on the ground).
    bool has_motion_node() const { return motion_node_set_; }
    const path::Node& motion_node() const { return motion_node_; }
    /// W9-P6: Read-only parallel prepass for Navigator::drive_spline().
    void compute_drive_spline_prepass(const Unit& unit, f64 dt, const map::Terrain* terrain,
                                      UnitStepPrepass& out) const;
    /// The node it holds brakes it to a stop (ProcessCommonMotionState's PPS_1 waypoint).
    bool motion_node_stops() const { return motion_node_set_ && motion_node_stops_; }
    /// UpdateMotionPathPointers: hand the motion the spline's next node, and move on.
    void advance_motion_node();
    /// Stopped while immobile or stunned (mPausedForStateTransition); it sets off afresh after.
    bool steer_paused() const { return steer_paused_; }
    void set_steer_paused(bool p) { steer_paused_ = p; }
    /// Moho's point to step aside to (mCollisionAvoidTarget).
    const Vector3& avoid_target() const { return avoid_target_; }
    void set_avoid_target(const Vector3& p) { avoid_target_ = p; }
    /// Unit::IsAtPosition: its footprint's cell is `p`'s.
    static bool unit_at(const Unit& unit, const Vector3& p);

    /// Step aside to overtake: drive to `point` first, then on (Moho's PT_2
    /// path).
    void sidestep(const Vector3& point);
    bool sidestepping() const {
        return (sidestep_ && waypoint_index_ <= sidestep_index_) ||
               (has_spline_ && spline_.type() == path::PathType::Sidestep);
    }
    /// Stop for unit `for_id` crossing or coming head-on (Moho's mode 4
    /// path): brake at twice its brake, then wait `ticks` once still.
    void hold(int ticks, EntityId for_id);
    bool holding() const {
        return hold_ticks_ > 0 || (has_spline_ && spline_.type() == path::PathType::Brake);
    }
    /// The unit it is stopped for (while holding).
    EntityId held_for() const { return holding() ? held_for_ : EntityId(); }
    void set_held_for(EntityId id) { held_for_ = id; }

    /// After a path request fails outright (nothing reachable is closer to
    /// the goal), identical requests -- same goal, unit still where it was --
    /// return without searching, except every Nth call, since a blocking
    /// structure may have died meanwhile. Chase-style command handlers
    /// re-request every tick while not moving; without this a unit parked at
    /// the closest point to an unreachable target ran a full A* each tick and
    /// could starve the shared per-tick path budget.
    static constexpr int FAILED_PATH_RETRY_CALLS = 50;

    /// A goal behind it this far off its heading is backed up to, if near.
    static constexpr f32 REVERSE_ANGLE = 1.5707964f; // 90 degrees
    /// Jostled this many ticks near its goal without getting nearer, a unit
    /// in a crowd counts itself there (others hold the spot).
    static constexpr int CROWD_TICKS = 5;

private:
    /// A surface unit's drive: turn toward the next waypoint at its
    /// TurnRate (faster at speed where TurnRadius allows), and drive along
    /// its heading, accelerating at MaxAcceleration, slowing to turn,
    /// pivoting if it can, and braking at MaxBrake to stop on its goal. A
    /// goal just behind it within BackUpDistance it backs up to.
    bool drive(Unit& unit, f32 max_speed, f64 dt, const map::Terrain* terrain);
    /// Straight at the waypoint at full speed: aircraft on orders that don't
    /// fly them (the flight model is update_air).
    bool slide(Entity& entity, f32 max_speed, f64 dt, const map::Terrain* terrain);
    /// Reached the goal: no path left.
    void arrive();
    /// No meeting expected, nothing under way: a new path's steering.
    void reset_steering();
    /// Moho pathing's motion step: the drive at its waypoint, if it has one.
    bool drive_moho(Unit& unit, f32 max_speed, f64 dt, const map::Terrain* terrain);
    /// Moho's spline drive: generate toward its waypoint as its steering does,
    /// and stand the unit on the spline's next node (CUnitMotion::CalcMoveCommon).
    void drive_spline(Unit& unit, f32 max_speed, f64 dt, const map::Terrain* terrain);
    /// Drop the Moho path, if any.
    void reset_moho(bool keep_spline = false);
    void on_path_reset() override;
    void on_path_request(path::PathNavigator& nav) override;
    /// The goal by the grid pathfinder (set_goal's own way, and Moho
    /// pathing's for a unit with no footprint class).
    void set_goal_grid(const Vector3& pos, const map::Pathfinder* pathfinder,
                       const Vector3& current_pos, const std::string& layer, f32 draft,
                       bool amphibious);

    /// Every change of status_: a unit that sets off or stops is another obstacle to the paths
    /// looked up ahead (CrossArmyPathSpeculator).
    void set_status(Status s) {
        if ((s == Status::Idle) != (status_ == Status::Idle)) note_busy_changed();
        status_ = s;
    }
    void note_busy_changed() const;

    /// Moho's spline states (faf-re CAiPathSpline::Generate's PPS_7, PPS_4, PPS_5,
    /// PPS_6 and PPS_3): backing up, for a unit that doesn't rotate on the spot,
    /// and braking to stop on its goal.
    enum class Gear : u8 { Forward, BrakeForward, Reverse, BrakeReverse, Stop };
    /// A sidestep point is reached, not passed near.
    static constexpr f32 SIDESTEP_TOLERANCE = 0.25f;
    static constexpr f32 ARRIVAL_TOLERANCE = 0.5f;
    static constexpr f32 WAYPOINT_TOLERANCE = 1.5f;

    // What every unit's navigator is asked each tick, in one cache line, then what a drive reads.
    SimState* sim_ = nullptr;
    Entity* owner_ = nullptr;
    Vector3 goal_;
    Vector3 last_pos_{};       ///< where it was last update (Moho's last transform)
    u32 steer_epoch_ = 0; ///< transient mutation epoch (spline + collision) for parallel check_moho
    u32 spline_epoch_ = 0; ///< transient mutation epoch (spline only) for parallel check_moho
    Status status_ = Status::Idle;
    bool moho_pending_ = false;     ///< a goal set, taken up by the next navigate()
    bool moho_active_ = false;      ///< following moho_
    bool moho_steering_ = false;    ///< mStatus Steering, else Thinking
    bool moho_regoal_ = false;      ///< a task's SetGoal heard while it steers
    bool has_spline_ = false;       ///< Moho's mPath
    bool waypoint_refresh_ = false; ///< mNeedsWaypointRefresh
    bool steer_dest_set_ = false;
    bool motion_node_set_ = false;
    bool motion_node_stops_ = false;
    bool drove_moho_ = false;
    bool steer_paused_ = false;   ///< mPausedForStateTransition
    bool through_target_ = false; ///< Moho's IAiSteering::UseTopSpeed
    bool force_top_speed_ = false; ///< mForceTopSpeed: the last waypoint was in the goal
    bool top_speed_calc2_ = false; ///< mTopSpeedFromCalc2
    bool moho_amphibious_ = false;
    bool moho_square_set_ = false;
    bool speed_through_goal_ = false;
    bool air_hold_set_ = false;
    bool sidestep_ = false;         ///< a sidestep point is on the path
    bool backup_ = false;           ///< reversing tail first to a goal close behind (doBackup)
    bool ended_ = false;
    Gear gear_ = Gear::Forward;
    bool gear_fresh_ = true; ///< waypoint its gear was chosen for
    bool has_failed_request_ = false;
    std::vector<Vector3> waypoints_;
    Collision collision_;
    EntityId held_for_{};      ///< the unit it stops for
    Vector3 steer_dest_{};     ///< mDestination
    path::Node motion_node_{}; ///< CUnitMotion's mNextWaypoint
    OccupancyRect moho_square_{};
    path::Cell moho_waypoint_cell_{-32768, -32768};
    path::PathNavigator moho_;
    path::Spline spline_;
    std::string moho_layer_;
    std::unique_ptr<PrepareMoveMemo> prepare_memo_;
    size_t waypoint_index_ = 0;
    size_t sidestep_index_ = 0; ///< its index; passed, the sidestep is done

    Vector3 air_hold_{};
    Vector3 air_goal_{}; ///< CAiNavigatorAir's mGoalPos
    Vector3 gear_target_{};
    Vector3 avoid_target_{}; ///< mCollisionAvoidTarget
    Vector3 failed_goal_;
    Vector3 failed_from_;
    f32 best_dist_ = 1e30f;
    f32 moho_draft_ = 0;
    int stalled_ = 0;
    i32 next_check_ = 0;
    int hold_ticks_ = 0; ///< stopping, then this many ticks still
    int suppressed_requests_ = 0;
};

/// Moho's IAiNavigator::CanPathTo for `unit`; false and where it stands for a unit Moho makes
/// no navigator.
struct PathAnswer {
    bool reached = false;
    Vector3 at{};
};
PathAnswer can_path_to(SimState& sim, const Unit& unit, const path::NavGoal& goal);

/// 3-phase parallel `SimState::navigate_units()` helper (bit-exact to serial `Navigator::navigate`
/// in canonical `ids` order; `pool == nullptr` forces strictly serial execution).
void navigate_units_parallel(SimState& sim, const std::vector<EntityId>& ids,
                             PrepareMoveCache& cache, WorkerPool* pool);
/// The same over units already resolved (in canonical order; null or destroyed ones skipped),
/// sparing a registry lookup per unit.
void navigate_units_parallel(SimState& sim, std::span<Unit* const> units, PrepareMoveCache& cache,
                             WorkerPool* pool);

} // namespace osc::sim
