#pragma once

// Moho's path clusters (roadmap item 4c, faf-re Cluster.cpp, ClusterMap.h,
// BitArray2D.cpp): the graph its pathfinder searches between a path's ends.
// A footprint class's map is cut into 8 x 8 cell clusters, each 4 x 4 of
// those into a 32 x 32 one; a cluster keeps only its portals (one where each
// open run crosses its edge) and the cost between each pair inside it,
// quantised. Identical clusters share one payload, across every class's map.
// See docs/plans/2026-10-07-per-class-pathing-design.md.

#include "sim/fnv.hpp"
#include "core/types.hpp"
#include "sim/occupancy.hpp" // OccupancyRect

#include <array>
#include <bit>
#include <cmath>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace osc {
class WorkerPool;
}

namespace osc::sim {
struct StateIO;
}

namespace osc::sim::path {

/// Cells a cluster spans by level (Moho's sClusterSize); level 0 is a cell.
/// Moho's maps are two levels deep.
constexpr u32 kClusterLevels = 2;
constexpr std::array<i32, kClusterLevels + 1> kClusterSize = {1, 8, 32};
constexpr std::array<i32, kClusterLevels + 1> kClusterShift = {0, 3, 5};
/// What building or fetching one cluster costs a budget (WorkOnCluster).
constexpr i32 kClusterCost = 10;
/// The sim's background budget a tick (path_BackgroundBudget).
constexpr i32 kBackgroundBudget = 1000;
/// Each army's search budget a tick (path_ArmyBudget): retail 3599's 1000, measured in the
/// running game; FAF's exe patches it to 2500, which faf-re (FAF's build) shows.
constexpr i32 kArmyPathBudget = 1000;
/// The most a search may expand towards a goal whose edge its footprint fits on nowhere
/// (path_UnreachableTimeoutSearchSteps).
constexpr i32 kUnreachableSearchSteps = 1000;

/// Moho's OccupationData: a level-1 cluster's 9 x 9 window, its own 8 x 8
/// cells and the far boundary lines it shares with its neighbours. Bit x of
/// row z is set when the class may stand with its corner on that cell.
struct OccupationWindow {
    static constexpr i32 kSpan = 9;
    std::array<u16, kSpan> rows{};

    bool open(i32 x, i32 z) const { return ((rows[static_cast<size_t>(z)] >> x) & 1U) != 0; }
    bool operator==(const OccupationWindow& o) const { return rows == o.rows; }
};

/// A portal, in its cluster's cells (0 to the cluster's size, inclusive).
struct ClusterNode {
    u8 x = 0;
    u8 z = 0;
    bool operator==(const ClusterNode& o) const { return x == o.x && z == o.z; }
};

/// Moho's Cluster::Data: a cluster's portals, on its boundary lines and in
/// the order of `x | z << 8`, and the quantised cost between each pair
/// inside it.
struct Cluster {
    /// An edge from a portal: to the one at (x, z), in the cluster's cells.
    struct AdjEdge {
        u8 x = 0;
        u8 z = 0;
        i8 bucket = 0;
    };

    std::vector<ClusterNode> nodes;
    /// Pair (s, t) at pair_index(s, t); -1 where s can't reach t inside.
    std::vector<i8> edges;
    /// Precomputed CSR adjacency derived from `nodes` and `edges` (built by
    /// build_cluster; edges per vertex stored in ascending `to` order, skipping
    /// self and unreachable pairs).
    std::vector<u32> adj_offset;
    std::vector<AdjEdge> adj_edges;
    /// The cache's name for this payload; never reused.
    u64 serial = 0;

