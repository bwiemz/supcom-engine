// The hierarchical path search (roadmap item 4c-2a): Moho's A* over cells
// and cluster portals (faf-re AStarSearch.h, PathTables.cpp PathQueue), its
// army queue, and CAiPathFinder's rules for one unit's search.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/footprint.hpp"
#include "core/worker_pool.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/fnv.hpp"
#include "sim/occupancy.hpp"
#include "sim/path_clusters.hpp"
#include "sim/path_finder.hpp"
#include "sim/path_search.hpp"
#include "sim/path_tables.hpp"

#include <algorithm>
#include <array>
#include <climits>
#include <cstdlib>
#include <memory>
#include <span>
#include <utility>
#include <vector>

using osc::f32;
using osc::i16;
using osc::i32;
using osc::u32;
using osc::u8;
using osc::blueprints::NamedFootprint;
using osc::sim::OccupancyGrid;
using osc::sim::OccupancyRect;
using osc::sim::PathTables;
using osc::sim::path::Cell;
using osc::sim::path::CellIndex;
using osc::sim::path::OpenHeap;
using osc::sim::path::pack_cell;
using osc::sim::path::PathFinder;
using osc::sim::path::PathQueue;
using osc::sim::path::PathWorld;
using osc::sim::path::SearchType;
namespace oc = osc::blueprints::occupancy;
namespace path = osc::sim::path;

namespace {

constexpr u32 kMap = 256;

std::unique_ptr<osc::map::Terrain> flat_terrain(u32 size) {
    std::vector<osc::u16> heights(static_cast<size_t>(size + 1) * (size + 1), 1280);
    osc::map::Heightmap hm(size, size, 1.0f / 128.0f, std::move(heights));
    return std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false);
}

/// A lake 5 deep over vertices [100, 200] each way, with an island over
/// [140, 160]: no land unit reaches the island.
std::unique_ptr<osc::map::Terrain> lake_terrain(u32 size) {
    std::vector<osc::u16> heights(static_cast<size_t>(size + 1) * (size + 1), 1280);
    for (u32 z = 100; z <= 200; ++z) {
        for (u32 x = 100; x <= 200; ++x) {
            const bool island = x >= 140 && x <= 160 && z >= 140 && z <= 160;
            if (!island) {
                heights[static_cast<size_t>(z) * (size + 1) + x] = 0;
            }
        }
    }
    osc::map::Heightmap hm(size, size, 1.0f / 128.0f, std::move(heights));
    return std::make_unique<osc::map::Terrain>(std::move(hm), 5.0f, true);
}

NamedFootprint land_class(int size) {
    NamedFootprint f;
    f.name = "Land";
    f.size_x = static_cast<u8>(size);
    f.size_z = static_cast<u8>(size);
    f.caps = oc::kLand;
    f.max_water_depth = 0.05f;
    f.max_slope = 0.75f;
    return f;
}

/// A 256 x 256 flat map with land classes 1x1, 3x3 and 5x5.
struct World {
    std::unique_ptr<osc::map::Terrain> terrain = flat_terrain(kMap);
    OccupancyGrid grid{kMap, kMap};
    std::vector<NamedFootprint> classes{land_class(1), land_class(3), land_class(5)};
    std::unique_ptr<PathTables> tables;

    void make_tables() { tables = std::make_unique<PathTables>(classes, *terrain, grid); }
    PathWorld world(i32 pathcap = 100000) const {
        return {terrain.get(),
                &grid,
                {0, 0, static_cast<i32>(kMap), static_cast<i32>(kMap)},
                false,
                pathcap};
    }
    /// A finder for class `cls` standing at cell `from` (its corner), bound
    /// for cell `to`.
    void aim(PathFinder& f, i32 cls, Cell from, Cell to, SearchType type = SearchType::None,
             i32 pathcap = 100000) const {
        const NamedFootprint& fp = classes[static_cast<size_t>(cls)];
        f.set_unit(fp, cls, false);
        const f32 x = static_cast<f32>(from.x) + static_cast<f32>(fp.size_x) * 0.5f;
        const f32 z = static_cast<f32>(from.z) + static_cast<f32>(fp.size_z) * 0.5f;
        f.prepare(world(pathcap), type, from, x, z);
        f.set_goal({{to.x, to.z, to.x + 1, to.z + 1}, {}});
    }
};

/// Search to the end with budget `slice` a call.
u32 run(World& w, PathQueue& q, PathFinder& f, i32 slice = INT_MAX / 2) {
    q.queue(f);
    u32 calls = 0;
    while (!f.has_result() && calls < 100000) {
        i32 budget = slice;
        q.work(*w.tables, budget);
        ++calls;
    }
    return calls;
}

/// Each step of a path is to a neighbouring cell, or a jump between two
/// portals of one cluster.
bool steps_are_edges(const PathTables& tables, i32 cls, const std::vector<Cell>& cells) {
    const path::ClusterMap& m = tables.map(static_cast<size_t>(cls));
    for (size_t i = 1; i < cells.size(); ++i) {
        const Cell a = cells[i - 1];
        const Cell b = cells[i];
        if (std::abs(a.x - b.x) <= 1 && std::abs(a.z - b.z) <= 1) continue;
        bool shared = false;
        for (u32 level = 1; level <= path::kClusterLevels && !shared; ++level) {
            const OccupancyRect ra = m.cluster_index_rect(a.x, a.z, level);
            const OccupancyRect rb = m.cluster_index_rect(b.x, b.z, level);
            shared = ra.x0 < rb.x1 && rb.x0 < ra.x1 && ra.z0 < rb.z1 && rb.z0 < ra.z1;
        }
        if (!shared) return false;
    }
    return true;
}

struct MockBlockers final : osc::sim::path::MobileBlockers {
    std::vector<OccupancyRect> blocked_rects;
    osc::u64 owner_epoch = 1;

    bool unit_blocked(osc::sim::EntityId, Cell c, i32) const override {
        for (const OccupancyRect& r : blocked_rects) {
            if (c.x >= r.x0 && c.x < r.x1 && c.z >= r.z0 && c.z < r.z1) {
                return true;
            }
        }
        return false;
    }
    bool unit_blocked_at(osc::sim::EntityId id, f32 x, f32 z, i32 mode) const override {
        return unit_blocked(id, {static_cast<i32>(x), static_cast<i32>(z)}, mode);
    }
    bool swept_blocked(osc::sim::EntityId, const osc::sim::path::WorldPoint&,
                       const osc::sim::path::WorldPoint&, i32) const override {
        return false;
    }
    osc::u64 owner_fingerprint(osc::sim::EntityId id) const override {
        return id.key() ^ (owner_epoch * 0x9E3779B97F4A7C15ull);
    }
    bool thread_safe() const override { return true; }
};

} // namespace

TEST_CASE("Moho's open heap: the cheapest first, an equal priority over the older, handles "
          "reused",
          "[path_search]") {
    OpenHeap h;
    const i32 a = h.push(5.0f, 0);
    h.push(5.0f, 1);
    CHECK(h.top() == 1); // equal rises past its parent
    h.push(3.0f, 2);
    CHECK(h.top() == 2);
    h.update(a, 1.0f);
    CHECK(h.top() == 0);
    h.pop();
    CHECK(h.top() == 2);
    const i32 reused = h.push(9.0f, 3);
    CHECK(reused == a); // the popped node's handle comes back
    h.pop();
    h.pop();
    CHECK(h.top() == 3);
    h.pop();
    CHECK(h.empty());
}

