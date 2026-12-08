// The pathfinder serves at most Pathfinder::MAX_REQUESTS_PER_TICK requests per
// tick. Orders issued beyond that budget must wait for a later tick -- they
// used to be dropped (Move) or to spin the sim forever (Patrol).

#include <catch2/catch_test_macros.hpp>

#include "map/heightmap.hpp"
#include "map/pathfinder.hpp"
#include "map/pathfinding_grid.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/manipulator.hpp"
#include "sim/shield.hpp"
#include "sim/navigator.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "support/builder.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lua.h>
}

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

using osc::sim::CommandType;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::test::tick_until;

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

constexpr osc::u32 kMapSize = 128;

/// Flat, dry 128x128 map with a pathfinding grid.
void make_flat_world(SimState& sim) {
    std::vector<osc::u16> heights((kMapSize + 1) * (kMapSize + 1), 1000);
    osc::map::Heightmap hm(kMapSize, kMapSize, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    sim.build_pathfinding_grid();
}

Unit* spawn_land_unit(SimState& sim, osc::f32 x, osc::f32 z) {
    auto u = std::make_unique<Unit>();
    u->set_army(0);
    u->set_max_speed(5.0f);
    u->set_position({x, 0.0f, z});
    // These tests are about the path budget, not driving: it faces +X, the
    // way the orders go, and is at speed within a tick.
    u->set_orientation(osc::sim::euler_to_quat(1.5707964f, 0.0f, 0.0f));
    Unit::Drive drive;
    drive.max_accel = 50.0f;
    u->set_drive(drive);
    auto* raw = u.get();
    sim.entity_registry().register_entity(std::move(u));
    return raw;
}

UnitCommand order(CommandType type, osc::f32 x, osc::f32 z) {
    UnitCommand c;
    c.type = type;
    c.target_pos = {x, 0.0f, z};
    return c;
}

} // namespace

TEST_CASE("Move orders beyond the per-tick path budget are delayed not dropped",
          "[nav][m183]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_flat_world(sim);
    REQUIRE(sim.pathfinder() != nullptr);

    // More movers than one tick's path budget, all ordered in the same tick.
    const int movers = osc::map::Pathfinder::MAX_REQUESTS_PER_TICK + 4;
    std::vector<Unit*> units;
    for (int i = 0; i < movers; ++i) {
        auto* u = spawn_land_unit(sim, 10.0f, 10.0f + 4.0f * static_cast<osc::f32>(i));
        u->push_command(order(CommandType::Move, 110.0f, 10.0f + 4.0f * i), true);
        units.push_back(u);
    }

    tick_until([&] { sim.tick(); }, "every mover moves off its start", 10,
               [&] {
                   return std::all_of(units.begin(), units.end(),
                                      [](const Unit* u) { return u->position().x > 11.0f; });
               });
}

TEST_CASE("Patrol with an exhausted path budget does not hang the tick",
          "[nav][m183]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_flat_world(sim);

    // Patrol cycles its waypoint to the back of the queue on arrival. When
    // throttled it used to treat "no path yet" as arrival and loop forever.
    const int patrollers = osc::map::Pathfinder::MAX_REQUESTS_PER_TICK + 4;
    std::vector<Unit*> units;
    for (int i = 0; i < patrollers; ++i) {
        auto* u = spawn_land_unit(sim, 10.0f, 10.0f + 4.0f * static_cast<osc::f32>(i));
        u->push_command(order(CommandType::Patrol, 100.0f, 10.0f + 4.0f * i), true);
        units.push_back(u);
    }

    tick_until([&] { sim.tick(); }, "every patroller moves off its start", 10,
               [&] {
                   return std::all_of(units.begin(), units.end(),
                                      [](const Unit* u) { return u->position().x > 11.0f; });
               });
}

