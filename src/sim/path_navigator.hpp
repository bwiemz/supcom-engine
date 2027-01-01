#pragma once

// Moho's CAiPathNavigator (roadmap item 4c-2b, faf-re CAiPathNavigator.cpp):
// a ground unit's path, asked of its army's path queue and followed cell by
// cell. Each tick it notes the unit's cell and drops the cells behind it.
// Halfway to its target cell it picks the farthest cell ahead its footprint
// can slide straight to (Moho's string-pulling: the path itself is never
// smoothed). It asks again for the way to its next cell when none can be
// reached straight, when the way ahead looks blocked, when it stalls, or (a
// submarine) when it changes layer; it merges the answer into what is left,
// and gives up after enough failures. Where faf-re's text and the shipped
// binary differ, it follows the binary (FA's SupremeCommander.exe,
// UpdateCurrentPosition at 0x005B4DA0).

#include "blueprints/footprint.hpp"
#include "core/types.hpp"
#include "sim/path_finder.hpp"
#include "sim/path_search.hpp"

#include <limits>
#include <span>
#include <vector>

namespace osc::sim::path {

/// What the navigator reads of its unit each tick.
struct NavUnit {
    f32 x = 0;
    f32 y = 0;
    f32 z = 0;
    bool moved = false;                 ///< its position changed since the last tick
    bool immobile = false;              ///< UNITSTATE_Immobile
    bool attacking = false;             ///< UNITSTATE_Attacking
    u32 layer = 0;                      ///< its layer, as a token
    bool waiting_for_transport = false; ///< UNITSTATE_WaitingForTransport
    u32 tick = 0;                       ///< the sim's tick
    /// Its entity id mod 7 (Moho's mTickBucket7): it looks down the way to
    /// its target on the ticks whose number mod 7 is this.
    u32 probe_bucket = 0;
    f32 max_speed = 0;          ///< its blueprint's Physics.MaxSpeed
    bool turns_wide = false;    ///< Physics.TurnRadius > Physics.TurnRate
    bool surfacing_sub = false; ///< MotionType RULEUMT_SurfacingSub
};

class PathNavigator final : public PathListener {
    friend struct osc::sim::StateIO; // snapshots (state_io.hpp)
public:
    /// Moho's EAiPathNavigatorState, in its order (Execute compares it).
    enum class State : u8 {
        Idle,           ///< arrived, or never sent
        Failed,         ///< gave up
        Thinking,       ///< a goal, its search asked next tick
        Searching,      ///< PathEvent3: waiting for the first answer
        Continuing,     ///< PathEvent4: waiting for the way to its next cell
        HasPath,        ///< following its path
        FollowingLeader ///< (formations: not yet)
    };

    /// Its unit, whose alt footprint Moho's ResetPathState clears and RequestPath chooses.
    class Owner {
    public:
        virtual void on_path_reset() = 0;
        virtual void on_path_request(PathNavigator& nav) = 0;

    protected:
        ~Owner() = default;
    };

    PathNavigator() = default;
    PathNavigator(const PathNavigator&) = delete;
    PathNavigator& operator=(const PathNavigator&) = delete;

    void set_owner(Owner* owner) { owner_ = owner; }
    void set_unit(const blueprints::Footprint& fp, i32 footprint_class, bool on_water);
    /// CAiNavigatorLand::ApplyGoalAndStartPathing: drop the old goal, take
    /// `goal`, note the unit's cell at (x, z), and ask on the `delay`th update
    /// (BeginThinking).
    void set_goal(const NavGoal& goal, f32 x, f32 z, i32 delay = 1);
    /// Moho's UpdateCurrentPosition, once a tick: `world` and `queue` are
    /// also where any search it asks for goes.
    void update(const NavUnit& unit, const PathWorld& world, PathQueue& queue);
    /// Same as `update()`, but defers `queue.queue(finder())` to the caller (returns true iff a
    /// search must be queued serially post-barrier). Safe for parallel execution across units
    /// whose `may_stop(x, z)` is false.
    bool update_deferred(const NavUnit& unit, const PathWorld& world, PathQueue& queue);
    /// Conservative O(1) pre-check: true if `update()` for this unit at `(x, z)` could end in
    /// `State::Idle` or `State::Failed` (causing `Navigator::busy()` to flip or `steer_stop()`).
    /// `moved` and `immobile` are the NavUnit's: a unit that moved (or may not) restarts its
    /// no-progress count, so that count alone can't stop it this tick.
    bool may_stop(f32 x, f32 z, bool moved, bool immobile) const;
    /// The same not knowing whether it moved.
    bool may_stop(f32 x, f32 z) const { return may_stop(x, z, false, false); }
    /// Steering found the way blocked (Moho's CAiNavigatorLand::Func1, which
    /// CAiSteeringImpl calls once a unit pushed back off a cell it won't fit
    /// settles): the next update asks the way to its next cell afresh.
    void request_repath() { repath_requested_ = true; }
    /// Moho's ResetPathState.
    void reset();