TEST_CASE("A search's cell index: the first node a cell gets stays, through growth; cleared, "
          "it holds nothing",
          "[path_search]") {
    CellIndex index;
    CHECK(index.find(0) == nullptr);
    // Every cell of a 100x100 square, the corner cells at -1 among them
    // (0xFFFFFFFF packed), well past the first table's 1,024 slots.
    u32 next = 0;
    for (i32 z = -1; z < 99; ++z)
        for (i32 x = -1; x < 99; ++x) {
            const auto [node, made] =
                index.try_emplace(pack_cell(Cell{static_cast<i16>(x), static_cast<i16>(z)}), next);
            CHECK(made);
            CHECK(node == next);
            ++next;
        }
    const u32 corner = pack_cell(Cell{-1, -1});
    REQUIRE(index.find(corner) != nullptr);
    CHECK(*index.find(corner) == 0);
    const auto [again, made] = index.try_emplace(corner, 12345);
    CHECK_FALSE(made);
    CHECK(again == 0);
    for (u32 n = 0; n < next; n += 997) {
        const auto x = static_cast<i16>(static_cast<i32>(n % 100) - 1);
        const auto z = static_cast<i16>(static_cast<i32>(n / 100) - 1);
        const u32* found = index.find(pack_cell(Cell{x, z}));
        REQUIRE(found != nullptr);
        CHECK(*found == n);
    }
    index.set(corner, 7); // a snapshot's load sets each node
    CHECK(*index.find(corner) == 7);
    index.clear();
    CHECK(index.find(corner) == nullptr);
    CHECK(index.find(pack_cell(Cell{50, 50})) == nullptr);
    CHECK(index.try_emplace(pack_cell(Cell{50, 50}), 3) == std::pair<u32, bool>{3, true});
    CHECK(index.find(corner) == nullptr);
}

TEST_CASE("Across an open map the path is cells near its ends and portal jumps between, "
          "found in a few hundred expansions",
          "[path_search]") {
    World w;
    w.make_tables();
    PathQueue q;
    PathFinder f;
    w.aim(f, 0, {10, 10}, {203, 181}); // neither on a cluster line
    run(w, q, f);
    REQUIRE(f.has_result());
    CHECK(f.reached());
    const std::vector<Cell>& p = f.path();
    REQUIRE(p.size() >= 2);
    CHECK(p.front() == Cell{10, 10});
    CHECK(p.back() == Cell{203, 181});
    CHECK(steps_are_edges(*w.tables, 0, p));
    // Portal jumps in the middle, cell steps at the ends.
    bool jumped = false;
    for (size_t i = 1; i < p.size(); ++i)
        jumped = jumped || std::abs(p[i].x - p[i - 1].x) > 1 || std::abs(p[i].z - p[i - 1].z) > 1;
    CHECK(jumped);
    CHECK(std::abs(p[1].x - p[0].x) <= 1);
    CHECK(std::abs(p.back().x - p[p.size() - 2].x) <= 1);
    CHECK(q.search().expansions() < 600);
}

TEST_CASE("A gap in a wall passes the classes that fit it; a bigger one gets the way to the "
          "nearest place it can reach",
          "[path_search]") {
    World w;
    // A wall down x = 120-121, open at z = 100-103: four cells.
    w.grid.fill(oc::kLand, {120, 0, 122, 100}, true);
    w.grid.fill(oc::kLand, {120, 104, 122, static_cast<i32>(kMap)}, true);
    w.make_tables();
    for (const i32 cls : {0, 1}) {
        INFO("class " << cls);
        PathQueue q;
        PathFinder f;
        w.aim(f, cls, {40, 40}, {200, 40});
        run(w, q, f);
        REQUIRE(f.has_result());
        CHECK(f.reached());
        CHECK(steps_are_edges(*w.tables, cls, f.path()));
    }
    PathQueue q;
    PathFinder f;
    w.aim(f, 2, {40, 40}, {200, 40}); // 5 wide
    run(w, q, f);
    REQUIRE(f.has_result());
    CHECK_FALSE(f.reached());
    REQUIRE_FALSE(f.path().empty());
    // Its corner can come no nearer than 5 west of the wall, and it got
    // as far as the portals there.
    CHECK(f.path().back().x <= 115);
    CHECK(f.path().back().x >= 96);
}

TEST_CASE("A search spread over many ticks finds what one tick's search finds", "[path_search]") {
    World w;
    w.grid.fill(oc::kLand, {60, 20, 64, 230}, true);
    w.grid.fill(oc::kLand, {150, 0, 152, 200}, true);
    w.make_tables();
    PathQueue whole_q;
    PathFinder whole;
    w.aim(whole, 1, {20, 120}, {230, 30});
    CHECK(run(w, whole_q, whole) == 1);

    World w2;
    w2.grid.fill(oc::kLand, {60, 20, 64, 230}, true);
    w2.grid.fill(oc::kLand, {150, 0, 152, 200}, true);
    w2.make_tables(); // its clusters built on demand, a slice at a time
    PathQueue sliced_q;
    PathFinder sliced;
    w2.aim(sliced, 1, {20, 120}, {230, 30});
    CHECK(run(w2, sliced_q, sliced, 7) > 10);
    REQUIRE(whole.has_result());
    REQUIRE(sliced.has_result());
    CHECK(whole.reached());
    CHECK(sliced.reached() == whole.reached());
    CHECK(sliced.path() == whole.path());
}

TEST_CASE("Out of pathcap, or with no way there, a search hands back the way to the cell it "
          "found nearest",
          "[path_search]") {
    World w;
    // The goal walled in.
    w.grid.fill(oc::kLand, {96, 96, 112, 98}, true);
    w.grid.fill(oc::kLand, {96, 110, 112, 112}, true);
    w.grid.fill(oc::kLand, {96, 98, 98, 110}, true);
    w.grid.fill(oc::kLand, {110, 98, 112, 110}, true);
    w.make_tables();
    PathQueue q;
    PathFinder f;
    w.aim(f, 0, {20, 103}, {104, 103});
    run(w, q, f);
    REQUIRE(f.has_result());
    CHECK_FALSE(f.reached());
    CHECK(f.path().front() == Cell{20, 103});
    // Beside the walls, outside them.
    const Cell near = f.path().back();
    CHECK(f.heuristic(near) < 9.0f);
    CHECK_FALSE((near.x >= 96 && near.x < 112 && near.z >= 96 && near.z < 112));

    PathQueue q2;
    PathFinder capped;
    w.aim(capped, 0, {20, 20}, {200, 20}, SearchType::None, 5);
    run(w, q2, capped);
    REQUIRE(capped.has_result());
    CHECK_FALSE(capped.reached());
    CHECK(capped.path().front() == Cell{20, 20});
    CHECK(capped.path().back().x > 20);
}

TEST_CASE("The queue serves its travelers in turn, one in flight across ticks, and lets one "
          "go unheard",
          "[path_search]") {
    World w;
    w.make_tables();
    PathQueue q;
    PathFinder a;
    PathFinder b;
    PathFinder c;
    w.aim(a, 0, {10, 10}, {240, 240});
    w.aim(b, 0, {20, 10}, {30, 10});
    w.aim(c, 0, {30, 10}, {40, 10});
    q.queue(a);
    q.queue(b);
    q.queue(c);
    i32 budget = 20;
    q.work(*w.tables, budget);
    CHECK(budget <= 0);
    CHECK_FALSE(a.has_result()); // still in flight
    CHECK(q.search().traveler() == &a);
    CHECK(q.queued(b));
    q.cancel(a);
    q.cancel(c);
    CHECK_FALSE(q.queued(a));
    CHECK_FALSE(q.queued(c));
    budget = 100000;
    q.work(*w.tables, budget);
    CHECK_FALSE(a.has_result());
    CHECK(b.has_result());
    CHECK(b.reached());
    CHECK_FALSE(c.has_result());
    CHECK(budget > 0); // nobody left: the rest goes unspent
}

