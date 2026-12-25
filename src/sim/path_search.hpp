#pragma once

// Moho's hierarchical path search (roadmap item 4c-2, faf-re PathTables.cpp
// PathQueue, AStarSearch.h): an A* over cells near a path's ends and over
// the cluster maps' portals between them, a little at a time from an army's
// budget, one traveler after another. See
// docs/plans/2026-10-07-per-class-pathing-design.md.

#include "core/types.hpp"
#include "sim/fnv.hpp"
#include "sim/occupancy.hpp" // OccupancyRect

#include <array>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace osc {
class WorkerPool;
}

namespace osc::blueprints {
struct Footprint;
}

namespace osc::sim {
class OccupancyGrid;
class PathTables;
struct StateIO;
} // namespace osc::sim

namespace osc::sim::path {

class ClusterMap;
class PathFinder;
class PathQueue;

/// Hoisted owner invariants for MobileBlockers::unit_blocked_prepared(), kept on the stack
/// for a single PathSearch::run() call (100% thread-safe, zero stale pointers across ticks).
struct BlockerOwner {
    const void* owner = nullptr;
    EntityId owner_id{};
    i32 army = -1;
    u8 layer_enum = 0;
    const std::string* layer = nullptr;
    u8 fp_size_x = 1;
    u8 fp_size_z = 1;
    f32 size_x = 0.0f;
    bool naval = false;
    bool ignores_structures = false;
    bool upgrading = false;
    EntityId awaited{};
    u64 formation = 0;
};

/// Per-run hoisted traversal context (TerrainCapsCache entry + BlockerOwner + optional
/// blocker query bounding box for CrossArmyPathSpeculator validation).
struct TraverseCache {
    const void* caps_entry = nullptr;
    BlockerOwner blocker_owner{};
    bool has_blocker_owner = false;
    bool track_query_bounds = false;
    mutable bool queried_blockers = false;
    mutable i32 q_min_x = 0x7FFFFFFF;
    mutable i32 q_min_z = 0x7FFFFFFF;
    mutable i32 q_max_x = -0x7FFFFFFF;
    mutable i32 q_max_z = -0x7FFFFFFF;

    /// Stack-resident 256-slot direct-mapped memo for PathFinder::can_traverse_fast() within a
    /// single PathSearch::run_impl() call (state: 0 = empty, 1 = blocked, 2 = passable).
    static constexpr u32 kMemoSize = 256;
    static constexpr u32 kMemoMask = kMemoSize - 1;
    struct MemoSlot {
        u32 key = 0;
        u8 state = 0;
    };
    mutable std::array<MemoSlot, kMemoSize> memo{};

