#pragma once

// Moho's CAiPathFinder (roadmap item 4c-2, faf-re CAiPathFinder.cpp): one
// unit's searches, as the path queue asks them. It decides where a search
// may look cell by cell (near its start and its goal, or round the unit when
// it repaths), which cells its footprint may stand on, which edges leave the
// playable area, and what counts as the goal.

#include "blueprints/footprint.hpp"
#include "core/types.hpp"
#include "sim/occupancy.hpp"
#include "sim/path_search.hpp"

#include <algorithm>
#include <array>
#include <vector>

namespace osc::map {
class Terrain;
}

namespace osc::sim {
class TerrainCapsCache;
}

namespace osc::sim::path {

/// Moho's EAiPathSearchType.
enum class SearchType : u8 { None = 0, Initial = 1, Repath = 2, Leader = 3 };

/// Moho's SNavGoal: a cell of `outer` that is not in `inner` (an empty
/// inner rect: any cell of `outer`).
struct NavGoal {
    OccupancyRect outer;
    OccupancyRect inner;
};

/// What a search sees of the world.
/// A point in the world (x, height, z).
struct WorldPoint {
    f32 x = 0;
    f32 y = 0;
    f32 z = 0;
};

/// Mobile units in a unit's way (4c-3), answered by the sim: Moho's
/// COGrid::UnitIsBlocked and SweptPathBlockedByUnit. `mode` 1 plans (units
/// that moved last tick don't count, and of the rest only those that
/// outrank the unit); 2 is a leader's search or the extended probe's
/// (every unit the unit doesn't ignore).
class MobileBlockers {
public:
    virtual ~MobileBlockers() = default;
    /// One stands where `unit`'s footprint would at `cell` (its corner).
    virtual bool unit_blocked(EntityId unit, Cell cell, i32 mode) const = 0;
    /// The same at the cell a footprint centred at (x, z) takes (Moho's
    /// UnitIsBlockedAt).
    virtual bool unit_blocked_at(EntityId unit, f32 x, f32 z, i32 mode) const = 0;
    /// One stands across the straight way from `from` to `to`.
    virtual bool swept_blocked(EntityId unit, const WorldPoint& from, const WorldPoint& to,
                               i32 mode) const = 0;
    /// Optional hoisted owner context for repeated unit_blocked() / swept_blocked() calls during
    /// one A* search or PathNavigator::update() (returns false for test mocks, falling back).
    virtual bool prepare_owner(EntityId /*unit*/, BlockerOwner& /*out*/) const { return false; }
    virtual bool unit_blocked_prepared(const BlockerOwner& /*owner*/, Cell /*cell*/,
                                       i32 /*mode*/) const {
        return false;
    }
    virtual bool unit_blocked_at_prepared(const BlockerOwner& owner, f32 x, f32 z, i32 mode) const {
        return unit_blocked_at(owner.owner_id, x, z, mode);
    }
    virtual bool swept_blocked_prepared(const BlockerOwner& owner, const WorldPoint& from,
                                        const WorldPoint& to, i32 mode) const {
        return swept_blocked(owner.owner_id, from, to, mode);
    }
    /// Fingerprint of all owner-unit state read by MobileBlockers/outranks for blocker-aware
    /// CrossArmyPathSpeculator validation (0 if unsupported).
    virtual u64 owner_fingerprint(EntityId /*unit*/) const { return 0; }
    /// True if concurrent read-only queries from WorkerPool threads are safe.
    virtual bool thread_safe() const { return false; }
};

struct PathWorld {
    const map::Terrain* terrain = nullptr;
    const OccupancyGrid* grid = nullptr;
    OccupancyRect playable; ///< Moho's mPlayableRect
    bool use_whole_map = false;
    i32 pathcap = 0;
    /// The mobile units in the way, and the unit whose way it is (its id).
    const MobileBlockers* blockers = nullptr;
    EntityId owner{};
    /// How far along its path a navigator may pick a target, in cells
    /// (SimState::navigator_personal_pos_max_distance).
    f32 personal_pos_max_distance = 50.0f;
    /// Optional strictly read-only multi-cell terrain caps cache (owned by PathTables).
    const TerrainCapsCache* caps_cache = nullptr;
};

/// Who hears a finder's answer (Moho's Listener<const SNavPath&>).
class PathListener {
public:
    virtual ~PathListener() = default;
    virtual void on_path_event(bool reached, const std::vector<Cell>& cells) = 0;
};

/// Footprint `fp` into a sync checksum fingerprint.
void mix_footprint(Fnv& f, const blueprints::Footprint& fp);

class PathFinder final : public Traveler {
    friend struct osc::sim::StateIO; // snapshots (state_io.hpp)
public:
    /// Hear the next answer, once (Moho's AddListener; the listener
    /// unlinks as it hears).
    void listen(PathListener* l) { listener_ = l; }
    PathListener* listener() const { return listener_; }
    /// The search type for the next prepare (the navigator sets it back to
    /// None as an answer comes, as Moho's does).
    void set_type(SearchType type) { type_ = type; }
    SearchType type() const { return type_; }
    const NavGoal& goal() const { return goal_; }
    /// The unit it searches for: its footprint (resolved to its class, or
    /// its alt one), and whether it is on the Water layer (where SUB
    /// doesn't count).
    void set_unit(const blueprints::Footprint& fp, i32 footprint_class, bool on_water);
    /// Moho's SetGoal: also whether its footprint fits on any cell of the
    /// goal's edge, in the world as last prepared.
    void set_goal(const NavGoal& goal);
    /// Moho's QueueSearch, less the queueing: a search of `type` from
    /// `anchor` for the unit standing at (x, z). Its footprint test runs only
    /// if the unit fits where it stands (so one inside an obstacle can walk
    /// out); a repath remembers the 16 x 16 round the unit, searched cell by
    /// cell.
    void prepare(const PathWorld& world, SearchType type, Cell anchor, f32 x, f32 z);
    /// Moho's mUseGoalBoundaryProbe: the footprint tested on every cell, structures ignored.
    /// Before set_goal.
    void prepare_probe(const PathWorld& world, Cell anchor, f32 x, f32 z);