TEST_CASE("A finder searches cell by cell round its start and its goal (or round the unit, "
          "repathing), and inside the playable area by its span",
          "[path_search]") {
    World w;
    PathFinder f;
    w.aim(f, 1, {50, 50}, {150, 150});
    CHECK(f.should_search_rect({49, 49, 52, 52}));       // holds the start
    CHECK_FALSE(f.should_search_rect({80, 80, 90, 90})); // between
    CHECK(f.should_search_rect({145, 145, 151, 151}));   // overlaps the goal
    CHECK_FALSE(f.should_search_rect({52, 52, 52, 60})); // empty

    f.set_goal({{140, 140, 160, 160}, {145, 145, 155, 155}});
    CHECK_FALSE(f.should_search_rect({146, 146, 150, 150})); // inside the inner rect
    CHECK(f.is_goal({141, 141}));
    CHECK_FALSE(f.is_goal({150, 150}));
    CHECK_FALSE(f.is_goal({160, 150}));
    CHECK(f.heuristic({130, 150}) == 10.0f * 1.01f);

    // Repathing: the 16 x 16 round the unit, the last three times.
    PathFinder r;
    w.aim(r, 1, {50, 50}, {150, 150}, SearchType::Repath);
    CHECK(r.should_search_rect({40, 40, 45, 45}));
    CHECK_FALSE(r.should_search_rect({70, 70, 75, 75}));
    for (const i32 x : {80, 110, 140, 170})
        r.prepare(w.world(), SearchType::Repath, {x, 50}, static_cast<f32>(x) + 1.5f, 51.5f);
    CHECK(r.history().size() == 3);
    CHECK_FALSE(r.should_search_rect({40, 40, 45, 45})); // forgotten
    CHECK(r.should_search_rect({108, 50, 112, 52}));

    // The playable area: a 3-wide footprint keeps 3 cells from its edge,
    // but only once the unit is inside it.
    PathFinder b;
    PathWorld pw = w.world();
    pw.playable = {10, 10, 200, 200};
    b.set_unit(w.classes[1], 1, false);
    b.prepare(pw, SearchType::None, {50, 50}, 51.5f, 51.5f);
    f32 cost = 1.0f;
    CHECK_FALSE(b.in_bounds({50, 50}, {12, 50}, cost));
    CHECK(b.in_bounds({50, 50}, {13, 50}, cost));
    CHECK_FALSE(b.in_bounds({50, 50}, {50, 198}, cost));
    b.prepare(pw, SearchType::None, {5, 50}, 6.5f, 51.5f); // outside
    CHECK(b.in_bounds({5, 50}, {2, 50}, cost));
    pw.use_whole_map = true;
    b.prepare(pw, SearchType::None, {50, 50}, 51.5f, 51.5f);
    CHECK(b.in_bounds({50, 50}, {0, 50}, cost));
}

TEST_CASE("A goal whose edge the footprint fits on nowhere caps its search at 1000 expansions, "
          "the edge walked through the line just past the rect, SUB not counting on water",
          "[path_search]") {
    World w;
    w.grid.fill(oc::kLand, {30, 30, 32, 31}, true);
    w.grid.fill(oc::kLand, {30, 31, 31, 32}, true);
    PathFinder e;
    w.aim(e, 0, {10, 10}, {30, 30}, SearchType::None, 50);
    CHECK(e.pathcap() == 50);
    w.grid.fill(oc::kLand, {31, 31, 32, 32}, true);
    e.set_goal({{30, 30, 31, 31}, {}});
    CHECK(e.pathcap() == 1000);

    const bool on_water = GENERATE(false, true);
    w.terrain = lake_terrain(kMap);
    NamedFootprint sub;
    sub.name = "Sub";
    sub.size_x = 1;
    sub.size_z = 1;
    sub.caps = oc::kSub;
    sub.min_water_depth = 1.5f;
    sub.max_water_depth = 100.0f;
    PathFinder s;
    s.set_unit(sub, 0, on_water);
    s.prepare(w.world(50), SearchType::None, {110, 110}, 110.5f, 110.5f);
    s.set_goal({{120, 120, 121, 121}, {}});
    CHECK(s.pathcap() == (on_water ? 1000 : 50));
}

TEST_CASE("A search towards a goal its footprint fits nowhere on expands as far whatever the "
          "army's pathcap; towards one it fits on, as far as the pathcap",
          "[path_search]") {
    const bool in_water = GENERATE(false, true);
    World w;
    w.terrain = lake_terrain(kMap);
    w.make_tables();
    const Cell goal = in_water ? Cell{120, 120} : Cell{150, 150};
    std::vector<u32> expanded;
    for (const i32 cap : {10, 100000}) {
        PathQueue q;
        PathFinder f;
        w.aim(f, 0, {50, 50}, goal, SearchType::None, cap);
        CHECK(f.pathcap() == (in_water ? 1000 : cap));
        run(w, q, f);
        REQUIRE(f.has_result());
        CHECK_FALSE(f.reached());
        CHECK_FALSE(f.path().empty());
        expanded.push_back(q.search().expansions());
    }
    INFO("in water " << in_water << ": " << expanded[0] << ", " << expanded[1]);
    if (in_water) {
        CHECK(expanded[0] == expanded[1]);
        CHECK(expanded[0] > 11);
        CHECK(expanded[0] <= 1001);
    } else {
        CHECK(expanded[0] == 11);
        CHECK(expanded[1] > 11);
    }
}

TEST_CASE("A unit standing inside an obstacle searches without its footprint test, so it can "
          "walk out of its cluster",
          "[path_search]") {
    World w;
    w.grid.fill(oc::kLand, {46, 46, 54, 54}, true); // a factory, say
    w.make_tables();
    PathQueue q;
    PathFinder f;
    w.aim(f, 0, {50, 50}, {100, 50});
    CHECK(f.can_traverse({47, 47})); // no footprint test: it doesn't fit where it stands
    run(w, q, f);
    REQUIRE(f.has_result());
    CHECK(f.reached());

    PathFinder g;
    w.aim(g, 0, {30, 50}, {100, 50});
    CHECK_FALSE(g.can_traverse({47, 47}));
    CHECK(g.can_traverse({30, 30}));
}

TEST_CASE("A traveler gone mid-search leaves its queue, and a queue gone first lets its "
          "travelers go",
          "[path_search]") {
    World w;
    w.make_tables();
    PathQueue q;
    PathFinder keep;
    w.aim(keep, 0, {20, 10}, {30, 10});
    {
        PathFinder gone;
        w.aim(gone, 0, {10, 10}, {240, 240});
        q.queue(gone);
        q.queue(keep);
        i32 budget = 20;
        q.work(*w.tables, budget); // `gone` in flight
        CHECK(q.search().traveler() == &gone);
        CHECK(gone.queue() == &q);
    }
    CHECK(q.search().traveler() == nullptr);
    i32 budget = 100000;
    q.work(*w.tables, budget);
    CHECK(keep.has_result());
    CHECK(keep.queue() == nullptr);

    PathFinder outlives;
    w.aim(outlives, 0, {20, 10}, {30, 10});
    {
        PathQueue short_lived;
        short_lived.queue(outlives);
        CHECK(outlives.queue() == &short_lived);
    }
    CHECK(outlives.queue() == nullptr); // and its destructor touches nothing

    // Queued on one queue, then another: it moves.
    PathQueue a;
    PathQueue b;
    PathFinder mover;
    w.aim(mover, 0, {20, 10}, {30, 10});
    a.queue(mover);
    b.queue(mover);
    CHECK_FALSE(a.queued(mover));
    CHECK(b.queued(mover));
}