    void note_blocker_cell(i32 x, i32 z, i32 span) const noexcept {
        if (!track_query_bounds) return;
        queried_blockers = true;
        if (x < q_min_x) q_min_x = x;
        if (z < q_min_z) q_min_z = z;
        if (x + span > q_max_x) q_max_x = x + span;
        if (z + span > q_max_z) q_max_z = z + span;
    }
};

/// Moho's SOCellPos: a footprint's corner cell.
struct Cell {
    i32 x = 0;
    i32 z = 0;
    bool operator==(const Cell& o) const { return x == o.x && z == o.z; }
    bool operator!=(const Cell& o) const { return !(*this == o); }
};

/// Moho's IPathTraveler: what a search asks of whoever it searches for.
class Traveler {
    friend struct osc::sim::StateIO; // snapshots (state_io.hpp)
public:
    Traveler() = default;
    Traveler(const Traveler&) = delete;
    Traveler& operator=(const Traveler&) = delete;
    Traveler(Traveler&&) = delete;
    Traveler& operator=(Traveler&&) = delete;
    /// Leaves the queue it is on, waiting or in flight (Moho's intrusive
    /// list node unlinks as it goes, a fix faf-re's ~CAiPathFinder notes).
    virtual ~Traveler();
    /// The queue it is on, if any.
    const PathQueue* queue() const { return queue_; }
    void leave_queue();
    /// Its footprint class (which cluster map it searches).
    virtual i32 footprint_class() const = 0;
    /// Where the search starts.
    virtual Cell anchor() const = 0;
    /// The most cells one search may expand (Moho's pathcap).
    virtual i32 pathcap() const = 0;
    virtual f32 heuristic(Cell c) const = 0;
    virtual bool is_goal(Cell c) const = 0;
    /// Whether to search this world rect at full resolution (or, for a
    /// cluster's rect, through its finer portals).
    virtual bool should_search_rect(const OccupancyRect& r) const = 0;
    virtual bool can_traverse(Cell c) const = 0;
    /// Optional per-run hoisted traversal cache (defaults to no-op / `can_traverse(c)`).
    virtual void prepare_traverse_cache(const PathTables& /*tables*/,
                                        TraverseCache& /*out*/) const {}
    virtual bool can_traverse_fast(Cell c, const TraverseCache& /*cache*/) const {
        return can_traverse(c);
    }
    /// Optional footprint for main-thread TerrainCapsCache prewarming before parallel PathQueue.
    virtual const blueprints::Footprint* prewarm_footprint() const { return nullptr; }
    /// Whether `can_traverse()` may query MobileBlockers (false for SearchType::None).
    virtual bool uses_blockers() const { return true; }
    /// True if concurrent read-only search calls on WorkerPool threads are safe.
    virtual bool parallel_safe() const { return false; }
    /// Fingerprint of all inputs affecting a SearchType::None search (for cross-army speculation).
    virtual u64 spec_fingerprint() const { return 0; }
    /// Whether to take the edge to `to`; may change its cost.
    virtual bool in_bounds(Cell from, Cell to, f32& cost) const = 0;
    /// The search ended: the cells from its anchor to the goal (`reached`),
    /// else to the cell it found nearest the goal.
    virtual void on_path(bool reached, std::vector<Cell> cells) = 0;
    /// The unit it searches for, by id (0: none); the sync checksum's.
    virtual EntityId owner() const { return {}; }
    /// This traveler as the (final) PathFinder, or null: lets a search call its tests directly
    /// instead of through the vtable, several times an expansion.
    virtual PathFinder* as_path_finder() { return nullptr; }

private:
    friend class PathQueue;
    friend class CrossArmyPathSpeculator;
    PathQueue* queue_ = nullptr;
    Traveler* prev_ = nullptr;
    Traveler* next_ = nullptr;
    bool in_pending_ = false;
};

/// Moho's AStarOpenHeap: a binary min-heap of handles, ties broken as
/// Moho's are (an equal priority rises past its parent).
class OpenHeap {
    friend struct osc::sim::StateIO; // snapshots (state_io.hpp)
public:
    struct Entry {
        f32 priority = 0;
        u32 node = 0; ///< the search's node index
        i32 handle = 0;
    };

    bool empty() const { return entries_.empty(); }
    u32 top() const { return entries_[0].node; }
    i32 push(f32 priority, u32 node);
    void pop();
    void update(i32 handle, f32 priority);
    void clear();

    const std::vector<Entry>& entries() const { return entries_; }
    const std::vector<i32>& index_by_handle() const { return index_by_handle_; }
    i32 free_handle() const { return free_handle_; }
    /// Restore exactly as saved.
    void restore(std::vector<Entry> entries, std::vector<i32> index_by_handle, i32 free_handle);

private:
    void swap(size_t a, size_t b);
    void sift_up(size_t i);
    void sift_down(size_t i, size_t count);

    std::vector<Entry> entries_;
    std::vector<i32> index_by_handle_;
    i32 free_handle_ = -1;
};

/// A search's packed cell -> node lookup: open addressing over a
/// power-of-two table, emptied by moving to the next generation instead of
/// sweeping it. Only lookups read it (nothing walks it), so how it lays its
/// slots out never reaches the search, the checksum or a snapshot.
class CellIndex {
public:
    /// `key`'s node, or `node` recorded for it if it has none (and true).
    std::pair<u32, bool> try_emplace(u32 key, u32 node);
    /// `key`'s node, recorded (or replaced) as `node`, reached for `best`.
    void set(u32 key, u32 node, f32 best = 0);
    /// `key`'s node, or null.
    const u32* find(u32 key) const;
    void clear();

    /// What a closed node's `best` is: less than anything reaches it for.
    static constexpr f32 kClosed = -1.0f;
    struct Slot {
        u32 key = 0;
        u32 node = 0;
        u32 generation = 0; ///< in use while it is generation_
        /// The least its node was reached for, or kClosed: most edges lead to nodes that are
        /// closed or were reached for less, which this tells without reading the node.
        f32 best = 0;
    };
    /// `key`'s slot, or null; good until something is recorded.
    Slot* peek(u32 key) { return const_cast<Slot*>(std::as_const(*this).peek(key)); }
    const Slot* peek(u32 key) const;

private:
    Slot& slot_of(u32 key, bool& found);
    void grow();