TEST_CASE("Units parked on their patrol point spend none of the path budget", "[nav][m206k]") {
    // A one-point patrol at the unit's own spot asks for its path every tick
    // (the leg ends at once and starts again next tick). The path is trivial,
    // so it must not use the tick's budget, or a few such units would stall
    // every other unit's movement for good.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_flat_world(sim);
    const int parked = osc::map::Pathfinder::MAX_REQUESTS_PER_TICK + 4;
    for (int i = 0; i < parked; ++i) {
        const osc::f32 z = 10.0f + 4.0f * static_cast<osc::f32>(i);
        auto* u = spawn_land_unit(sim, 10.0f, z);
        u->push_command(order(CommandType::Patrol, 10.0f, z), true);
    }
    // A mover, updated after all of them.
    auto* mover = spawn_land_unit(sim, 60.0f, 10.0f);
    mover->push_command(order(CommandType::Move, 110.0f, 10.0f), true);

    int searched = 0;
    tick_until(
        [&] {
            sim.tick();
            searched += sim.pathfinder()->requests_this_tick();
        },
        "the mover gets its path and moves", 10, [&] { return mover->position().x > 61.0f; });
    CHECK(searched > 0);
    CHECK(sim.pathfinder()->requests_this_tick() == 0); // the parked asked for nothing
}

TEST_CASE("Builders sent to a site beyond the per-tick path budget still go", "[nav][m206e]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_flat_world(sim);

    // A site out of reach sends its builder toward it once (M206e). A path
    // request put off by the budget must be asked for again, or the builder
    // waits for it for ever.
    const int builders = osc::map::Pathfinder::MAX_REQUESTS_PER_TICK + 4;
    std::vector<Unit*> units;
    for (int i = 0; i < builders; ++i) {
        auto* u = spawn_land_unit(sim, 10.0f, 10.0f + 4.0f * static_cast<osc::f32>(i));
        osc::test::make_builder(g.L, *u, "uel0105", {"ueb2101"});
        UnitCommand build = order(CommandType::BuildMobile, 110.0f, 10.0f + 4.0f * i);
        build.blueprint_id = "ueb2101";
        u->push_command(build, true);
        units.push_back(u);
    }

    tick_until([&] { sim.tick(); }, "every builder moves off its start", 10,
               [&] {
                   return std::all_of(units.begin(), units.end(),
                                      [](const Unit* u) { return u->position().x > 11.0f; });
               });
}