TEST_CASE("Intrusive PathQueue preserves FIFO order across middle/edge cancels and re-queues",
          "[path_search]") {
    using osc::sim::path::Traveler;
    World w;
    w.make_tables();
    PathQueue q;
    std::array<PathFinder, 5> f;
    for (size_t i = 0; i < f.size(); ++i) {
        w.aim(f[i], 0, {10 + static_cast<i32>(i) * 4, 10}, {240, 240});
        q.queue(f[i]);
    }
    const auto order = [&] {
        std::vector<const Traveler*> v;
        for (const Traveler* t : q.pending()) v.push_back(t);
        return v;
    };
    REQUIRE(q.pending().size() == 5);
    CHECK(q.pending().front() == &f[0]);
    CHECK(q.pending().back() == &f[4]);
    for (const auto& t : f) CHECK(q.queued(t));

    // Cancel middle, front, back.
    q.cancel(f[2]);
    CHECK_FALSE(q.queued(f[2]));
    CHECK(order() == std::vector<const Traveler*>{&f[0], &f[1], &f[3], &f[4]});

    q.cancel(f[0]);
    CHECK_FALSE(q.queued(f[0]));
    CHECK(q.pending().front() == &f[1]);

    q.cancel(f[4]);
    CHECK_FALSE(q.queued(f[4]));
    CHECK(q.pending().back() == &f[3]);
    CHECK(order() == std::vector<const Traveler*>{&f[1], &f[3]});

    // Re-queue moves an already pending traveler to the back.
    q.queue(f[1]);
    CHECK(order() == std::vector<const Traveler*>{&f[3], &f[1]});

    // Start f[3] in flight, then re-queue it: abandons active search and appends to back.
    i32 budget = 15;
    q.work(*w.tables, budget);
    REQUIRE(q.search().traveler() == &f[3]);
    CHECK(q.queued(f[3]));
    CHECK(order() == std::vector<const Traveler*>{&f[1]});

    q.queue(f[3]);
    CHECK(q.search().traveler() == nullptr);
    CHECK(q.queued(f[3]));
    CHECK(order() == std::vector<const Traveler*>{&f[1], &f[3]});

    // Cancel everything and confirm empty state.
    q.cancel(f[1]);
    q.cancel(f[3]);
    CHECK(q.pending().empty());
    CHECK(q.pending().front() == nullptr);
    CHECK(q.pending().back() == nullptr);
}

TEST_CASE("TerrainCapsCache matches map_caps bit-for-bit across pow2/f32 scales, pure/mixed "
          "layers, incremental flattenings, and full blocking rebuilds",
          "[path_search]") {
    using osc::blueprints::Footprint;
    using osc::sim::map_caps;
    using osc::sim::TerrainCapsCache;

    const auto make_fp = [](u8 sx, u8 sz, u8 caps, f32 min_wd, f32 max_wd, f32 max_slope) {
        Footprint fp;
        fp.size_x = sx;
        fp.size_z = sz;
        fp.caps = caps;
        fp.min_water_depth = min_wd;
        fp.max_water_depth = max_wd;
        fp.max_slope = max_slope;
        return fp;
    };

    const std::array<Footprint, 4> cached_fps = {
        make_fp(2, 2, oc::kLand, 0.0f, 0.05f, 0.75f),                 // 1-bit land
        make_fp(3, 3, oc::kWater, 1.5f, 1000.0f, 0.0f),               // 1-bit water
        make_fp(2, 4, oc::kLand | oc::kSeabed, 0.0f, 1000.0f, 0.75f), // 2-bit mixed
        make_fp(2, 3, oc::kLand | oc::kWater, 0.25f, 1.5f, 0.5f),     // 2-bit mixed
    };
    const Footprint uncached_fp = make_fp(4, 4, oc::kLand, 0.0f, 0.05f, 0.75f);

    for (const f32 scale : {1.0f / 128.0f, 1.0f / 100.0f}) {
        INFO("scale " << scale);
        constexpr u32 kSize = 160;
        std::vector<osc::u16> heights(static_cast<size_t>(kSize + 1) * (kSize + 1), 0);
        for (u32 z = 0; z <= kSize; ++z) {
            for (u32 x = 0; x <= kSize; ++x) {
                // Mix flat land, gentle shore, deep water, and steep cliff bands.
                u32 raw = 1600;
                if (x < 50) raw = 700 + x * 12; // underwater -> shore
                else if (x >= 90 && x < 110) raw = 1600 + ((x - 90) % 4) * 140; // steep ridges
                if (z >= 70 && z < 100) raw = raw > 500 ? raw - 450 : 100;      // channel
                heights[static_cast<size_t>(z) * (kSize + 1) + x] = static_cast<osc::u16>(raw);
            }
        }
        osc::map::Heightmap hm(kSize, kSize, scale, std::move(heights));
        osc::map::Terrain terrain(std::move(hm), 10.0f, true);
        std::vector<u8> types(static_cast<size_t>(kSize) * kSize, 1);
        for (u32 z = 20; z < 35; ++z) {
            for (u32 x = 25; x < 40; ++x) types[static_cast<size_t>(z) * kSize + x] = 9;
        }
        terrain.set_terrain_types(std::move(types));
        std::array<bool, 256> blocking{};
        blocking[9] = true;
        terrain.set_blocking_types(blocking);

        TerrainCapsCache cache;
        for (const Footprint& fp : cached_fps) {
            cache.prewarm(fp, terrain, &osc::WorkerPool::instance());
        }
        REQUIRE(cache.entry_count() == cached_fps.size());

        const auto verify_all = [&] {
            for (const Footprint& fp : cached_fps) {
                for (i32 z = -1; z <= static_cast<i32>(kSize); ++z) {
                    for (i32 x = -1; x <= static_cast<i32>(kSize); ++x) {
                        const u8 got = cache.lookup(fp, terrain, x, z);
                        const u8 expected = map_caps(fp, terrain, x, z);
                        if (got != expected) {
                            INFO("fp " << int(fp.size_x) << "x" << int(fp.size_z) << " caps "
                                       << int(fp.caps) << " at " << x << "," << z);
                            REQUIRE(got == expected);
                        }
                    }
                }
            }
        };

        verify_all();

        // Incremental flattening patch path.
        terrain.flatten(42, 45, 14, 12, 13.5f);
        terrain.flatten(95, 75, 8, 8, 8.2f);
        cache.sync(terrain, &osc::WorkerPool::instance());
        verify_all();

        // Full rebuild via changed_everywhere() (blocking types change).
        blocking[9] = false;
        blocking[1] = false;
        terrain.set_blocking_types(blocking);
        cache.sync(terrain, &osc::WorkerPool::instance());
        verify_all();

        // Read-only const miss fallback must not mutate entry_count().
        const TerrainCapsCache& ccache = cache;
        const size_t before = ccache.entry_count();
        for (i32 z = 0; z < 40; z += 3) {
            for (i32 x = 0; x < 40; x += 3) {
                CHECK(ccache.lookup(uncached_fp, terrain, x, z) ==
                      map_caps(uncached_fp, terrain, x, z));
            }
        }
        CHECK(ccache.entry_count() == before);
    }
}