    /// Where `key` starts its probe: Fibonacci hashing's top bits, which
    /// both a packed cell's x (low half) and z (high half) reach. (Only a
    /// grown table is probed, so the shift is at most 22; the mask keeps
    /// the unprobed empty table's 32 from being a shift past the width.)
    u32 home(u32 key) const { return (key * 0x9E3779B1u) >> (shift_ & 31u); }

    std::vector<Slot> slots_;
    u32 shift_ = 32; ///< 32 - log2 of the slots
    u32 generation_ = 1;
    u32 size_ = 0;
};

/// One search, as Moho's PathQueue::ImplBase runs it over AStarSearch.
class PathSearch {
    friend struct osc::sim::StateIO; // snapshots (state_io.hpp)
public:
    /// NeedsCluster: a read-only run reached a cluster still to be built. It stopped before
    /// expanding there, so a run that may build carries on exactly where it left off.
    enum class Step { Continue, GoalReached, BudgetExhausted, PathCapExceeded, NeedsCluster };
    enum class State : u8 { Unvisited, Open, Closed };
    struct Node {
        Cell cell;
        State state = State::Unvisited;
        i32 parent = -1; ///< node index
        f32 cost = 0;
        f32 estimate = 0;
        i32 handle = 0;
    };

    /// Start a search for `t` (Moho's BeginQuery).
    void begin(Traveler& t);
    /// Expand from `budget`, building the clusters it reads from it too,
    /// until it ends or the budget is spent (Moho's WorkOnce).
    Step run(PathTables& tables, i32& budget);
    /// The same search without building a cluster (Step::NeedsCluster), so searches of the same
    /// tables may run at once. Records in `out_blocker_bounds`, if given, the union bounding box
    /// of the cells asked of `MobileBlockers` (x0 >= x1 if none were).
    Step run_read_only(PathTables& tables, i32& budget, OccupancyRect* out_blocker_bounds);
    /// Hand `t` the path to the goal or the nearest cell (FinishQuery).
    void finish(bool reached);

    Traveler* traveler() const { return traveler_; }
    void drop() { traveler_ = nullptr; }
    u32 expansions() const { return static_cast<u32>(expand_count_); }
    const std::vector<Node>& nodes() const { return nodes_; }
    const OpenHeap& open() const { return open_; }
    /// Its progress, for the sync checksum: whose it is, how far it has
    /// got, and the nearest cell it has found.
    void fingerprint(Fnv& f) const;

private:
    struct Neighbour {
        Cell cell;
        f32 cost = 0;
    };

    void note_candidate(Cell c, f32 estimate);
    /// An edge from node `cur` to `to`, reached so for `reached`; `slot` is `to`'s, if it has one.
    template <class T>
    void relax_neighbour(T& t, u32 cur, f32 reached, Cell to, CellIndex::Slot* slot);
    void close(u32 node);
    // The search over a traveler of type T: PathFinder (final, so its tests are direct calls) or
    // any Traveler through the vtable. Defined and instantiated in path_search.cpp only.
    template <class T>
    Step run_impl(T& t, PathTables& tables, i32& budget, OccupancyRect* out_blocker_bounds,
                  bool read_only);
    /// Whether every cluster an expansion of `c` would read is built.
    template <class T> static bool clusters_built(T& t, Cell c, const ClusterMap& map);
    template <class T>
    void expand_adjacent_inline(T& t, u32 cur, f32 cur_cost, Cell c, const ClusterMap& map,
                                const TraverseCache& cache);
    template <class T>
    void expand_cluster_edges_inline(T& t, u32 cur, f32 cur_cost, Cell c, u32 level,
                                     const ClusterMap& map);
    template <class T>
    bool collect_buffered(T& t, Cell c, ClusterMap& map, i32& budget, const TraverseCache& cache,
                          std::vector<Neighbour>& out);
    template <class T>
    bool add_adjacent(T& t, Cell c, const ClusterMap& map, const TraverseCache& cache,
                      std::vector<Neighbour>& out);
    template <class T>
    bool add_cluster_edges(T& t, Cell c, u32 level, ClusterMap& map, i32& budget,
                           std::vector<Neighbour>& out);