    State state() const { return state_; }
    /// UNITSTATE_PathFinding: its search asked and not yet answered.
    bool pathfinding() const { return pathfinding_; }
    /// UNITSTATE_ProblemGettingToGoal: the path it was given stops short of
    /// its goal, or there is none.
    bool goal_problem() const { return goal_problem_; }
    /// mLastPathNodeIndex: the last node of its path still ahead, -1 past them all.
    i32 last_node_index() const { return last_node_index_; }
    /// Everything that decides its next step (its path, cells, clocks,
    /// counts and its finder's), for the sync checksum.
    void fingerprint(Fnv& f) const;
    const NavGoal& goal() const { return goal_; }
    Cell current() const { return current_; }
    /// The cell it heads for now.
    Cell target() const { return target_; }
    /// GetTargetPos: the target cell's centre for its footprint, on the ground there.
    f32 target_x() const;
    f32 target_y() const;
    f32 target_z() const;
    /// The path ahead, the target first once it has one.
    std::span<const Cell> path() const { return std::span<const Cell>(path_).subspan(path_head_); }
    bool cell_in_goal(Cell c) const;
    PathFinder& finder() { return finder_; }
    const PathFinder& finder() const { return finder_; }

    struct Probe {
        bool reached = false;
        Cell cell; ///< where its way ends: in the goal, or the nearest it got
    };
    /// Moho's CAiPathNavigator::CanPathTo, on a navigator made for the question.
    static Probe can_path_to(const blueprints::Footprint& fp, i32 footprint_class, bool on_water,
                             const PathWorld& world, PathTables& tables, const NavGoal& goal, f32 x,
                             f32 z);

    // PathListener: Moho's OnEvent.
    void on_path_event(bool reached, const std::vector<Cell>& cells) override;

private:
    /// Stack-local per-update hoisted blocker owner and TerrainCapsCache entry (0 bytes on
    /// PathNavigator, never persists across ticks).
    struct NavQueryCtx {
        BlockerOwner blocker_owner{};
        const void* caps_entry = nullptr;
        bool has_blocker_owner = false;
        bool blocker_tried = false;
    };

    NavQueryCtx query_ctx() const;
    const BlockerOwner* resolve_blocker_owner(NavQueryCtx* ctx) const;

    // Moho's helpers (CAiPathNavigator.cpp's file-local functions).
    bool can_occupy(Cell from, Cell to, const NavQueryCtx* ctx = nullptr) const;
    bool can_transition(Cell from, Cell to, NavQueryCtx* ctx = nullptr) const;
    bool can_reach_from_current(Cell to, NavQueryCtx* ctx = nullptr) const;
    /// COORDS_ToWorldPos's height for its footprint: the seabed for one that takes it or on a
    /// dry map, else the higher of the ground and the water's surface.
    f32 ground_at(f32 x, f32 z) const;
    bool update_forward_probe(NavQueryCtx* ctx = nullptr);
    i32 direct_prefix_span(NavQueryCtx* ctx = nullptr);
    i32 consume_prefix(i32 count);
    void set_current(f32 x, f32 z);
    void set_target_point(i32 index);
    bool try_advance_target_point(NavQueryCtx* ctx = nullptr);
    /// The look down the way to its target, `dist` cells off, it takes once
    /// every 7 ticks: whether it should ask for the way again.
    bool way_ahead_blocked(f32 dist, NavQueryCtx* ctx = nullptr) const;
    void request_path(i32 mode, bool* deferred_queue = nullptr, NavQueryCtx* ctx = nullptr);
    void request_continuation(i32 mode, bool* deferred_queue = nullptr, NavQueryCtx* ctx = nullptr);
    void queue_search(SearchType type, const NavGoal& goal, bool* deferred_queue = nullptr);
    void update_impl(const NavUnit& unit, const PathWorld& world, PathQueue& queue,
                     bool* deferred_queue);

    bool path_empty() const { return path_head_ >= path_.size(); }
    size_t path_size() const { return path_.size() - path_head_; }
    Cell path_at(size_t i) const { return path_[path_head_ + i]; }
    Cell path_back() const { return path_.back(); }
    void clear_path() {
        path_.clear();
        path_head_ = 0;
    }
    void prepend_cells(const Cell* data, size_t count);

    PathFinder finder_;
    PathWorld world_;
    Owner* owner_ = nullptr;
    // What every tick's update reads, together.
    PathQueue* queue_ = nullptr;
    std::vector<Cell> path_;
    size_t path_head_ = 0;
    Cell current_;
    Cell target_;
    State state_ = State::Idle;
    bool on_water_ = false;
    bool forward_probe_ = false;
    bool repath_requested_ = false;
    bool extended_probe_ = false;
    bool target_within_one_cell_ = false;
    bool pathfinding_ = false;
    bool goal_problem_ = false;
    i32 last_node_index_ = -1;
    i32 search_fail_count_ = 0;
    i32 retry_delay_ = 0;
    i32 no_forward_fail_count_ = 0;
    f32 repath_threshold_ = std::numeric_limits<f32>::infinity();
    u32 last_repath_tick_ = 0; ///< Moho's mLastRepathTick
    i32 no_progress_ticks_ = 0;
    i32 request_mode_ = 0;
    i32 request_countdown_ = 0;
    u32 last_blocked_cell_ = 0; ///< packed; 0 none
    u32 last_layer_ = 0;
    NavUnit unit_;
    NavGoal goal_;
    blueprints::Footprint footprint_;
};

} // namespace osc::sim::path