TEST_CASE("Parallel intra-army PathQueue::work matches forced-serial bit-for-bit across tight "
          "budgets and multi-tick resumes",
          "[path_search]") {
    const auto build_world = [] {
        World w;
        w.grid.fill(oc::kLand, {90, 0, 92, 110}, true);
        w.grid.fill(oc::kLand, {90, 116, 92, static_cast<i32>(kMap)}, true);
        w.grid.fill(oc::kLand, {170, 30, 172, 220}, true);
        w.make_tables();
        while (!w.tables->done()) w.tables->update_background(100000, nullptr);
        return w;
    };

    World w_par = build_world();
    World w_ser = build_world();
    PathQueue q_par;
    PathQueue q_ser;

    struct Spec {
        i32 cls;
        Cell from;
        Cell to;
        i32 pathcap;
    };
    const std::array<Spec, 12> specs = {{
        {0, {12, 12}, {235, 220}, 100000},
        {1, {20, 40}, {210, 40}, 100000},
        {0, {30, 60}, {42, 62}, 100000},
        {2, {18, 90}, {220, 90}, 100000}, // too wide for 6-cell? 5x5 fits 6-cell gap
        {1, {15, 200}, {230, 20}, 100000},
        {0, {25, 130}, {240, 180}, 30}, // tight pathcap
        {0, {10, 180}, {200, 15}, 100000},
        {1, {40, 20}, {195, 210}, 100000},
        {0, {50, 100}, {140, 120}, 100000},
        {2, {25, 160}, {180, 10}, 100000},
        {0, {60, 40}, {220, 200}, 100000},
        {1, {35, 220}, {215, 200}, 100000},
    }};

    std::array<PathFinder, 12> f_par;
    std::array<PathFinder, 12> f_ser;
    for (size_t i = 0; i < specs.size(); ++i) {
        w_par.aim(f_par[i], specs[i].cls, specs[i].from, specs[i].to, SearchType::None,
                  specs[i].pathcap);
        w_ser.aim(f_ser[i], specs[i].cls, specs[i].from, specs[i].to, SearchType::None,
                  specs[i].pathcap);
        q_par.queue(f_par[i]);
        q_ser.queue(f_ser[i]);
    }

    const auto q_fp = [](const PathQueue& q) {
        osc::sim::Fnv h;
        q.fingerprint(h);
        return h.h;
    };

    const auto q_idle = [](const PathQueue& q) {
        return q.pending().empty() && q.search().traveler() == nullptr;
    };

    const std::array<i32, 10> budgets = {45, 90, 180, 70, 320, 110, 500, 200, 800, 50000};
    for (size_t tick = 0; tick < 200 && (!q_idle(q_par) || !q_idle(q_ser)); ++tick) {
        const i32 slice = budgets[tick < budgets.size() ? tick : budgets.size() - 1];
        i32 b_par = slice;
        i32 b_ser = slice;
        q_par.work(*w_par.tables, b_par, &osc::WorkerPool::instance());
        q_ser.work(*w_ser.tables, b_ser, nullptr);
        INFO("tick " << tick << " slice " << slice);
        REQUIRE(b_par == b_ser);
        REQUIRE(q_fp(q_par) == q_fp(q_ser));
        REQUIRE(q_par.searches_done() == q_ser.searches_done());
        REQUIRE(q_par.expansions_done() == q_ser.expansions_done());
        REQUIRE(q_par.search().nodes().size() == q_ser.search().nodes().size());
    }

    REQUIRE(q_idle(q_par));
    REQUIRE(q_idle(q_ser));
    for (size_t i = 0; i < specs.size(); ++i) {
        INFO("search " << i);
        REQUIRE(f_par[i].has_result());
        REQUIRE(f_ser[i].has_result());
        CHECK(f_par[i].reached() == f_ser[i].reached());
        CHECK(f_par[i].path() == f_ser[i].path());
    }
}

TEST_CASE("CrossArmyPathSpeculator matches forced-serial bit-for-bit across hits, in-flight "
          "resumes, cancellations, and occupancy invalidation",
          "[path_search]") {
    using osc::sim::path::CrossArmyPathSpeculator;

    const auto build_world = [] {
        World w;
        w.grid.fill(oc::kLand, {110, 0, 112, 120}, true);
        w.grid.fill(oc::kLand, {110, 128, 112, static_cast<i32>(kMap)}, true);
        w.make_tables();
        while (!w.tables->done()) w.tables->update_background(100000, nullptr);
        return w;
    };

    World w_spec = build_world();
    World w_ser = build_world();
    std::array<PathQueue, 4> q_spec;
    std::array<PathQueue, 4> q_ser;

    std::array<PathFinder, 8> f_spec;
    std::array<PathFinder, 8> f_ser;
    const std::array<std::pair<Cell, Cell>, 8> routes = {{
        {{12, 12}, {235, 225}},  // army 0 head (started in-flight)
        {{20, 220}, {210, 30}},  // army 0 tail added after speculate()
        {{15, 40}, {225, 190}},  // army 1 head (hit)
        {{30, 80}, {200, 80}},   // army 2 head (cancelled before commit -> miss)
        {{35, 100}, {190, 180}}, // army 2 replacement
        {{18, 170}, {230, 45}},  // army 3 head (hit)
        {{25, 60}, {195, 210}},  // round 2 army 0 (hit)
        {{40, 190}, {215, 25}},  // round 2 army 1 (occupancy stamp invalidated -> miss)
    }};
    for (size_t i = 0; i < routes.size(); ++i) {
        const i32 cls = static_cast<i32>(i % 2);
        w_spec.aim(f_spec[i], cls, routes[i].first, routes[i].second);
        w_ser.aim(f_ser[i], cls, routes[i].first, routes[i].second);
    }

    q_spec[0].queue(f_spec[0]);
    q_ser[0].queue(f_ser[0]);
    // Put army 0's head search in flight with a small budget.
    {
        i32 b0 = 18;
        i32 b1 = 18;
        q_spec[0].work(*w_spec.tables, b0, nullptr);
        q_ser[0].work(*w_ser.tables, b1, nullptr);
        REQUIRE(q_spec[0].search().traveler() == &f_spec[0]);
        REQUIRE(q_ser[0].search().traveler() == &f_ser[0]);
    }
    q_spec[1].queue(f_spec[2]);
    q_ser[1].queue(f_ser[2]);
    q_spec[2].queue(f_spec[3]);
    q_spec[2].queue(f_spec[4]);
    q_ser[2].queue(f_ser[3]);
    q_ser[2].queue(f_ser[4]);
    q_spec[3].queue(f_spec[5]);
    q_ser[3].queue(f_ser[5]);

    const auto q_fp = [](const PathQueue& q) {
        osc::sim::Fnv h;
        q.fingerprint(h);
        return h.h;
    };

    CrossArmyPathSpeculator spec;
    const std::array<CrossArmyPathSpeculator::Request, 4> req1 = {{
        {&q_spec[0], 5000},
        {&q_spec[1], 5000},
        {&q_spec[2], 5000},
        {&q_spec[3], 5000},
    }};
    spec.speculate(*w_spec.tables, w_spec.grid, req1, &osc::WorkerPool::instance());

    // Mutate army 0's tail after speculation: in-flight head must still hit and then drain tail.
    q_spec[0].queue(f_spec[1]);
    q_ser[0].queue(f_ser[1]);
    // Cancel army 2's speculated head before its turn: must miss cleanly and run f[4].
    q_spec[2].cancel(f_spec[3]);
    q_ser[2].cancel(f_ser[3]);

    for (size_t a = 0; a < 4; ++a) {
        i32 b_spec = 5000;
        i32 b_ser = 5000;
        spec.commit_or_work(a, q_spec[a], *w_spec.tables, w_spec.grid, b_spec,
                            &osc::WorkerPool::instance());
        q_ser[a].work(*w_ser.tables, b_ser, nullptr);
        INFO("round 1 army " << a);
        REQUIRE(b_spec == b_ser);
        REQUIRE(q_fp(q_spec[a]) == q_fp(q_ser[a]));
        REQUIRE(q_spec[a].searches_done() == q_ser[a].searches_done());
        REQUIRE(q_spec[a].expansions_done() == q_ser[a].expansions_done());
    }
    CHECK(spec.hits() == 3);
    CHECK(spec.misses() == 1);

    // Round 2: occupancy stamp invalidation between army 0 and army 1.
    q_spec[0].queue(f_spec[6]);
    q_ser[0].queue(f_ser[6]);
    q_spec[1].queue(f_spec[7]);
    q_ser[1].queue(f_ser[7]);
    const std::array<CrossArmyPathSpeculator::Request, 2> req2 = {{
        {&q_spec[0], 5000},
        {&q_spec[1], 5000},
    }};
    spec.speculate(*w_spec.tables, w_spec.grid, req2, &osc::WorkerPool::instance());

    i32 b0_spec = 5000, b0_ser = 5000;
    spec.commit_or_work(0, q_spec[0], *w_spec.tables, w_spec.grid, b0_spec,
                        &osc::WorkerPool::instance());
    q_ser[0].work(*w_ser.tables, b0_ser, nullptr);
    REQUIRE(b0_spec == b0_ser);
    REQUIRE(q_fp(q_spec[0]) == q_fp(q_ser[0]));

    // Mutate occupancy before army 1 commits -> stamp mismatch -> miss + bit-exact fallback.
    w_spec.grid.fill(oc::kLand, {140, 100, 144, 140}, true);
    w_ser.grid.fill(oc::kLand, {140, 100, 144, 140}, true);
    i32 b1_spec = 5000, b1_ser = 5000;
    spec.commit_or_work(1, q_spec[1], *w_spec.tables, w_spec.grid, b1_spec,
                        &osc::WorkerPool::instance());
    q_ser[1].work(*w_ser.tables, b1_ser, nullptr);
    REQUIRE(b1_spec == b1_ser);
    REQUIRE(q_fp(q_spec[1]) == q_fp(q_ser[1]));
    CHECK(spec.hits() == 4);
    CHECK(spec.misses() == 2);

    for (size_t i = 0; i < routes.size(); ++i) {
        if (i == 3) continue; // cancelled
        INFO("route " << i);
        REQUIRE(f_spec[i].has_result());
        REQUIRE(f_ser[i].has_result());
        CHECK(f_spec[i].reached() == f_ser[i].reached());
        CHECK(f_spec[i].path() == f_ser[i].path());
    }
}