    // Traveler
    i32 footprint_class() const override { return class_; }
    Cell anchor() const override { return anchor_; }
    i32 pathcap() const override;
    f32 heuristic(Cell c) const override;
    bool is_goal(Cell c) const override;
    bool should_search_rect(const OccupancyRect& r) const override;
    bool can_traverse(Cell c) const override;
    void prepare_traverse_cache(const PathTables& tables, TraverseCache& out) const override;
    bool can_traverse_fast(Cell c, const TraverseCache& cache) const override;
    const blueprints::Footprint* prewarm_footprint() const override { return &footprint_; }
    bool uses_blockers() const override {
        return type_ != SearchType::None && world_.blockers != nullptr;
    }
    bool parallel_safe() const override {
        return type_ == SearchType::None || !world_.blockers || world_.blockers->thread_safe();
    }
    u64 spec_fingerprint() const override;
    bool in_bounds(Cell from, Cell to, f32& cost) const override;
    void on_path(bool reached, std::vector<Cell> cells) override;
    EntityId owner() const override { return world_.owner; }
    PathFinder* as_path_finder() override { return this; }
    /// Its search's settings and last answer, for the sync checksum.
    void fingerprint(Fnv& f) const;

    /// Inline 3-slot history ring (replaces std::deque<OccupancyRect>, saving 28 B inline and
    /// ~576 B heap per unit while staying drop-in compatible with StateIO).
    struct FixedHistory {
        static constexpr size_t kCapacity = 3;
        std::array<OccupancyRect, kCapacity> items{};
        u8 count = 0;

        size_t size() const noexcept { return count; }
        bool empty() const noexcept { return count == 0; }
        void clear() noexcept { count = 0; }
        void resize(size_t n) noexcept {
            const u8 clamped = static_cast<u8>(std::min(n, kCapacity));
            for (u8 i = count; i < clamped; ++i) items[i] = OccupancyRect{};
            count = clamped;
        }
        void pop_back() noexcept {
            if (count > 0) --count;
        }
        void push_front(const OccupancyRect& r) noexcept {
            const size_t keep = std::min<size_t>(count, kCapacity - 1);
            for (size_t i = keep; i > 0; --i) items[i] = items[i - 1];
            items[0] = r;
            count = static_cast<u8>(keep + 1);
        }
        OccupancyRect* begin() noexcept { return items.data(); }
        OccupancyRect* end() noexcept { return items.data() + count; }
        const OccupancyRect* begin() const noexcept { return items.data(); }
        const OccupancyRect* end() const noexcept { return items.data() + count; }
    };

    /// The last search's answer, once it has one.
    bool has_result() const { return has_result_; }
    bool reached() const { return reached_; }
    const std::vector<Cell>& path() const { return path_; }
    bool goal_fits() const { return goal_fits_; }
    const FixedHistory& history() const { return history_; }
    void clear_history() { history_.clear(); } ///< Moho's ClearRectHistory

    /// in_bounds() of every cell of `r`, its far sides included, whatever it costs to reach.
    bool all_in_bounds(const OccupancyRect& r) const noexcept {
        if (world_.use_whole_map || !inside_playable_) return true;
        if (r.x0 < 0 || r.z0 < 0 || r.x1 > 65535 || r.z1 > 65535) return false;
        const i64 pad = max_span_;
        const OccupancyRect& p = world_.playable;
        return p.x0 + pad <= r.x0 && r.x1 + pad <= p.x1 && p.z0 + pad <= r.z0 && r.z1 + pad <= p.z1;
    }
    /// Fast interior check: true when all 8 neighbours of `(x, z)` are guaranteed `in_bounds`.
    bool all_adjacent_in_bounds(i32 x, i32 z) const noexcept {
        if (world_.use_whole_map || !inside_playable_) return true;
        if (x < 1 || z < 1 || x >= 65535 || z >= 65535) return false;
        const i64 pad = static_cast<i64>(max_span_) + 1;
        const OccupancyRect& p = world_.playable;
        return static_cast<i64>(p.x0) + pad <= x && x <= static_cast<i64>(p.x1) - pad &&
               static_cast<i64>(p.z0) + pad <= z && z <= static_cast<i64>(p.z1) - pad;
    }

private:
    PathWorld world_;
    std::vector<Cell> path_;
    PathListener* listener_ = nullptr;
    NavGoal goal_;
    FixedHistory history_; ///< newest first, at most 3
    blueprints::Footprint footprint_;
    Cell anchor_;
    i32 class_ = -1;
    i32 max_span_ = 1;
    SearchType type_ = SearchType::None;
    bool on_water_ = false;
    bool goal_fits_ = false;
    bool inside_playable_ = false;
    bool has_occupancy_mask_ = false;
    bool has_result_ = false;
    bool reached_ = false;
};

} // namespace osc::sim::path