    /// Moho's triangular layout: (s < t) at s + t(t - 1) / 2.
    static u32 pair_index(u32 a, u32 b) {
        if (a > b) std::swap(a, b);
        return a + ((b * (b - 1)) >> 1);
    }
    i8 edge(u32 a, u32 b) const { return edges[pair_index(a, b)]; }
    /// Index of portal `(x, z)` in `nodes` (sorted by `x | z << 8`), or
    /// `static_cast<u32>(nodes.size())` if absent.
    u32 find_node(u8 x, u8 z) const {
        const u16 target = static_cast<u16>(x | (static_cast<u16>(z) << 8));
        u32 lo = 0;
        u32 hi = static_cast<u32>(nodes.size());
        while (lo < hi) {
            const u32 mid = lo + ((hi - lo) >> 1);
            const u16 key = static_cast<u16>(nodes[mid].x | (static_cast<u16>(nodes[mid].z) << 8));
            if (key < target) lo = mid + 1;
            else hi = mid;
        }
        if (lo < nodes.size() && nodes[lo].x == x && nodes[lo].z == z) return lo;
        return static_cast<u32>(nodes.size());
    }
    bool same_content(const Cluster& o) const { return nodes == o.nodes && edges == o.edges; }
};
using ClusterRef = std::shared_ptr<const Cluster>;

inline constexpr f32 kOctileFactor = 0.41421354f;

/// exp(q / 6) for q in 0-31: Moho's table (0x00E35DA0), the bits both ways
/// through a bucket on every platform.
inline constexpr std::array<f32, 32> kBucketScale = {
    1.0f,        1.18136041f, 1.39561241f, 1.64872122f, 1.94773400f, 2.30097604f, 2.71828175f,
    3.21127081f, 3.79366802f, 4.48168898f, 5.29449005f, 6.25470114f, 7.38905621f, 8.72913837f,
    10.3122587f, 12.1824942f, 14.3919163f, 17.0020409f, 20.0855370f, 23.7282581f, 28.0316257f,
    33.1154518f, 39.1212845f, 46.2163353f, 54.5981483f, 64.5000916f, 76.1978607f, 90.0171280f,
    106.342674f, 125.629028f, 148.413162f, 175.329437f,
};

/// The octile distance between two cells, max + 0.41421354 min.
inline f32 octile_distance(i32 dx, i32 dz) {
    const f32 x = std::fabs(static_cast<f32>(dx));
    const f32 z = std::fabs(static_cast<f32>(dz));
    return z <= x ? z * kOctileFactor + x : x * kOctileFactor + z;
}
/// Moho's QuantizeEdgeCost: ceil(6 ln(cost / octile)) clamped to 0-31,
/// found as the least bucket whose scale reaches the ratio.
i8 quantize_edge_cost(f32 cost, f32 octile);
/// Moho's DequantizeEdgeCost: octile x exp(bucket / 6), from its table.
inline f32 dequantize_edge_cost(i32 bucket, f32 octile) {
    return kBucketScale[static_cast<size_t>(bucket)] * octile;
}

/// Moho's ClusterBuild(OccupationData): a level-1 cluster from its window.
Cluster build_cluster(const OccupationWindow& window);
/// Moho's ClusterBuild(SubclusterData): a cluster from its 4 x 4 children
/// (x + 4z), the clusters of level `child_level`; a null child is empty.
Cluster build_cluster(const std::array<const Cluster*, 16>& children, u32 child_level);

/// Moho's ClusterCache: built clusters by what they were built from, held
/// while any map holds them.
class ClusterCache {
    friend struct osc::sim::StateIO; // snapshots (state_io.hpp)
public:
    ClusterRef fetch(const OccupationWindow& window);
    ClusterRef fetch(const std::array<ClusterRef, 16>& children, u32 child_level);
    /// Look up a live cached payload without building (serial thread only).
    ClusterRef find_live(const OccupationWindow& window) const;
    ClusterRef find_live(const std::array<const Cluster*, 16>& children, u32 child_level) const;
    /// Commit a pre-built cluster into the cache (or return an already-live hit),
    /// preserving exact fetch() serial/sweep/builds semantics.
    ClusterRef commit_or_fetch(const OccupationWindow& window, Cluster* prebuilt);
    ClusterRef commit_or_fetch(const std::array<ClusterRef, 16>& children, u32 child_level,
                               Cluster* prebuilt);
    /// Payloads still held (tests).
    size_t live_payloads() const;
    /// Clusters built rather than found (tests).
    u64 builds() const { return builds_; }

private:
    struct WindowHash {
        size_t operator()(const OccupationWindow& w) const;
    };
    struct ChildrenKey {
        u32 level = 0;
        std::array<u64, 16> serials{};
        bool operator==(const ChildrenKey& o) const {
            return level == o.level && serials == o.serials;
        }
    };
    struct ChildrenHash {
        size_t operator()(const ChildrenKey& k) const;
    };