TEST_CASE("CrossArmyPathSpeculator runs ahead over a map still being rebuilt, chaining an army's "
          "searches, and matches forced-serial",
          "[path_search]") {
    using osc::sim::path::CrossArmyPathSpeculator;

    // A map with every cluster built, then one wall changed: its clusters are dirty again, and
    // no background work comes round, so the map is never done.
    const auto build_world = [] {
        World w;
        w.grid.fill(oc::kLand, {110, 0, 112, 120}, true);
        w.make_tables();
        while (!w.tables->done()) w.tables->update_background(100000, nullptr);
        w.grid.fill(oc::kLand, {150, 90, 152, 170}, true);
        w.tables->dirty({150, 90, 152, 170});
        return w;
    };
    World w_spec = build_world();
    World w_ser = build_world();
    REQUIRE(!w_spec.tables->done());

    // Army 0's two short searches stay clear of the dirty clusters; army 1's crosses them.
    const std::array<std::pair<Cell, Cell>, 3> routes = {{
        {{12, 12}, {60, 70}},
        {{20, 40}, {80, 20}},
        {{120, 130}, {200, 130}},
    }};
    std::array<PathFinder, 3> f_spec;
    std::array<PathFinder, 3> f_ser;
    std::array<PathQueue, 2> q_spec;
    std::array<PathQueue, 2> q_ser;
    for (size_t i = 0; i < routes.size(); ++i) {
        w_spec.aim(f_spec[i], 0, routes[i].first, routes[i].second);
        w_ser.aim(f_ser[i], 0, routes[i].first, routes[i].second);
        q_spec[i / 2].queue(f_spec[i]);
        q_ser[i / 2].queue(f_ser[i]);
    }

    CrossArmyPathSpeculator spec;
    // Small budgets, so searches also stop and go on across ticks.
    for (int tick = 0; tick < 200; ++tick) {
        constexpr i32 kBudget = 60;
        const std::array<CrossArmyPathSpeculator::Request, 2> req = {{
            {&q_spec[0], kBudget},
            {&q_spec[1], kBudget},
        }};
        spec.speculate(*w_spec.tables, w_spec.grid, req, &osc::WorkerPool::instance());
        for (size_t a = 0; a < 2; ++a) {
            i32 b_spec = kBudget;
            i32 b_ser = kBudget;
            spec.commit_or_work(a, q_spec[a], *w_spec.tables, w_spec.grid, b_spec,
                                &osc::WorkerPool::instance());
            q_ser[a].work(*w_ser.tables, b_ser, nullptr);
            INFO("tick " << tick << " army " << a);
            REQUIRE(b_spec == b_ser);
            osc::sim::Fnv h_spec;
            osc::sim::Fnv h_ser;
            q_spec[a].fingerprint(h_spec);
            q_ser[a].fingerprint(h_ser);
            w_spec.tables->fingerprint(h_spec);
            w_ser.tables->fingerprint(h_ser);
            REQUIRE(h_spec.h == h_ser.h);
            REQUIRE(q_spec[a].expansions_done() == q_ser[a].expansions_done());
        }
    }
    CHECK(spec.hits() > 0);
    CHECK(spec.misses() == 0);
    for (size_t i = 0; i < routes.size(); ++i) {
        INFO("route " << i);
        REQUIRE(f_spec[i].has_result());
        REQUIRE(f_ser[i].has_result());
        CHECK(f_spec[i].path() == f_ser[i].path());
    }
}

