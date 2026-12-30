// Following a path (roadmap item 4c-2b): Moho's grid line walk and
// footprint sweeps (faf-re COGrid.cpp, CAiPathNavigator.cpp), and its path
// navigator driving a stand-in unit from its army's queue to a goal.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/footprint.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/fnv.hpp"
#include "sim/occupancy.hpp"
#include "sim/path_navigator.hpp"
#include "sim/path_search.hpp"
#include "sim/path_tables.hpp"
#include "sim/path_walk.hpp"
#include "support/tick_until.hpp"

#include <array>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <vector>

using osc::f32;
using osc::i32;
using osc::u32;
using osc::u8;
using osc::blueprints::NamedFootprint;
using osc::sim::EntityId;
using osc::sim::OccupancyGrid;
using osc::sim::PathTables;
using osc::sim::path::Cell;
using osc::sim::path::GridLine;
using osc::sim::path::NavUnit;
using osc::sim::path::PathNavigator;
using osc::sim::path::PathQueue;
using osc::sim::path::PathWorld;
using osc::test::tick_until;
namespace oc = osc::blueprints::occupancy;
namespace path = osc::sim::path;
using State = PathNavigator::State;

namespace {

constexpr u32 kMap = 128;

/// Mobile units as a test says: each question answered by its flag.
struct FakeBlockers final : path::MobileBlockers {
    bool cell = false;
    bool at = false;
    bool swept = false;
    mutable int at_asked = 0;
    bool unit_blocked(EntityId /*unit*/, Cell /*cell*/, i32 /*mode*/) const override {
        return cell;
    }
    bool unit_blocked_at(EntityId /*unit*/, f32 /*x*/, f32 /*z*/, i32 /*mode*/) const override {
        ++at_asked;
        return at;
    }
    /// (Only a long way: the unit's own cell stays clear.)
    bool swept_blocked(EntityId /*unit*/, const path::WorldPoint& from, const path::WorldPoint& to,
                       i32 /*mode*/) const override {
        return swept && std::hypot(to.x - from.x, to.z - from.z) > 2.0f;
    }
};

std::unique_ptr<osc::map::Terrain> flat_terrain(u32 size) {
    std::vector<osc::u16> heights(static_cast<size_t>(size + 1) * (size + 1), 1280);
    osc::map::Heightmap hm(size, size, 1.0f / 128.0f, std::move(heights));
    return std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false);
}