    ClusterRef keep(Cluster cluster);
    /// Drop the dead entries once a table reaches `at`, then wait for it to
    /// double.
    template <typename Map> static void sweep(Map& entries, size_t& at);

    std::unordered_map<OccupationWindow, std::weak_ptr<const Cluster>, WindowHash> by_window_;
    std::unordered_map<ChildrenKey, std::weak_ptr<const Cluster>, ChildrenHash> by_children_;
    size_t sweep_windows_at_ = 1024;
    size_t sweep_children_at_ = 1024;
    u64 next_serial_ = 1;
    u64 builds_ = 0;
};

/// Moho's IOccupationSource: a class's window for the level-1 cluster whose
/// corner is cell (x, z).
class OccupationSource {
public:
    virtual ~OccupationSource() = default;
    virtual OccupationWindow window(i32 x, i32 z) const = 0;
    /// Whether window(x, z) is safe to call concurrently from worker threads.
    virtual bool thread_safe() const { return false; }
};

/// Moho's gpg::BitArray2D: bit (x, z) in word x + (z / 32) * width, bit
/// z % 32, so a scan finds the dirty clusters in Moho's order.
class BitGrid {
    friend struct osc::sim::StateIO; // snapshots (state_io.hpp)
public:
    BitGrid() = default;
    BitGrid(i32 width, i32 height);
    i32 width() const { return width_; }
    i32 height() const { return height_; }
    bool test(i32 x, i32 z) const;
    void set(i32 x, i32 z, bool on);
    /// Clipped to the grid.
    void fill(const OccupancyRect& r, bool on);
    /// Moho's AnyBitSet: from word `progress` on, wrapping, the first set
    /// bit (the lowest in its word); `progress` stays on that word.
    bool find_set(u32& progress, i32& x, i32& z) const;
    /// Visit every set bit in exact find_set() order starting at `start_progress`
    /// without mutating state. `fn(u32 word_index, i32 x, i32 z)` returns false to stop.
    template <typename Fn> void for_each_set_from(u32 start_progress, Fn&& fn) const;
    bool any() const;
    /// Its bits, for the sync checksum.
    void fingerprint(Fnv& f) const;

private:
    i32 width_ = 0;
    i32 height_ = 0;
    std::vector<u32> words_;
};

template <typename Fn> void BitGrid::for_each_set_from(u32 start_progress, Fn&& fn) const {
    const auto size = static_cast<u32>(words_.size());
    if (size == 0) return;
    u32 cur = start_progress < size ? start_progress : 0;
    for (u32 looked = 0; looked < size; ++looked) {
        u32 word = words_[cur];
        while (word != 0) {
            const u32 bit = static_cast<u32>(std::countr_zero(word));
            word &= word - 1;
            const i32 x = static_cast<i32>(cur % static_cast<u32>(width_));
            const i32 z =
                static_cast<i32>(bit) + 32 * static_cast<i32>(cur / static_cast<u32>(width_));
            if (!fn(cur, x, z)) return;
        }
        if (++cur == size) cur = 0;
    }
}

/// Moho's gpg::HaStar::ClusterMap: one class's clusters, levels 1 and 2,
/// each rebuilt when dirty as a search or the background work reaches it.
class ClusterMap {
    friend struct osc::sim::StateIO; // snapshots (state_io.hpp)
public:
    /// A map of `width` x `height` cells, rounded up to whole top-level
    /// clusters, for a class `size_x` x `size_z`. Every cluster starts dirty.
    ClusterMap(const OccupationSource& source, ClusterCache& cache, u32 width, u32 height,
               i32 size_x, i32 size_z);