TEST_CASE("Separable 1D TerrainCapsCache::fill_rect and footprint_fits_at match map_caps across "
          "non-multiple-of-64 widths and wide footprints",
          "[path_search]") {
    using osc::blueprints::Footprint;
    using osc::sim::footprint_fits;
    using osc::sim::footprint_rect;
    using osc::sim::map_caps;
    using osc::sim::OccupancyGrid;
    using osc::sim::TerrainCapsCache;

    const auto make_fp = [](u8 sx, u8 sz, u8 caps, f32 min_wd, f32 max_wd, f32 max_slope) {
        Footprint fp;
        fp.size_x = sx;
        fp.size_z = sz;
        fp.caps = caps;
        fp.min_water_depth = min_wd;
        fp.max_water_depth = max_wd;
        fp.max_slope = max_slope;
        return fp;
    };

    const std::array<Footprint, 5> fps = {
        make_fp(2, 2, oc::kLand, 0.0f, 0.05f, 0.75f),
        make_fp(4, 4, oc::kLand, 0.0f, 0.1f, 0.6f),
        make_fp(5, 5, oc::kLand | oc::kSeabed, 0.0f, 100.0f, 0.75f),
        make_fp(2, 5, oc::kLand | oc::kWater, 0.25f, 1.5f, 0.5f),
        make_fp(6, 3, oc::kWater, 1.0f, 100.0f, 0.0f),
    };

    for (const u32 mw : {17u, 63u, 65u, 130u}) {
        const u32 mh = (mw == 130u) ? 130u : 35u;
        for (const f32 scale : {1.0f / 128.0f, 1.0f / 100.0f}) {
            INFO("mw=" << mw << " mh=" << mh << " scale=" << scale);
            std::vector<osc::u16> heights(static_cast<size_t>(mw + 1) * (mh + 1), 0);
            for (u32 z = 0; z <= mh; ++z) {
                for (u32 x = 0; x <= mw; ++x) {
                    u32 raw = 1400;
                    if (x < mw / 3) raw = 700 + x * 18;
                    else if ((x + z) % 7 == 0) raw = 1520;
                    heights[static_cast<size_t>(z) * (mw + 1) + x] = static_cast<osc::u16>(raw);
                }
            }
            osc::map::Terrain terrain(osc::map::Heightmap(mw, mh, scale, std::move(heights)), 9.5f,
                                      true);
            std::vector<u8> types(static_cast<size_t>(mw) * mh, 1);
            // Put blocking cells along interior, right border, and bottom border.
            types[static_cast<size_t>(mh / 2) * mw + (mw / 2)] = 7;
            types[static_cast<size_t>(mh - 1) * mw + (mw - 1)] = 7;
            types[static_cast<size_t>(2) * mw + (mw - 1)] = 7;
            terrain.set_terrain_types(std::move(types));
            std::array<bool, 256> blocking{};
            blocking[7] = true;
            terrain.set_blocking_types(blocking);

            OccupancyGrid grid(mw, mh);
            grid.fill(oc::kLand, {4, 4, 7, 7}, true);
            grid.fill(oc::kWater, {2, 2, 5, 5}, true);

            TerrainCapsCache cache;
            for (const Footprint& fp : fps) {
                cache.prewarm(fp, terrain, &osc::WorkerPool::instance());
            }
            const auto check_all = [&] {
                for (const Footprint& fp : fps) {
                    for (i32 z = 0; z < static_cast<i32>(mh); ++z) {
                        for (i32 x = 0; x < static_cast<i32>(mw); ++x) {
                            REQUIRE(cache.lookup(fp, terrain, x, z) == map_caps(fp, terrain, x, z));
                        }
                    }
                    const u32 mid_x = mw / 2;
                    const u32 mid_z = mh / 2;
                    const f32 wx = static_cast<f32>(mid_x) + 0.5f;
                    const f32 wz = static_cast<f32>(mid_z) + 0.5f;
                    const auto r = footprint_rect(fp, wx, wz);
                    REQUIRE(cache.footprint_fits_at(fp, terrain, grid, wx, wz) ==
                            footprint_fits(fp, terrain, grid, r.x0, r.z0));
                }
            };
            check_all();
            terrain.flatten(std::min<u32>(6, mw - 2), std::min<u32>(6, mh - 2), 4, 4, 12.0f);
            cache.sync(terrain, &osc::WorkerPool::instance());
            check_all();
        }
    }
}

TEST_CASE("Blocker-aware CrossArmyPathSpeculator commits disjoint searches bit-exact and misses "
          "cleanly on overlapping or overflowed mutations",
          "[path_search]") {
    using osc::sim::path::CrossArmyPathSpeculator;

    const auto build_world = [] {
        World w;
        w.make_tables();
        while (!w.tables->done()) w.tables->update_background(100000, nullptr);
        return w;
    };

    World w_spec = build_world();
    World w_ser = build_world();
    MockBlockers blockers_spec;
    MockBlockers blockers_ser;
    // Initial mobile obstacle near army 0's start (cell 20,20) so blocker-aware searches detour.
    blockers_spec.blocked_rects.push_back({24, 18, 26, 23});
    blockers_ser.blocked_rects.push_back({24, 18, 26, 23});

    std::array<PathQueue, 4> q_spec;
    std::array<PathQueue, 4> q_ser;
    std::array<PathFinder, 4> f_spec;
    std::array<PathFinder, 4> f_ser;

    const auto setup = [&](size_t i, SearchType type, Cell from, Cell to) {
        const auto aim_one = [&](World& w, MockBlockers& b, PathFinder& pf) {
            PathWorld pw = w.world();
            pw.blockers = &b;
            pw.owner = osc::sim::EntityId::of(static_cast<u32>(100 + i), 1);
            pf.set_unit(w.classes[0], 0, false);
            pf.set_goal({{to.x, to.z, to.x + 1, to.z + 1}, {}});
            pf.prepare(pw, type, from, static_cast<f32>(from.x) + 0.5f,
                       static_cast<f32>(from.z) + 0.5f);
        };
        aim_one(w_spec, blockers_spec, f_spec[i]);
        aim_one(w_ser, blockers_ser, f_ser[i]);
        q_spec[i].queue(f_spec[i]);
        q_ser[i].queue(f_ser[i]);
    };

    // 4 spatially separated armies: 0/1/2 blocker-using Repath, 3 blocker-free None.
    setup(0, SearchType::Repath, {20, 20}, {34, 20});   // untouched -> HIT
    setup(1, SearchType::Repath, {20, 180}, {34, 180}); // disjoint rect logged -> HIT
    setup(2, SearchType::Repath, {180, 20}, {194, 20}); // overlapping blocker added -> MISS
    setup(3, SearchType::None, {180, 180}, {210, 210}); // blocker-free survives overflow -> HIT

    CrossArmyPathSpeculator spec;
    const std::array<CrossArmyPathSpeculator::Request, 4> reqs = {{
        {&q_spec[0], 5000},
        {&q_spec[1], 5000},
        {&q_spec[2], 5000},
        {&q_spec[3], 5000},
    }};
    spec.speculate(*w_spec.tables, w_spec.grid, reqs, &osc::WorkerPool::instance(),
                   /*allow_blockers=*/true);

    // Commit army 0 (untouched -> HIT).
    {
        i32 bs = 5000, bq = 5000;
        spec.commit_or_work(0, q_spec[0], *w_spec.tables, w_spec.grid, bs,
                            &osc::WorkerPool::instance());
        q_ser[0].work(*w_ser.tables, bq, nullptr);
        CHECK(bs == bq);
        CHECK(f_spec[0].path() == f_ser[0].path());
        CHECK(spec.hits() == 1);
    }

    // Mutate blocker far from army 1 (x=185, z=20 — right on army 2's path!) and log its rect.
    blockers_spec.blocked_rects.push_back({185, 18, 187, 23});
    blockers_ser.blocked_rects.push_back({185, 18, 187, 23});
    spec.note_blocker_rect(185.0f, 18.0f, 187.0f, 23.0f);

    // Army 1 is at z=180 (disjoint from [185..187]x[18..23]) -> MUST HIT!
    {
        i32 bs = 5000, bq = 5000;
        spec.commit_or_work(1, q_spec[1], *w_spec.tables, w_spec.grid, bs,
                            &osc::WorkerPool::instance());
        q_ser[1].work(*w_ser.tables, bq, nullptr);
        CHECK(bs == bq);
        CHECK(f_spec[1].path() == f_ser[1].path());
        CHECK(spec.hits() == 2);
    }

    // Army 2 overlaps [185..187]x[18..23] -> MUST MISS and re-run with new blocker!
    {
        i32 bs = 5000, bq = 5000;
        spec.commit_or_work(2, q_spec[2], *w_spec.tables, w_spec.grid, bs,
                            &osc::WorkerPool::instance());
        q_ser[2].work(*w_ser.tables, bq, nullptr);
        CHECK(bs == bq);
        CHECK(f_spec[2].path() == f_ser[2].path());
        CHECK(spec.misses() == 1);
    }

    // Global blocker invalidation must NOT invalidate blocker-free army 3 (SearchType::None)!
    spec.invalidate_blockers();
    {
        i32 bs = 5000, bq = 5000;
        spec.commit_or_work(3, q_spec[3], *w_spec.tables, w_spec.grid, bs,
                            &osc::WorkerPool::instance());
        q_ser[3].work(*w_ser.tables, bq, nullptr);
        CHECK(bs == bq);
        CHECK(f_spec[3].path() == f_ser[3].path());
        CHECK(spec.hits() == 3);
        CHECK(spec.misses() == 1);
    }
}