    Traveler* traveler_ = nullptr;
    std::vector<Node> nodes_;
    CellIndex index_; ///< packed cell -> node (lookup only)
    OpenHeap open_;
    Cell closest_;
    f32 closest_distance_ = 0;
    i32 expand_count_ = 0;
    i32 pathcap_ = 0;
};

class CrossArmyPathSpeculator;

/// Moho's PathQueue: one army's searches, first come first served, one in
/// flight, from the budget it is given each tick.
class PathQueue {
    friend struct osc::sim::StateIO; // snapshots (state_io.hpp)
    friend class CrossArmyPathSpeculator;

public:
    class PendingView {
    public:
        struct Iterator {
            Traveler* cur = nullptr;
            Traveler* operator*() const { return cur; }
            Iterator& operator++() {
                cur = cur ? cur->next_ : nullptr;
                return *this;
            }
            bool operator==(const Iterator& o) const { return cur == o.cur; }
            bool operator!=(const Iterator& o) const { return cur != o.cur; }
        };

        PendingView(Traveler* head, Traveler* tail, size_t count)
            : head_(head), tail_(tail), count_(count) {}

        bool empty() const { return count_ == 0; }
        size_t size() const { return count_; }
        Traveler* front() const { return head_; }
        Traveler* back() const { return tail_; }
        Iterator begin() const { return {head_}; }
        Iterator end() const { return {nullptr}; }

    private:
        Traveler* head_ = nullptr;
        Traveler* tail_ = nullptr;
        size_t count_ = 0;
    };

    PathQueue() = default;
    PathQueue(const PathQueue&) = delete;
    PathQueue& operator=(const PathQueue&) = delete;
    /// Lets go of its travelers, who no longer point at it.
    ~PathQueue();

    /// To the back of the queue, from wherever it was in it.
    void queue(Traveler& t);
    /// Take `t` off the queue, finished or not (it hears nothing).
    void cancel(Traveler& t);
    bool queued(const Traveler& t) const;
    /// Moho's Work: search until the budget is spent or nobody waits.
    void work(PathTables& tables, i32& budget);
    /// Same, with an explicit WorkerPool* (nullptr forces strictly serial execution).
    void work(PathTables& tables, i32& budget, WorkerPool* pool);

    PendingView pending() const { return {head_, tail_, pending_count_}; }
    const PathSearch& search() const { return search_; }
    /// The searches it has finished and the cells they expanded, since the
    /// game (or its load) began: the bench's measure of search work. Not
    /// game state: never in the checksum or a snapshot.
    u64 searches_done() const { return searches_done_; }
    u64 expansions_done() const { return expansions_done_; }
    /// Its searches, for the sync checksum: whose wait, in order, and
    /// the one in flight.
    void fingerprint(Fnv& f) const;

private:
    void push_back_pending(Traveler& t);
    void unlink_pending(Traveler& t);
    void work_serial_step(PathTables& tables, i32& budget, WorkerPool* pool);
    /// A finished search's expansions into the running average below.
    void note_search_size(u32 expansions);
    /// How many searches a parallel batch should start with `budget` left: the average search
    /// size says how many could finish within it (+1 for the one that runs it out); the rest
    /// would be thrown away. `limit` when nothing has finished yet.
    size_t batch_slots(i32 budget, size_t limit) const;

    Traveler* head_ = nullptr;
    Traveler* tail_ = nullptr;
    size_t pending_count_ = 0;
    PathSearch search_;
    u64 searches_done_ = 0;
    u64 expansions_done_ = 0;
};

/// Speculative cross-army parallel runner for each army's next path searches.
///
/// Before `SimState::tick_armies()` loops over armies 0..N-1, call `speculate(...)` to run
/// each army's in-flight search and the ones queued behind it, as far as its budget goes, in
/// parallel across `WorkerPool`. The runs build no clusters: one that needs a dirty cluster
/// pauses there and goes on, building, at its commit. (A clean cluster only changes by being
/// dirtied, which moves the tables' dirty_epoch(); the grid's stamp stays for caps that block
/// neither ground nor water.) When
/// `allow_blockers` is true, blocker-using searches (`SearchType::Initial`/`Repath`/`Leader`)
/// are speculated too, recording the union bounding box of cells queried against
/// `MobileBlockers`; the caller must log any mobile-blocker mutation during `tick_armies()` via
/// `note_blocker_rect()` or `invalidate_blockers()`.
/// As the army loop reaches army `index`, call `commit_or_work(...)`: each search in turn whose
/// terrain, occupancy, dirty epoch, blocker bounds (when used), queue position, budget and
/// traveler input fingerprint all still match is swapped in with its result; from the first that
/// doesn't, `queue.work(...)` does the rest.
class CrossArmyPathSpeculator {
public:
    struct Request {
        PathQueue* queue = nullptr;
        i32 budget = 0;
    };