    /// Cells, rounded up to whole top-level clusters.
    i32 width() const { return width_; }
    i32 height() const { return height_; }
    /// Clusters across and down at `level`.
    i32 clusters_x(u32 level) const { return width_ >> kClusterShift[level]; }
    i32 clusters_z(u32 level) const { return height_ >> kClusterShift[level]; }

    /// Cells [r.x0, r.x1) x [r.z0, r.z1) changed: dirty every cluster whose
    /// window reads one (Moho's DirtyRect; see the design doc for its pad).
    void dirty_rect(const OccupancyRect& r);
    /// Moho's WorkOnCluster: make cluster (cx, cz) of `level` current,
    /// children first, at kClusterCost each from `budget`. False, with the
    /// cluster still dirty, when the budget ran out first.
    bool work_on_cluster(i32 cx, i32 cz, u32 level, i32& budget);
    /// Moho's BackgroundWork: rebuild dirty top-level clusters, scanning on
    /// from where the last call stopped, until done or out of budget.
    void background_work(i32& budget);
    /// Same, with an explicit WorkerPool* (nullptr forces single-threaded execution).
    void background_work(i32& budget, WorkerPool* pool);
    /// Batch background_work across multiple ClusterMaps sharing one ClusterCache:
    /// computes dirty windows & clusters in parallel via `pool`, then commits
    /// into ClusterCache serially in exact canonical (map, cluster) order.
    static void background_work_batch(const std::vector<ClusterMap*>& maps, i32& budget,
                                      WorkerPool* pool);

    /// The cluster as last built (null before its first build).
    const Cluster* cluster(u32 level, i32 cx, i32 cz) const {
        return levels_[level][index(level, cx, cz)].get();
    }
    /// A hold on it, kept across further builds.
    ClusterRef cluster_ref(u32 level, i32 cx, i32 cz) const {
        return levels_[level][index(level, cx, cz)];
    }
    /// Moho's ClusterRect: the world rect of the `level` cluster(s) holding
    /// cell (x, z), a cell beyond on the far sides (both clusters for a
    /// cell on a line between them); at level 0, the 3 x 3 around it.
    OccupancyRect cluster_rect(i32 x, i32 z, u32 level) const;
    /// Moho's ClusterIndexRect: the `level` clusters holding cell (x, z) (two
    /// for a cell on a line between them, four at a corner).
    OccupancyRect cluster_index_rect(i32 x, i32 z, u32 level) const;
    bool dirty(u32 level, i32 cx, i32 cz) const { return dirty_[level].test(cx, cz); }
    /// Nothing dirty since the background work last looked.
    bool done() const { return done_; }
    /// Every clean cluster built, at no cost: a loaded game's maps, whose
    /// clean clusters the original had built (a clean cluster is exactly
    /// what its window or its children make, but for ground flattened since:
    /// StateIO::save_path_maps keeps those windows).
    void rebuild_clean(WorkerPool* pool);
    /// What is dirty and where the background work has got to, for the
    /// sync checksum (a clean cluster is what its cells make).
    void fingerprint(Fnv& f) const;

private:
    size_t index(u32 level, i32 cx, i32 cz) const {
        return static_cast<size_t>(cz) * static_cast<size_t>(clusters_x(level)) +
               static_cast<size_t>(cx);
    }

    const OccupationSource& source_;
    ClusterCache& cache_;
    i32 width_ = 0;
    i32 height_ = 0;
    i32 size_x_ = 1;
    i32 size_z_ = 1;
    std::array<std::vector<ClusterRef>, kClusterLevels + 1> levels_; ///< [0] unused
    std::array<BitGrid, kClusterLevels + 1> dirty_;
    u32 progress_ = 0;
    bool done_ = false;
};

} // namespace osc::sim::path