TEST_CASE("CrossArmyPathSpeculator counts the searches it ran ahead and those taken",
          "[path_search]") {
    using osc::sim::path::CrossArmyPathSpeculator;

    World w;
    w.make_tables();
    while (!w.tables->done()) {
        w.tables->update_background(100000, nullptr);
    }

    std::array<PathFinder, 4> f;
    std::array<PathQueue, 2> q;
    for (size_t i = 0; i < f.size(); ++i) {
        const i32 z = 20 + static_cast<i32>(i) * 40;
        w.aim(f[i], 0, {20, static_cast<i16>(z)}, {60, static_cast<i16>(z)});
        q[i / 2].queue(f[i]);
    }

    CrossArmyPathSpeculator spec;
    const std::array<CrossArmyPathSpeculator::Request, 2> req = {{{&q[0], 5000}, {&q[1], 5000}}};
    spec.speculate(*w.tables, w.grid, req, &osc::WorkerPool::instance());
    if (!spec.active()) {
        SKIP("one core: nothing runs ahead");
    }
    CHECK(spec.speculated() == 4);
    CHECK(spec.hits() == 0);

    q[1].cancel(f[2]);
    for (size_t a = 0; a < q.size(); ++a) {
        i32 budget = 5000;
        spec.commit_or_work(a, q[a], *w.tables, w.grid, budget, &osc::WorkerPool::instance());
    }
    CHECK(spec.speculated() == 4);
    CHECK(spec.hits() == 2);
    CHECK(spec.misses() == 1);
}

TEST_CASE("Blocker-aware CrossArmyPathSpeculator keeps a distant search through any number of "
          "mutations, and still refuses one that a mutation reaches",
          "[path_search]") {
    using osc::sim::path::CrossArmyPathSpeculator;

    World w_spec;
    World w_ser;
    for (World* w : {&w_spec, &w_ser}) {
        w->make_tables();
        while (!w->tables->done()) {
            w->tables->update_background(100000, nullptr);
        }
    }
    MockBlockers blockers_spec;
    MockBlockers blockers_ser;
    std::array<PathQueue, 3> q_spec;
    std::array<PathQueue, 3> q_ser;
    std::array<PathFinder, 3> f_spec;
    std::array<PathFinder, 3> f_ser;
    const std::array<std::pair<Cell, Cell>, 3> routes = {{
        {{20, 20}, {34, 20}},
        {{20, 180}, {34, 180}},
        {{180, 180}, {194, 180}},
    }};
    for (size_t i = 0; i < routes.size(); ++i) {
        const auto aim = [&](World& w, MockBlockers& b, PathFinder& f) {
            PathWorld pw = w.world();
            pw.blockers = &b;
            pw.owner = osc::sim::EntityId::of(static_cast<u32>(100 + i), 1);
            const Cell from = routes[i].first;
            const Cell to = routes[i].second;
            f.set_unit(w.classes[0], 0, false);
            f.set_goal({{to.x, to.z, to.x + 1, to.z + 1}, {}});
            f.prepare(pw, SearchType::Repath, from, static_cast<f32>(from.x) + 0.5f,
                      static_cast<f32>(from.z) + 0.5f);
        };
        aim(w_spec, blockers_spec, f_spec[i]);
        aim(w_ser, blockers_ser, f_ser[i]);
        q_spec[i].queue(f_spec[i]);
        q_ser[i].queue(f_ser[i]);
    }

    CrossArmyPathSpeculator spec;
    const std::array<CrossArmyPathSpeculator::Request, 3> reqs = {
        {{&q_spec[0], 5000}, {&q_spec[1], 5000}, {&q_spec[2], 5000}}};
    spec.speculate(*w_spec.tables, w_spec.grid, reqs, &osc::WorkerPool::instance(),
                   /*allow_blockers=*/true);
    if (!spec.active()) {
        SKIP("one core: nothing runs ahead");
    }
    const auto commit = [&](size_t a) {
        i32 b_spec = 5000;
        i32 b_ser = 5000;
        spec.commit_or_work(a, q_spec[a], *w_spec.tables, w_spec.grid, b_spec,
                            &osc::WorkerPool::instance());
        q_ser[a].work(*w_ser.tables, b_ser, nullptr);
        CHECK(b_spec == b_ser);
        CHECK(f_spec[a].path() == f_ser[a].path());
    };

    for (int i = 0; i < 200; ++i) {
        const f32 x = static_cast<f32>(100 + i % 50);
        spec.note_blocker_rect(x, 20.0f, x + 2.0f, 23.0f);
    }
    commit(1);
    CHECK(spec.hits() == 1);
    CHECK(spec.misses() == 0);

    blockers_spec.blocked_rects.push_back({186, 178, 188, 183});
    blockers_ser.blocked_rects.push_back({186, 178, 188, 183});
    spec.note_blocker_rect(186.0f, 178.0f, 188.0f, 183.0f);
    commit(2);
    CHECK(spec.hits() == 1);
    CHECK(spec.misses() == 1);

    spec.note_blocker_rect(-1.0e30f, -50.0f, -10.0f, -40.0f);
    spec.note_blocker_rect(5000.0f, 5000.0f, 1.0e30f, 1.0e30f);
    commit(0);
    CHECK(spec.hits() == 2);
}

TEST_CASE("CrossArmyPathSpeculator matches forced-serial after clusters go dirty under something "
          "that blocks no ground",
          "[path_search]") {
    using osc::sim::path::CrossArmyPathSpeculator;

    const auto build_world = [] {
        World w;
        w.make_tables();
        while (!w.tables->done()) {
            w.tables->update_background(100000, nullptr);
        }
        return w;
    };
    World w_spec = build_world();
    World w_ser = build_world();
    const std::array<std::pair<Cell, Cell>, 2> routes = {{
        {{12, 12}, {60, 70}},
        {{20, 130}, {230, 130}},
    }};
    std::array<PathFinder, 2> f_spec;
    std::array<PathFinder, 2> f_ser;
    std::array<PathQueue, 2> q_spec;
    std::array<PathQueue, 2> q_ser;
    for (size_t i = 0; i < routes.size(); ++i) {
        w_spec.aim(f_spec[i], 0, routes[i].first, routes[i].second);
        w_ser.aim(f_ser[i], 0, routes[i].first, routes[i].second);
        q_spec[i].queue(f_spec[i]);
        q_ser[i].queue(f_ser[i]);
    }

    constexpr i32 kBudget = 5000;
    CrossArmyPathSpeculator spec;
    const std::array<CrossArmyPathSpeculator::Request, 2> req = {{
        {&q_spec[0], kBudget},
        {&q_spec[1], kBudget},
    }};
    spec.speculate(*w_spec.tables, w_spec.grid, req, &osc::WorkerPool::instance());
    for (size_t a = 0; a < 2; ++a) {
        if (a == 1) {
            // A tree's blueprint has OccupancyCaps 0: it takes its cells and closes none.
            const OccupancyRect tree{120, 130, 121, 131};
            for (World* w : {&w_spec, &w_ser}) {
                w->grid.fill(0, tree, true);
                w->tables->dirty(tree);
            }
        }
        i32 b_spec = kBudget;
        i32 b_ser = kBudget;
        spec.commit_or_work(a, q_spec[a], *w_spec.tables, w_spec.grid, b_spec,
                            &osc::WorkerPool::instance());
        q_ser[a].work(*w_ser.tables, b_ser, nullptr);
        INFO("army " << a);
        CHECK(b_spec == b_ser);
        osc::sim::Fnv h_spec;
        osc::sim::Fnv h_ser;
        w_spec.tables->fingerprint(h_spec);
        w_ser.tables->fingerprint(h_ser);
        CHECK(h_spec.h == h_ser.h);
        REQUIRE(f_spec[a].has_result());
        CHECK(f_spec[a].path() == f_ser[a].path());
        CHECK(spec.hits() == 1);
    }
}