    void speculate(PathTables& tables, const OccupancyGrid& grid, std::span<const Request> armies,
                   WorkerPool* pool, bool allow_blockers = false);

    /// Record a localized mobile-blocker mutation covering world XZ `[min_x, max_x] x [min_z,
    /// max_z]`. Non-finite bounds fall back to `invalidate_blockers()`.
    void note_blocker_rect(f32 min_x, f32 min_z, f32 max_x, f32 max_z) noexcept;
    /// Invalidate all speculated slots that queried `MobileBlockers` (blocker-free slots stay
    /// valid).
    void invalidate_blockers() noexcept { blockers_invalidated_ = true; }

    void commit_or_work(size_t army_index, PathQueue& queue, PathTables& tables,
                        const OccupancyGrid& grid, i32& budget, WorkerPool* pool);

    void reset();
    bool active() const noexcept { return valid_; }
    u64 hits() const { return hits_; }
    u64 misses() const { return misses_; }
    u64 speculated() const { return speculated_; }

private:
    /// The largest map has 4096 cells a side; what lies beyond counts as its edge.
    static constexpr i32 kBlockerSquare = 8;
    static constexpr i32 kBlockerSide = 4096 / kBlockerSquare;
    static constexpr size_t kBlockerRowWords = kBlockerSide / 64;

    static i32 blocker_square(f32 v) noexcept;
    bool blocker_bounds_mutated(const OccupancyRect& q) const noexcept;

    /// The most searches run ahead for one army (its budget rarely ends more).
    static constexpr size_t kMaxChain = 4;

    /// One search run ahead: what it was given, and what came of it.
    struct Link {
        bool was_inflight = false;
        bool uses_blockers = false;
        Traveler* traveler = nullptr;
        EntityId owner_id{};
        u64 traveler_fp = 0;
        u32 start_expansions = 0;
        size_t start_nodes = 0;
        i32 start_budget = 0;
        i32 budget_after = 0;
        OccupancyRect blocker_bounds{};
        PathSearch::Step step = PathSearch::Step::Continue;
        PathSearch search;
    };
    /// One army's: its queue's next searches, in order.
    struct Slot {
        PathQueue* queue = nullptr;
        i32 start_budget = 0;
        size_t planned = 0; ///< links set up
        size_t ran = 0;     ///< of them, the ones its budget reached
        std::array<Link, kMaxChain> links;
    };

    void run_chain(PathTables& tables, Slot& slot) const;
    bool still_holds(const Link& link, const PathQueue& queue, const PathTables& tables,
                     const OccupancyGrid& grid, i32 budget) const;

    std::vector<Slot> slots_;
    std::vector<size_t> active_indices_;
    std::vector<u64> blocker_bits_;
    bool blockers_marked_ = false;
    bool blockers_invalidated_ = false;
    u64 terrain_stamp_ = 0;
    u64 occupancy_stamp_ = 0;
    u64 dirty_epoch_ = 0;
    bool valid_ = false;
    u64 hits_ = 0;
    u64 misses_ = 0;
    u64 speculated_ = 0;
};

/// Cell `c` packed for a lookup, as Moho's int16 x and z.
inline u32 pack_cell(Cell c) {
    return static_cast<u32>(static_cast<u16>(c.x)) |
           (static_cast<u32>(static_cast<u16>(c.z)) << 16);
}

/// Rect `r` into a sync checksum fingerprint.
inline void mix_rect(Fnv& f, const OccupancyRect& r) {
    f.mix(pack_cell({r.x0, r.z0}));
    f.mix(pack_cell({r.x1, r.z1}));
}

} // namespace osc::sim::path