namespace {

/// 128x128 map split in two by a cliff wall along x = 60..64.
void make_walled_world(SimState& sim) {
    std::vector<osc::u16> heights((kMapSize + 1) * (kMapSize + 1), 1000);
    for (osc::u32 z = 0; z <= kMapSize; ++z) {
        for (osc::u32 x = 60; x <= 64; ++x) {
            heights[z * (kMapSize + 1) + x] = 60000; // ~470 units tall
        }
    }
    osc::map::Heightmap hm(kMapSize, kMapSize, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    sim.build_pathfinding_grid();
}

} // namespace

TEST_CASE("an unreachable goal yields a partial path to the closest point",
          "[nav][m183]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_walled_world(sim);
    const auto* pf = sim.pathfinder();
    REQUIRE(pf != nullptr);
    pf->reset_request_count();

    auto result = pf->find_path(20.0f, 64.0f, 100.0f, 64.0f, "Land");
    REQUIRE(result.found);
    CHECK(result.partial);
    REQUIRE_FALSE(result.waypoints.empty());
    // The path stops on the near side of the wall, as close to it as it gets.
    for (const auto& wp : result.waypoints) CHECK(wp.x < 60.0f);
    CHECK(result.waypoints.back().x > 50.0f);

    // A reachable goal is not partial.
    auto ok = pf->find_path(20.0f, 64.0f, 40.0f, 30.0f, "Land");
    REQUIRE(ok.found);
    CHECK_FALSE(ok.partial);
}

TEST_CASE("a unit ordered across a cliff stops at it instead of clipping through",
          "[nav][m183]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_walled_world(sim);

    auto* u = spawn_land_unit(sim, 40.0f, 64.0f);
    u->push_command(order(CommandType::Move, 100.0f, 64.0f), true);
    tick_until([&] { sim.tick(); }, "the move to the cliff ends", 400,
               [&] { return u->command_queue().empty(); });

    CHECK(u->position().x < 60.0f);  // never entered or crossed the wall
    CHECK(u->position().x > 50.0f);  // but got as close as it could
}

TEST_CASE("repeated requests for an unreachable goal do not re-run A* every tick",
          "[nav][m183]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_walled_world(sim);
    const auto* pf = sim.pathfinder();

    // A unit already standing at the closest reachable point to a goal behind
    // the wall (the end of a partial path): nothing better exists, so the
    // request fails.
    const osc::sim::Vector3 goal{100.0f, 0.0f, 64.0f};
    pf->reset_request_count();
    auto partial = pf->find_path(20.0f, 64.0f, goal.x, goal.z, "Land");
    REQUIRE(partial.partial);
    const osc::sim::Vector3 here = partial.waypoints.back();

    osc::sim::Navigator nav;
    pf->reset_request_count();
    nav.set_goal(goal, pf, here, "Land");
    REQUIRE_FALSE(nav.busy());
    REQUIRE(pf->requests_this_tick() == 1);

    // Chase-style handlers re-request whenever !is_moving(), i.e. every tick.
    for (int i = 0; i < 10; ++i) nav.set_goal(goal, pf, here, "Land");
    CHECK(pf->requests_this_tick() == 1); // no new searches

    // A different goal, or a changed position, is a new question.
    nav.set_goal({20.0f, 0.0f, 64.0f}, pf, here, "Land");
    CHECK(pf->requests_this_tick() == 2);
}

TEST_CASE("a failed request is retried eventually (terrain can open up)",
          "[nav][m183]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_walled_world(sim);
    const auto* pf = sim.pathfinder();
    const osc::sim::Vector3 goal{100.0f, 0.0f, 64.0f};
    pf->reset_request_count();
    const osc::sim::Vector3 here =
        pf->find_path(20.0f, 64.0f, goal.x, goal.z, "Land").waypoints.back();

    osc::sim::Navigator nav;
    pf->reset_request_count();
    nav.set_goal(goal, pf, here, "Land");
    REQUIRE_FALSE(nav.busy());
    for (int i = 0; i < osc::sim::Navigator::FAILED_PATH_RETRY_CALLS; ++i) {
        pf->reset_request_count();
        nav.set_goal(goal, pf, here, "Land");
    }
    CHECK(pf->requests_this_tick() == 1); // the retry happened
}

TEST_CASE("reachability is answered from connectivity, without the path budget",
          "[nav][reach]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_walled_world(sim);
    const auto* pf = sim.pathfinder();

    // Spend the whole per-tick movement budget first: queries must not care.
    pf->reset_request_count();
    for (int i = 0; i < osc::map::Pathfinder::MAX_REQUESTS_PER_TICK; ++i)
        pf->increment_request_count();

    CHECK(pf->reachable(20.0f, 64.0f, 40.0f, 30.0f, "Land"));   // same side
    CHECK_FALSE(pf->reachable(20.0f, 64.0f, 100.0f, 64.0f, "Land")); // across
    CHECK(pf->reachable(100.0f, 20.0f, 110.0f, 100.0f, "Land")); // far side
    CHECK(pf->reachable(20.0f, 64.0f, 100.0f, 64.0f, "Air"));    // air: always

    // Across the wall, the best point is the near side of it, level with the goal.
    const auto across = pf->reachability(20.0f, 64.0f, 100.0f, 64.0f, "Land");
    CHECK(across.best_x > 50.0f);
    CHECK(across.best_x < 60.0f);
    CHECK(across.best_z > 60.0f);
    CHECK(across.best_z < 68.0f);
    // The queries spent none of the budget.
    CHECK(pf->requests_this_tick() == osc::map::Pathfinder::MAX_REQUESTS_PER_TICK);
}

TEST_CASE("reachability follows obstacles that open and close", "[nav][reach]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_flat_world(sim);
    auto* grid = sim.pathfinding_grid();
    const auto* pf = sim.pathfinder();

    REQUIRE(pf->reachable(10.0f, 64.0f, 110.0f, 64.0f, "Land"));
    // A line of buildings across the whole map splits it...
    grid->mark_obstacle(64.0f, 64.0f, 4.0f, 130.0f);
    CHECK_FALSE(pf->reachable(10.0f, 64.0f, 110.0f, 64.0f, "Land"));
    // ...until they are gone.
    grid->clear_obstacle(64.0f, 64.0f, 4.0f, 130.0f);
    CHECK(pf->reachable(10.0f, 64.0f, 110.0f, 64.0f, "Land"));
}

TEST_CASE("an unreachable goal far from reachable ground falls back to the start",
          "[nav][reach]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    // 512x512 map with a cliff-walled plateau across the middle (x = 100..400).
    // A goal on the plateau is unreachable from the lowland, and the nearest
    // lowland cell is 75 cells away: past the search bound.
    constexpr osc::u32 size = 512;
    std::vector<osc::u16> heights((size + 1) * (size + 1), 1000);
    for (osc::u32 z = 0; z <= size; ++z)
        for (osc::u32 x = 100; x <= 400; ++x)
            heights[z * (size + 1) + x] = 60000;
    osc::map::Heightmap hm(size, size, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    sim.build_pathfinding_grid();

    const auto r = sim.pathfinder()->reachability(20.0f, 256.0f, 250.0f, 256.0f, "Land");
    REQUIRE_FALSE(r.reachable);
    CHECK(r.best_x == 20.0f);
    CHECK(r.best_z == 256.0f);
}

// A factory's new unit stands at the factory's centre, inside its obstacle
// footprint; the builder that closed a base around itself stands in one too.
// A path from there leaves across the footprint. Before, every neighbour of
// the start was blocked, A* found nothing, and no factory-built land unit
// ever left its base.
TEST_CASE("a unit inside a structure's footprint paths out of it", "[nav]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_flat_world(sim);
    sim.pathfinding_grid()->mark_obstacle(64.0f, 64.0f, 12.0f, 12.0f);
    const auto* pf = sim.pathfinder();
    REQUIRE(pf != nullptr);
    pf->reset_request_count();

    auto out = pf->find_path(64.0f, 64.0f, 110.0f, 64.0f, "Land");
    REQUIRE(out.found);
    CHECK_FALSE(out.partial);
    CHECK(out.waypoints.back().x == 110.0f);
    CHECK(pf->reachable(64.0f, 64.0f, 110.0f, 64.0f, "Land"));
}

TEST_CASE("leaving a footprint never crosses terrain", "[nav]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_walled_world(sim); // a cliff at x 60-64
    // A footprint against the cliff: out of it, but not through the wall.
    sim.pathfinding_grid()->mark_obstacle(54.0f, 64.0f, 10.0f, 10.0f);
    const auto* pf = sim.pathfinder();
    pf->reset_request_count();

    auto result = pf->find_path(54.0f, 64.0f, 100.0f, 64.0f, "Land");
    REQUIRE(result.found);
    CHECK(result.partial);
    for (const auto& wp : result.waypoints) CHECK(wp.x < 60.0f);
}

// Bases pack buildings together for adjacency, so a factory's footprint
// often touches its neighbours'. The way out is across the unit's own
// footprint, then around the rest, not through the building next door.
TEST_CASE("leaving a footprint goes around the buildings beside it", "[nav]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_flat_world(sim);
    auto& grid = *sim.pathfinding_grid();
    grid.mark_obstacle(64.0f, 64.0f, 12.0f, 12.0f); // the factory, x 58-70
    grid.mark_obstacle(76.0f, 64.0f, 12.0f, 30.0f); // flush against it, x 70-82
    const auto* pf = sim.pathfinder();
    pf->reset_request_count();

    auto out = pf->find_path(64.0f, 64.0f, 110.0f, 64.0f, "Land");
    REQUIRE(out.found);
    CHECK_FALSE(out.partial);
    for (const auto& wp : out.waypoints) {
        const bool in_neighbour = wp.x > 71.0f && wp.x < 81.0f && wp.z > 50.0f && wp.z < 78.0f;
        CHECK_FALSE(in_neighbour);
    }
}

// Open ground closed in by buildings -- a unit that walked into a gap the
// base then filled -- is left across them too; it had no first step either.
TEST_CASE("a unit closed in between buildings paths out", "[nav]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_flat_world(sim);
    auto& grid = *sim.pathfinding_grid();
    grid.mark_obstacle(58.0f, 64.0f, 8.0f, 16.0f); // west, x 54-62
    grid.mark_obstacle(70.0f, 64.0f, 8.0f, 16.0f); // east, x 66-74
    grid.mark_obstacle(64.0f, 70.0f, 4.0f, 4.0f);  // north, z 68-72
    grid.mark_obstacle(64.0f, 58.0f, 4.0f, 4.0f);  // south, z 56-60
    REQUIRE(grid.is_passable_for(32, 32, "Land")); // the gap itself is open
    const auto* pf = sim.pathfinder();
    pf->reset_request_count();

    auto out = pf->find_path(64.5f, 64.5f, 110.0f, 64.0f, "Land");
    REQUIRE(out.found);
    CHECK_FALSE(out.partial);
}

// Weapons that LeadTarget aim by a unit's velocity: its movement over the
// last tick. A teleport is a jump, not a speed.
TEST_CASE("a unit's velocity is its last tick's movement, and none across a teleport", "[nav]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_flat_world(sim);
    auto* u = spawn_land_unit(sim, 20.0f, 20.0f);
    u->push_command(order(CommandType::Move, 100.0f, 20.0f), true);
    tick_until([&] { sim.tick(); }, "the unit is under way east", 20,
               [&] { return u->velocity().x > 1.0f; });
    CHECK(u->velocity().z == 0.0f);

    u->push_command(order(CommandType::Teleport, 20.0f, 100.0f), true);
    sim.tick();
    CHECK(u->position().z == 100.0f);
    CHECK(u->velocity().x == 0.0f);
    CHECK(u->velocity().z == 0.0f);
}

TEST_CASE("A move that arrives ends on the next tick, whose one step goes to the next move",
          "[nav]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_flat_world(sim);
    Unit* u = spawn_land_unit(sim, 20.0f, 64.0f);
    u->push_command(order(CommandType::Move, 40.0f, 64.0f), true);
    u->push_command(order(CommandType::Move, 40.0f, 80.0f), false);
    tick_until([&] { sim.tick(); }, "the first move arrives", 200,
               [&] { return !u->navigator().busy() && std::abs(u->position().x - 40.0f) < 1.0f; });
    CHECK(u->command_queue().size() == 2);
    const osc::sim::Vector3 at = u->position();
    sim.tick();
    REQUIRE(u->command_queue().size() == 1);
    CHECK(u->navigator().goal().z == 80.0f);
    const osc::f32 dx = u->position().x - at.x;
    const osc::f32 dz = u->position().z - at.z;
    const osc::f32 step = std::sqrt(dx * dx + dz * dz);
    CHECK(step > 0.0f);
    CHECK(step <= 5.0f * 0.1f + 1e-4f);
}

TEST_CASE("A path across open ground expands about its length, not the plain", "[nav][m205]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_flat_world(sim);
    const auto* pf = sim.pathfinder();
    REQUIRE(pf != nullptr);
    // Across a flat 64 x 64-cell map, off the diagonal: ~60 steps, a mix of
    // diagonal and straight ones, which many paths of equal cost share.
    // Without the heuristic's weight A* expands that whole plateau.
    pf->reset_request_count();
    const auto path = pf->find_path(3.0f, 3.0f, 124.0f, 50.0f, "Land");
    REQUIRE(path.found);
    INFO("expanded " << pf->last_nodes_explored());
    CHECK(pf->last_nodes_explored() < 300);
}

TEST_CASE("Pathfinder label rebuilds are selective across Land, Water, and Amphibious classes",
          "[nav]") {
    // 128x128 map: west half (x < 64) is flat land (height 20), east half (x >= 64) is deep water
    // (height 0, water elevation 10).
    constexpr osc::u32 kSize = 128;
    std::vector<osc::u16> heights((kSize + 1) * (kSize + 1), 0);
    for (osc::u32 z = 0; z <= kSize; ++z) {
        for (osc::u32 x = 0; x <= kSize; ++x) {
            // 1.0f / 128.0f height scale: 2560 -> 20.0f (land), 0 -> 0.0f (depth 10).
            heights[z * (kSize + 1) + x] = (x < 64) ? 2560 : 0;
        }
    }
    osc::map::Heightmap hm(kSize, kSize, 1.0f / 128.0f, std::move(heights));
    osc::map::PathfindingGrid grid(hm, 10.0f, true, 2, 100.0f);
    osc::map::Pathfinder pf(grid);

    // Prime 4 label sets: Land, Water (draft 0), Water (draft 2), and Amphibious.
    REQUIRE(pf.reachable(10.0f, 20.0f, 40.0f, 100.0f, "Land"));
    REQUIRE(pf.reachable(80.0f, 20.0f, 110.0f, 100.0f, "Water", 0.0f, false));
    REQUIRE(pf.reachable(80.0f, 20.0f, 110.0f, 100.0f, "Water", 2.0f, false));
    REQUIRE(pf.reachable(10.0f, 20.0f, 110.0f, 100.0f, "Land", 0.0f, true));
    REQUIRE(pf.label_builds() == 4);

    // A land structure spanning x in [0, 64] (all land cells gx 0..31) blocks land and amphibious,
    // NOT naval labels.
    grid.mark_obstacle(32.0f, 64.0f, 64.0f, 4.0f);
    CHECK(pf.reachable(80.0f, 20.0f, 110.0f, 100.0f, "Water", 0.0f, false));
    CHECK(pf.reachable(80.0f, 20.0f, 110.0f, 100.0f, "Water", 2.0f, false));
    CHECK(pf.label_builds() == 4); // naval labels untouched!

    CHECK_FALSE(pf.reachable(30.0f, 20.0f, 30.0f, 100.0f, "Land"));
    CHECK(pf.label_builds() == 5); // land rebuilt
    CHECK(pf.reachable(30.0f, 20.0f, 100.0f, 100.0f, "Land", 0.0f, true));
    CHECK(pf.label_builds() == 6); // amphibious rebuilt

    // A naval shipyard spanning x in [64, 128] (all water cells gx 32..63) blocks water and
    // amphibious, NOT land labels.
    grid.mark_obstacle(96.0f, 64.0f, 64.0f, 4.0f);
    CHECK_FALSE(pf.reachable(30.0f, 20.0f, 30.0f, 100.0f, "Land"));
    CHECK(pf.label_builds() == 6); // land untouched!

    CHECK_FALSE(pf.reachable(96.0f, 20.0f, 96.0f, 100.0f, "Water", 0.0f, false));
    CHECK(pf.label_builds() == 7); // water(0) rebuilt
    CHECK_FALSE(pf.reachable(30.0f, 20.0f, 30.0f, 100.0f, "Land", 0.0f, true));
    CHECK(pf.label_builds() == 8); // amphibious rebuilt

    // Clearing the land barrier restores land reachability without rebuilding naval labels.
    grid.clear_obstacle(32.0f, 64.0f, 64.0f, 4.0f);
    CHECK_FALSE(pf.reachable(96.0f, 20.0f, 96.0f, 100.0f, "Water", 0.0f, false));
    CHECK(pf.label_builds() == 8); // water(0) still untouched!
    CHECK(pf.reachable(30.0f, 20.0f, 30.0f, 100.0f, "Land"));
    CHECK(pf.label_builds() == 9); // land rebuilt
}