/// A lake 5 deep over vertices [60, 110] each way.
std::unique_ptr<osc::map::Terrain> lake_terrain(u32 size) {
    std::vector<osc::u16> heights(static_cast<size_t>(size + 1) * (size + 1), 1280);
    for (u32 z = 60; z <= 110; ++z) {
        for (u32 x = 60; x <= 110; ++x) {
            heights[static_cast<size_t>(z) * (size + 1) + x] = 0;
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

std::vector<Cell> walk(GridLine line) {
    std::vector<Cell> cells;
    for (int i = 0; i < 64; ++i) {
        cells.push_back(line.cell());
        line.advance();
        if (line.beyond_end()) break;
    }
    return cells;
}

/// A stand-in unit on a 128 x 128 map, following its navigator's target at
/// `speed` a tick, its army's queue served first each tick.
struct Walk {
    std::unique_ptr<osc::map::Terrain> terrain = flat_terrain(kMap);
    OccupancyGrid grid{kMap, kMap};
    std::vector<NamedFootprint> classes{land_class(1), land_class(3)};
    std::unique_ptr<PathTables> tables;
    PathQueue queue;
    PathNavigator nav;
    f32 x = 0;
    f32 z = 0;
    i32 cls = 0;
    u32 layer = 1;
    /// A submarine's motion type: it asks the way on as it changes layer.
    bool surfacing_sub = false;
    bool frozen = false;
    /// Steered at a cell its footprint can't take (the move refused, as
    /// Moho's unit motion refuses it).
    bool bumped = false;
    int ticks = 0;
    bool moved = false;
    const path::MobileBlockers* blockers = nullptr;
    /// SetNavigatorPersonalPosMaxDistance's cells (Moho's 50)
    f32 personal = 50.0f;
    i32 pathcap = 100000;

    PathWorld world() const {
        PathWorld w{terrain.get(),
                    &grid,
                    {0, 0, static_cast<i32>(kMap), static_cast<i32>(kMap)},
                    false,
                    pathcap};
        w.blockers = blockers;
        w.owner = EntityId::of(1, 1);
        w.personal_pos_max_distance = personal;
        return w;
    }
    void start(i32 c, f32 sx, f32 sz, Cell goal) {
        tables = std::make_unique<PathTables>(classes, *terrain, grid);
        cls = c;
        x = sx;
        z = sz;
        nav.set_unit(classes[static_cast<size_t>(c)], c, false);
        nav.set_goal({{goal.x, goal.z, goal.x + 1, goal.z + 1}, {}}, x, z);
    }
    /// One tick; false once the navigator is done.
    bool step(f32 speed = 1.0f) {
        ++ticks;
        i32 budget = 2500;
        queue.work(*tables, budget);
        const f32 px = x;
        const f32 pz = z;
        NavUnit unit;
        unit.x = x;
        unit.z = z;
        unit.moved = moved;
        unit.layer = layer;
        unit.tick = static_cast<u32>(ticks);
        unit.probe_bucket = 0;
        unit.max_speed = speed * 10.0f; // a tick is a tenth of a second
        unit.surfacing_sub = surfacing_sub;
        nav.update(unit, world(), queue);
        if (nav.state() == State::Idle || nav.state() == State::Failed) return false;
        if (!frozen) {
            const f32 dx = nav.target_x() - x;
            const f32 dz = nav.target_z() - z;
            const f32 d = std::sqrt(dx * dx + dz * dz);
            if (d > 0) {
                const f32 s = std::min(speed, d) / d;
                const NamedFootprint& fp = classes[static_cast<size_t>(cls)];
                const auto at = osc::sim::footprint_rect(fp, x + dx * s, z + dz * s);
                if (osc::sim::footprint_fits(fp, *terrain, grid, at.x0, at.z0) != 0) {
                    x += dx * s;
                    z += dz * s;
                } else {
                    // Refused, it settles and its steering asks for the way.
                    bumped = true;
                    nav.request_repath();
                }
            }
        }
        moved = x != px || z != pz;
        return true;
    }
    int run(int limit = 2000) {
        while (ticks < limit && step()) {}
        return ticks;
    }
};

} // namespace

TEST_CASE("Moho's grid line walks the cells a segment crosses, in order, either way",
          "[path_navigator]") {
    CHECK(walk(GridLine(1, 0.5f, 0.5f, 3.5f, 0.5f)) ==
          std::vector<Cell>{{0, 0}, {1, 0}, {2, 0}, {3, 0}});
    CHECK(walk(GridLine(1, 3.5f, 0.5f, 0.5f, 0.5f)) ==
          std::vector<Cell>{{3, 0}, {2, 0}, {1, 0}, {0, 0}});
    // A diagonal steps as a staircase, z first on a tie.
    CHECK(walk(GridLine(1, 0.5f, 0.5f, 2.5f, 2.5f)) ==
          std::vector<Cell>{{0, 0}, {0, 1}, {1, 1}, {1, 2}, {2, 2}});
    // The first cell is a cell even when the segment is a point.
    CHECK(walk(GridLine(1, 5.5f, 7.5f, 5.5f, 7.5f)).front() == Cell{5, 7});
}

TEST_CASE("A footprint sweep refuses a corner cut and a wall across the way", "[path_navigator]") {
    const auto terrain = flat_terrain(64);
    OccupancyGrid grid(64, 64);
    const NamedFootprint one = land_class(1);
    grid.fill(oc::kLand, {11, 10, 12, 11}, true);
    // (10,10) to (11,11) squeezes past (11,10).
    CHECK_FALSE(path::cell_step_clear(one, false, *terrain, grid, {10, 10}, {11, 11}));
    CHECK(path::cell_step_clear(one, false, *terrain, grid, {10, 10}, {9, 11}));
    // A long straight step through a wall, and beside it.
    grid.fill(oc::kLand, {20, 0, 21, 30}, true);
    CHECK_FALSE(path::cell_step_clear(one, false, *terrain, grid, {15, 10}, {25, 10}));
    CHECK(path::cell_step_clear(one, false, *terrain, grid, {15, 40}, {25, 40}));
    // A 3-wide one is caught where a 1-wide one passes.
    const NamedFootprint three = land_class(3);
    CHECK(path::cell_step_clear(one, false, *terrain, grid, {15, 31}, {25, 31}));
    CHECK_FALSE(path::cell_step_clear(three, false, *terrain, grid, {15, 29}, {25, 29}));
}

TEST_CASE("A one-cell footprint's sweep is refused where a corner of its cell is on blocking "
          "ground",
          "[path_navigator]") {
    auto terrain = flat_terrain(64);
    std::vector<u8> types(static_cast<size_t>(64) * 64, 1);
    types[static_cast<size_t>(10) * 64 + 20] = 7;
    std::array<bool, 256> blocking{};
    blocking[7] = true;
    terrain->set_terrain_types(std::move(types));
    terrain->set_blocking_types(blocking);
    const OccupancyGrid grid(64, 64);
    const NamedFootprint one = land_class(1);
    CHECK_FALSE(path::cell_step_clear(one, false, *terrain, grid, {15, 9}, {25, 9}));
    CHECK_FALSE(path::cell_step_clear(one, false, *terrain, grid, {19, 5}, {19, 15}));
    CHECK_FALSE(path::cell_step_clear(one, false, *terrain, grid, {15, 10}, {25, 10}));
    CHECK(path::cell_step_clear(one, false, *terrain, grid, {15, 8}, {25, 8}));
    CHECK(path::cell_step_clear(one, false, *terrain, grid, {15, 11}, {25, 11}));
    CHECK(path::cell_step_clear(one, false, *terrain, grid, {18, 5}, {18, 15}));
    CHECK(path::cell_step_clear(one, false, *terrain, grid, {21, 5}, {21, 15}));
    const NamedFootprint three = land_class(3);
    CHECK_FALSE(path::cell_step_clear(three, false, *terrain, grid, {10, 8}, {30, 8}));
    CHECK(path::cell_step_clear(three, false, *terrain, grid, {10, 6}, {30, 6}));
}

TEST_CASE("A navigator's search for a goal in water its land unit fits nowhere on is capped at "
          "1000 expansions, one for a goal on land at its army's pathcap",
          "[path_navigator]") {
    const bool in_water = GENERATE(false, true);
    Walk w;
    w.terrain = lake_terrain(kMap);
    w.start(0, 20.5f, 20.5f, in_water ? Cell{85, 85} : Cell{20, 100});
    w.step();
    REQUIRE(w.nav.state() == State::Searching);
    CHECK(w.nav.finder().pathcap() == (in_water ? 1000 : 100000));
}

TEST_CASE("A way that stops short of its goal ends on the goal's centre only if the unit could "
          "stand there: in deep water or on a structure it stops on the way's last cell",
          "[path_navigator]") {
    enum class Centre { Water, Structure, Free };
    const Centre centre = GENERATE(Centre::Water, Centre::Structure, Centre::Free);
    Walk w;
    Cell goal{100, 64};
    if (centre == Centre::Water) {
        w.terrain = lake_terrain(kMap);
        goal = {85, 85};
    } else if (centre == Centre::Structure) {
        w.grid.fill(oc::kLand, {94, 58, 107, 71}, true);
    } else {
        w.pathcap = 12;
    }
    w.start(0, 20.5f, 64.5f, goal);
    tick_until([&] { w.step(); }, "it has its way", 50,
               [&] { return w.nav.state() == State::HasPath; });
    REQUIRE(w.nav.goal_problem());
    const Cell last = w.nav.path().back();
    CHECK((last == goal) == (centre == Centre::Free));
    w.run();
    CHECK(w.nav.current() == (centre == Centre::Free ? goal : last));
}

TEST_CASE("A navigator asks its army, then takes its unit to the goal, cutting straight where "
          "its footprint slides",
          "[path_navigator]") {
    Walk w;
    w.start(0, 10.5f, 10.5f, {100, 90});
    CHECK(w.nav.state() == State::Thinking);
    w.step();
    CHECK(w.nav.state() == State::Searching); // asked on its first update
    bool shortcut = false;
    while (w.ticks < 400 && w.step())
        shortcut = shortcut || std::abs(w.nav.target().x - w.nav.current().x) > 1 ||
                   std::abs(w.nav.target().z - w.nav.current().z) > 1;
    CHECK(w.nav.state() == State::Idle);
    CHECK(w.nav.current() == Cell{100, 90});
    CHECK(shortcut);
    CHECK_FALSE(w.bumped);
    CHECK(w.ticks < 200); // about 130 cells at one a tick
}

TEST_CASE("Through a gap in a wall: given a portal across the wall, the unit asks the way "
          "there cell by cell before it reaches the wall",
          "[path_navigator]") {
    // In the original game a Striker sent through a gap never touches the
    // wall's face: with no straight way to the portal it asks for the way at
    // once, not after the wall refuses it (the binary's UpdateCurrentPosition
    // and its look down the way every 7 ticks).
    for (const i32 cls : {0, 1}) {
        INFO("class " << cls);
        Walk w;
        w.grid.fill(oc::kLand, {60, 0, 62, 70}, true);
        w.grid.fill(oc::kLand, {60, 76, 62, static_cast<i32>(kMap)}, true);
        w.start(cls, 30.5f, 20.5f, {100, 20});
        w.run();
        CHECK(w.nav.state() == State::Idle);
        CHECK(w.nav.current() == Cell{100, 20});
        CHECK_FALSE(w.bumped);
        CHECK(w.ticks < 300);
    }
}

TEST_CASE("A unit that can't get there stops short, and one held still gives up after a "
          "second and a half",
          "[path_navigator]") {
    Walk w;
    w.grid.fill(oc::kLand, {80, 80, 96, 82}, true);
    w.grid.fill(oc::kLand, {80, 94, 96, 96}, true);
    w.grid.fill(oc::kLand, {80, 82, 82, 94}, true);
    w.grid.fill(oc::kLand, {94, 82, 96, 94}, true);
    w.start(0, 20.5f, 87.5f, {88, 88});
    w.run();
    CHECK((w.nav.state() == State::Idle || w.nav.state() == State::Failed));
    CHECK(w.ticks < 2000);
    // Beside the walls, outside them: the side nearest the goal (the east,
    // 8 cells off where the west is 9), as the search's fallback finds it.
    const Cell end = w.nav.current();
    CHECK(end.x >= 79);
    CHECK(end.x <= 96);
    CHECK(end.z >= 79);
    CHECK(end.z <= 96);
    CHECK_FALSE((end.x >= 80 && end.x < 96 && end.z >= 80 && end.z < 96));

    Walk held;
    held.start(0, 20.5f, 20.5f, {100, 20});
    held.frozen = true;
    held.run();
    CHECK(held.nav.state() == State::Idle);
    CHECK(held.ticks < 50);
    CHECK(held.nav.current() == Cell{20, 20});
}

TEST_CASE("A submarine on a new layer asks for the way on; the answer goes in front of what "
          "is left. Another unit doesn't ask",
          "[path_navigator]") {
    // The binary asks only of a MotionType RULEUMT_SurfacingSub (0x005B4F88).
    Walk land;
    land.start(0, 10.5f, 10.5f, {100, 10});
    for (int i = 0; i < 20; ++i) land.step();
    REQUIRE(land.nav.state() == State::HasPath);
    land.layer = 8;
    land.step();
    CHECK(land.nav.state() == State::HasPath);

    Walk w;
    w.surfacing_sub = true;
    w.start(0, 10.5f, 10.5f, {100, 10});
    for (int i = 0; i < 20; ++i) w.step();
    REQUIRE(w.nav.state() == State::HasPath);
    const size_t left = w.nav.path().size();
    w.layer = 8; // into the water, say
    w.step();
    CHECK(w.nav.state() == State::Continuing);
    w.step();
    CHECK(w.nav.state() == State::HasPath);
    CHECK(w.nav.path().size() + 2 >= left);
    w.run();
    CHECK(w.nav.current() == Cell{100, 10});
}

TEST_CASE("Strayed from its last cell with a unit standing there, a navigator waits 10 ticks "
          "before it asks the way again",
          "[path_navigator]") {
    // Each run: walk to a cell short of the goal and stop; a refused move
    // there (a repath asked, the way still clear) sets its repath distance
    // to half the way left. Then pushed off further than that, the way
    // swept blocked, it can't go on: count the ticks until it asks again
    // (Continuing), with a unit on the goal or without. Further off than
    // its threshold, it finds the way blocked when it next looks down it,
    // on its turn of the 7 ticks.
    const auto ticks_to_ask = [](bool unit_on_goal, int& at_asked) {
        FakeBlockers fake;
        Walk w;
        w.blockers = &fake;
        w.start(0, 10.5f, 20.5f, {20, 20});
        tick_until([&] { w.step(); }, "the unit walks up to the goal", 400,
                   [&] { return w.x >= 18.5f; });
        w.frozen = true;
        w.x = 18.5f;
        w.step();
        REQUIRE(w.nav.state() == State::HasPath);
        REQUIRE(w.nav.target() == Cell{20, 20});
        w.nav.request_repath();
        w.step();
        REQUIRE(w.nav.state() == State::HasPath);
        w.z += 6.0f;
        fake.swept = true;
        fake.at = unit_on_goal;
        int waited = 0;
        while (waited < 40 && w.nav.state() == State::HasPath) {
            w.step();
            ++waited;
        }
        at_asked = fake.at_asked;
        return waited;
    };
    int asked_blocked = 0;
    int asked_free = 0;
    const int blocked = ticks_to_ask(true, asked_blocked);
    const int free = ticks_to_ask(false, asked_free);
    INFO("blocked " << blocked << " free " << free);
    CHECK(asked_blocked >= 1);
    CHECK(asked_free >= 1);
    CHECK(free >= 1);
    CHECK(free <= 7);
    CHECK(blocked == free + 10);
}

TEST_CASE("A navigator picks its next target only once halfway to the one it has",
          "[path_navigator]") {
    // The binary's UpdateCurrentPosition (0x005B55F7) advances the target when
    // the unit is within its repath threshold, half the way it had when the
    // target was picked; faf-re's text advanced it every tick.
    Walk w;
    w.start(0, 10.5f, 10.5f, {100, 90});
    Cell target = w.nav.target();
    f32 picked_at = 0;
    f32 last_dist = 0;
    int changes = 0;
    while (w.ticks < 400 && w.step()) {
        const Cell now = w.nav.target();
        const Cell at = w.nav.current();
        const auto dist = [](Cell a, Cell b) {
            return std::hypot(static_cast<f32>(a.x - b.x), static_cast<f32>(a.z - b.z));
        };
        if (w.nav.state() != State::HasPath) continue;
        if (now != target) {
            // The old target was given up only once it was half as far as
            // when picked (the first, picked on the unit's own cell, aside).
            if (changes > 0) CHECK(last_dist <= picked_at * 0.5f + 1.5f);
            ++changes;
            target = now;
            picked_at = dist(at, now);
        }
        last_dist = dist(at, target);
    }
    CHECK(w.nav.current() == Cell{100, 90});
    CHECK(changes >= 2);
}

TEST_CASE("A wall put across its way: within 7 ticks it asks the way again, before it gets "
          "there",
          "[path_navigator]") {
    // Once every 7 ticks the binary's navigator looks down the way to its
    // target, as far as four times its top speed in cells: ground it won't
    // fit there and it asks again (0x005B4FB7..0x005B5105, missing from
    // faf-re's text).
    Walk w;
    w.start(0, 10.5f, 64.5f, {110, 64});
    for (int i = 0; i < 15; ++i) w.step();
    REQUIRE(w.nav.state() == State::HasPath);
    REQUIRE(w.x < 40.0f);
    const osc::sim::OccupancyRect wall{60, 30, 62, 100};
    w.grid.fill(oc::kLand, wall, true);
    w.tables->dirty(wall);
    const int put_at = w.ticks;
    int asked_at = -1;
    while (w.ticks < 600 && w.step()) {
        if (asked_at < 0 && w.nav.state() == State::Continuing) asked_at = w.ticks;
    }
    CHECK(asked_at > put_at);
    CHECK(asked_at - put_at <= 7);
    CHECK_FALSE(w.bumped);
    CHECK(w.nav.current() == Cell{110, 64});
}

TEST_CASE("Under FAF's SetNavigatorPersonalPosMaxDistance a navigator picks targets past 50 "
          "cells",
          "[path_navigator]") {
    // Moho's TryAdvanceTargetPoint takes no next target 50 cells or more off;
    // FAF's patched exe makes the 50 a setting, which FAF's simInit puts at
    // 9999 (FA-Binary-Patches PathfindingTweaks)
    for (const f32 personal : {50.0f, 9999.0f}) {
        INFO("distance " << personal);
        Walk w;
        w.personal = personal;
        w.start(0, 5.5f, 5.5f, {120, 120});
        f32 farthest = 0;
        while (w.ticks < 400 && w.step()) {
            if (w.nav.state() != State::HasPath) continue;
            const Cell a = w.nav.current();
            const Cell b = w.nav.target();
            farthest = std::max(
                farthest, std::hypot(static_cast<f32>(a.x - b.x), static_cast<f32>(a.z - b.z)));
        }
        CHECK(w.nav.current() == Cell{120, 120});
        if (personal < 100.0f) CHECK(farthest < 50.0f);
        else CHECK(farthest > 100.0f);
    }
}

TEST_CASE("A navigator is PathFinding while its army looks for its way, and has a problem getting "
          "to its goal when the way it is given stops short",
          "[path_navigator]") {
    for (const bool walled : {false, true}) {
        DYNAMIC_SECTION((walled ? "the goal walled in" : "the goal open")) {
            Walk w;
            if (walled) {
                w.grid.fill(oc::kLand, {80, 80, 96, 82}, true);
                w.grid.fill(oc::kLand, {80, 94, 96, 96}, true);
                w.grid.fill(oc::kLand, {80, 82, 82, 94}, true);
                w.grid.fill(oc::kLand, {94, 82, 96, 94}, true);
            }
            w.start(0, 20.5f, 87.5f, {88, 88});
            CHECK_FALSE(w.nav.pathfinding());
            tick_until([&] { w.step(); }, "it asks", 5, [&] { return w.nav.pathfinding(); });
            CHECK_FALSE(w.nav.goal_problem());
            tick_until([&] { w.step(); }, "it has its answer", 50,
                       [&] { return !w.nav.pathfinding(); });
            CHECK(w.nav.goal_problem() == walled);
            w.nav.set_goal({{40, 40, 41, 41}, {}}, w.x, w.z);
            CHECK_FALSE(w.nav.goal_problem());
        }
    }
}

TEST_CASE("PathNavigator continuation merges cleanly after consuming a prefix",
          "[path_navigator]") {
    // Walk partway down a long path so path_head_ advances, then drop a wall
    // forcing both short (in-place prefix reuse) and longer continuation merges.
    Walk w;
    w.start(0, 10.5f, 64.5f, {120, 64});
    tick_until([&] { w.step(); }, "it gets a path and advances partway", 200,
               [&] { return w.nav.state() == State::HasPath && w.x >= 45.0f; });
    REQUIRE_FALSE(w.nav.path().empty());

    // Place a tall wall ahead to trigger a long detour continuation merge.
    const osc::sim::OccupancyRect wall{70, 20, 72, 108};
    w.grid.fill(oc::kLand, wall, true);
    w.tables->dirty(wall);

    bool saw_continuing = false;
    while (w.ticks < 1200 && w.step()) {
        if (w.nav.state() == State::Continuing) saw_continuing = true;
    }
    CHECK(saw_continuing);
    CHECK(w.nav.state() == State::Idle);
    CHECK(w.nav.current() == Cell{120, 64});
    CHECK(w.nav.path().empty());
}

namespace {

constexpr path::NavGoal cell_goal(Cell c) {
    return {{c.x, c.z, c.x + 1, c.z + 1}, {}};
}

void walk_east(Walk& w, bool continued) {
    w.start(0, 10.5f, 64.5f, {110, 64});
    for (int i = 0; i < 15; ++i) {
        w.step();
    }
    if (continued) {
        const osc::sim::OccupancyRect wall{60, 30, 62, 100};
        w.grid.fill(oc::kLand, wall, true);
        w.tables->dirty(wall);
        tick_until([&] { w.step(); }, "it asks the way on", 60,
                   [&] { return w.nav.state() == State::Continuing; });
    }
    tick_until([&] { w.step(); }, "it is on its path", 60,
               [&] { return w.nav.state() == State::HasPath; });
}

} // namespace

TEST_CASE("A navigator given a new goal keeps its last node index, gone idle first or not: from a "
          "continuation its new path's first target has a node ahead, from a first path none",
          "[path_navigator]") {
    const bool continued = GENERATE(true, false);
    const bool idle_first = GENERATE(false, true);
    INFO("on a continuation " << continued << ", gone idle first " << idle_first);
    Walk w;
    walk_east(w, continued);
    const i32 index = w.nav.last_node_index();
    REQUIRE((continued ? index > 5 : index == -1));
    const size_t cells = w.nav.path().size();
    if (idle_first) {
        w.nav.reset();
        REQUIRE(w.nav.state() == State::Idle);
        CHECK(w.nav.last_node_index() == index);
    }
    const Cell goal{w.nav.current().x + 4, w.nav.current().z + 1};
    w.nav.set_goal(cell_goal(goal), w.x, w.z);
    CHECK(w.nav.last_node_index() == index);
    CHECK(w.nav.path().size() == cells);
    w.step();
    REQUIRE(w.nav.state() == State::Searching);
    CHECK(w.nav.last_node_index() ==
          (continued ? index - static_cast<i32>(cells - w.nav.path().size()) : -1));
    tick_until([&] { w.step(); }, "it is on its new path", 10,
               [&] { return w.nav.state() == State::HasPath; });
    CHECK((w.nav.last_node_index() >= 0) == continued);
    w.run();
    CHECK(w.nav.current() == goal);
}

TEST_CASE("A submarine given a new goal on the layer it last pathed on goes straight along its "
          "path; on another it asks the way on first",
          "[path_navigator]") {
    const bool same_layer = GENERATE(true, false);
    INFO("the same layer " << same_layer);
    Walk w;
    w.surfacing_sub = true;
    w.start(0, 10.5f, 10.5f, {100, 10});
    for (int i = 0; i < 20; ++i) {
        w.step();
    }
    REQUIRE(w.nav.state() == State::HasPath);
    w.nav.set_goal(cell_goal({100, 60}), w.x, w.z);
    if (!same_layer) {
        w.layer = 8;
    }
    w.step();
    REQUIRE(w.nav.state() == State::Searching);
    w.step();
    CHECK(w.nav.state() == (same_layer ? State::HasPath : State::Continuing));
}

TEST_CASE("A unit held still carries its no-progress count into a new goal, and gives that up at "
          "once; one that moved starts afresh",
          "[path_navigator]") {
    const bool moves = GENERATE(false, true);
    INFO("it moves " << moves);
    Walk w;
    w.start(0, 20.5f, 20.5f, {100, 20});
    w.frozen = true;
    w.run();
    REQUIRE(w.nav.state() == State::Idle);
    w.nav.set_goal(cell_goal({100, 60}), w.x, w.z);
    const int from = w.ticks;
    if (moves) {
        w.frozen = false;
        for (int i = 0; i < 5; ++i) {
            w.step();
        }
        w.frozen = true;
    }
    w.run();
    CHECK(w.nav.state() == State::Idle);
    if (moves) {
        CHECK(w.ticks - from > 30);
    } else {
        CHECK(w.ticks - from < 15);
    }
}

TEST_CASE("A navigator's reset keeps whether it could reach on from its cell, for the checksum",
          "[path_navigator]") {
    const auto state_after_reset = [](bool blocked) {
        FakeBlockers fake;
        fake.cell = blocked;
        Walk w;
        w.blockers = &fake;
        w.start(0, 10.5f, 10.5f, {100, 10});
        w.step();
        REQUIRE(w.nav.state() == State::Searching);
        w.nav.reset();
        osc::sim::Fnv f;
        w.nav.fingerprint(f);
        return f.h;
    };
    CHECK(state_after_reset(false) == state_after_reset(false));
    CHECK(state_after_reset(true) != state_after_reset(false));
}

TEST_CASE("A navigator's reset forgets the windows its finder searched round it; till then they "
          "stay",
          "[path_navigator]") {
    const bool new_goal = GENERATE(false, true);
    INFO("by a new goal " << new_goal);
    Walk w;
    walk_east(w, true);
    CHECK_FALSE(w.nav.finder().history().empty());
    if (new_goal) {
        w.nav.set_goal(cell_goal({10, 20}), w.x, w.z);
    } else {
        w.nav.reset();
    }
    CHECK(w.nav.finder().history().empty());
}

TEST_CASE("A navigator's reset takes its search off its army's queue, waiting or in flight, and "
          "leaves the search's kind",
          "[path_navigator]") {
    const bool in_flight = GENERATE(false, true);
    INFO("in flight " << in_flight);
    Walk w;
    w.start(0, 10.5f, 64.5f, {110, 64});
    for (int i = 0; i < 15; ++i) {
        w.step();
    }
    const osc::sim::OccupancyRect wall{60, 30, 62, 100};
    w.grid.fill(oc::kLand, wall, true);
    w.tables->dirty(wall);
    tick_until([&] { w.step(); }, "it asks the way on", 60,
               [&] { return w.nav.state() == State::Continuing; });
    const path::Traveler& finder = w.nav.finder();
    const path::SearchType kind = w.nav.finder().type();
    REQUIRE(kind != path::SearchType::None);
    REQUIRE(w.queue.queued(finder));
    if (in_flight) {
        i32 budget = 1;
        w.queue.work(*w.tables, budget, nullptr);
        REQUIRE(w.queue.search().traveler() == &finder);
    }
    w.nav.reset();
    CHECK_FALSE(w.queue.queued(finder));
    CHECK(w.nav.finder().type() == kind);
    i32 budget = 2500;
    w.queue.work(*w.tables, budget, nullptr);
    CHECK(budget == 2500);
}

TEST_CASE("A navigator with its old path kept stands for its own cell, and asks, waits and goes "
          "for its new goal as one that never had a path",
          "[path_navigator]") {
    const bool at_its_end = GENERATE(false, true);
    INFO("standing on the old path's last cell " << at_its_end);
    Walk w;
    walk_east(w, false);
    w.nav.reset();
    REQUIRE_FALSE(w.nav.path().empty());
    CHECK(w.nav.state() == State::Idle);
    CHECK(w.nav.target() == w.nav.current());
    CHECK(w.nav.may_stop(w.x, w.z));
    if (at_its_end) {
        w.x = 110.5f;
        w.z = 64.5f;
        REQUIRE(w.nav.path().back() == Cell{110, 64});
    }
    PathNavigator fresh;
    PathQueue fresh_queue;
    fresh.set_unit(w.classes[0], 0, false);
    const auto update_fresh = [&] {
        NavUnit unit;
        unit.x = w.x;
        unit.z = w.z;
        unit.layer = w.layer;
        unit.tick = static_cast<u32>(w.ticks);
        unit.max_speed = 10.0f;
        fresh.update(unit, w.world(), fresh_queue);
    };
    w.nav.set_goal(cell_goal({40, 20}), w.x, w.z);
    fresh.set_goal(cell_goal({40, 20}), w.x, w.z);
    w.frozen = true;
    w.step();
    update_fresh();
    REQUIRE(w.nav.state() == State::Searching);
    CHECK(w.nav.target() == w.nav.current());
    CHECK_FALSE(w.nav.may_stop(w.x, w.z));
    CHECK(w.nav.finder().spec_fingerprint() == fresh.finder().spec_fingerprint());
    w.step();
    i32 budget = 2500;
    fresh_queue.work(*w.tables, budget);
    update_fresh();
    REQUIRE(w.nav.state() == State::HasPath);
    CHECK(w.nav.target() == fresh.target());
    CHECK(std::vector<Cell>(w.nav.path().begin(), w.nav.path().end()) ==
          std::vector<Cell>(fresh.path().begin(), fresh.path().end()));
    w.frozen = false;
    w.run();
    CHECK(w.nav.current() == Cell{40, 20});
}
