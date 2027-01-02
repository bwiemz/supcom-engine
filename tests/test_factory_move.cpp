// A factory's skirt and the moves its units take from it, as Moho's: a
// factory reserves the cells under its skirt (Unit's constructor), and a
// factory-issued move that is its unit's last order settles its goal off
// them (CUnitMoveTask's constructor, Unit::PrepareMove).

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "blueprints/footprint.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/build_placement.hpp"
#include "sim/occupancy.hpp"
#include "sim/saved_game.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lua.h>
}

#include <cmath>
#include <memory>
#include <string>
#include <vector>

using osc::f32;
using osc::u32;
using osc::u8;
using osc::sim::OccupancyRect;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::test::tick_until;
namespace oc = osc::blueprints::occupancy;

namespace {

constexpr u32 kMap = 128;

/// A sim on a flat map, its land units pathing as Moho's: 'walker', an
/// engineer's size, 'builder', one that builds 'pgen' (a 2x2 footprint),
/// 'yard', a land factory's (a 5x5 footprint, an 8x8 skirt 1.5 out from it),
/// two aircraft, 'lifter' (1x4, as a T1 transport) and 'fighter' (1x1,
/// winged), and 'beacon', the lifter's ferry beacon. With `sea`, the map is
/// under water east of x = 34 but for an islet, 40-42 by 50-52.
struct World {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    explicit World(bool sea = false) {
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 3;
        osc::blueprints::NamedFootprint land;
        land.name = "Vehicle1x1";
        land.size_x = 1;
        land.size_z = 1;
        land.caps = oc::kLand;
        land.max_water_depth = 0.05f;
        land.max_slope = 0.75f;
        store.add_footprint_class(land);
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        std::vector<osc::u16> heights(static_cast<size_t>(kMap + 1) * (kMap + 1), 1280);
        if (sea) {
            for (u32 z = 0; z <= kMap; ++z) {
                for (u32 x = 35; x <= kMap; ++x) {
                    if (x < 40 || x > 42 || z < 50 || z > 52) {
                        heights[static_cast<size_t>(z) * (kMap + 1) + x] = 0;
                    }
                }
            }
        }
        osc::map::Heightmap hm(kMap, kMap, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), sea ? 5.0f : 0.0f, sea));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_game_setup(game);
        sim.set_moho_pathing(true);
        lua_State* L = state.raw();
        for (const char* bp : {
                 "{BlueprintId = 'walker', Categories = {'LAND', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 0.6, SizeY = 0.5, SizeZ = 0.6,"
                 " Footprint = {SizeX = 1, SizeZ = 1},"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 2, MaxAcceleration = 2,"
                 "  MaxBrake = 2, TurnRate = 180, TurnRadius = 0}}",
                 "{BlueprintId = 'builder', Categories = {'LAND', 'MOBILE', 'ENGINEER'},"
                 " Defense = {MaxHealth = 100}, SizeX = 0.6, SizeY = 0.5, SizeZ = 0.6,"
                 " Footprint = {SizeX = 1, SizeZ = 1},"
                 " Economy = {BuildRate = 10, MaxBuildDistance = 5, BuildableCategory = {'pgen'}},"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 2, MaxAcceleration = 2,"
                 "  MaxBrake = 2, TurnRate = 180, TurnRadius = 0}}",
                 "{BlueprintId = 'pgen', Categories = {'STRUCTURE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1.6, SizeY = 1, SizeZ = 1.6,"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Economy = {BuildTime = 10, BuildCostEnergy = 1, BuildCostMass = 1},"
                 " Physics = {MotionType = 'RULEUMT_None'}}",
                 "{BlueprintId = 'lifter', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1, SizeY = 0.5, SizeZ = 4,"
                 " Footprint = {SizeX = 1, SizeZ = 4}, AI = {BeaconName = 'beacon'},"
                 " Air = {CanFly = true, MaxAirspeed = 10, AutoLandTime = 1,"
                 "  StartTurnDistance = 5},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 10, Elevation = 10}}",
                 "{BlueprintId = 'fighter', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1, SizeY = 0.5, SizeZ = 1,"
                 " Footprint = {SizeX = 1, SizeZ = 1},"
                 " Air = {CanFly = true, Winged = true, MaxAirspeed = 15, KMove = 1,"
                 "  KMoveDamping = 1, StartTurnDistance = 5, TurnSpeed = 1.5, AutoLandTime = 1},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 15, Elevation = 18}}",
                 "{BlueprintId = 'beacon', Categories = {'FERRYBEACON', 'STRUCTURE'},"
                 " Defense = {MaxHealth = 100}, Footprint = {SizeX = 1, SizeZ = 1},"
                 " Physics = {MotionType = 'RULEUMT_None'}}",
                 "{BlueprintId = 'yard', Categories = {'FACTORY', 'STRUCTURE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 4.2, SizeY = 0.6, SizeZ = 4.4,"
                 " Footprint = {SizeX = 5, SizeZ = 5},"
                 " Physics = {MotionType = 'RULEUMT_None', SkirtOffsetX = -1.5,"
                 "  SkirtOffsetZ = -1.5, SkirtSizeX = 8, SkirtSizeZ = 8}}",
             }) {
            REQUIRE(state.do_string(std::string("return ") + bp).ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        }
        store.expose_to_lua(L);
        REQUIRE(state
                    .do_string("Plain = setmetatable({}, {__index = moho.unit_methods})"
                               " Plain.__index = Plain"
                               " function Plain:CheckBuildRestriction(bp)"
                               " return self:CanBuild(bp.BlueprintId) end")
                    .ok());
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        for (const char* id :
             {"walker", "builder", "pgen", "lifter", "fighter", "beacon", "yard"}) {
            lua_pushstring(L, id);
            lua_getglobal(L, "Plain");
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0);
    }

    Unit* make(const char* bp, f32 x, f32 z, const char* global) {
        REQUIRE(state
                    .do_string(std::string(global) + " = CreateUnit('" + bp + "', 1, " +
                               std::to_string(x) + ", 10, " + std::to_string(z) + ")")
                    .ok());
        Unit* found = nullptr;
        sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
            auto& u = static_cast<Unit&>(e);
            if (u.blueprint_id() == bp && u.position().x == x && u.position().z == z) {
                found = &u;
            }
        });
        REQUIRE(found);
        lua_settop(state.raw(), 0);
        return found;
    }

    bool holds(const std::string& expr) {
        lua_State* L = state.raw();
        const auto ran = state.do_string("holds = (" + expr + ")");
        INFO(expr << ": " << (ran ? std::string() : ran.error().message));
        REQUIRE(ran.ok());
        lua_getglobal(L, "holds");
        const bool yes = lua_toboolean(L, -1) != 0;
        lua_settop(L, 0);
        return yes;
    }

    bool reserved(int x, int z) const {
        return sim.occupancy().reserved_any(OccupancyRect{x, z, x + 1, z + 1});
    }
};

/// The lifter as a transport, room for four.
void make_transport(Unit& u) {
    u.add_category("TRANSPORTATION");
    u.add_command_cap("RULEUCC_Transport");
    u.set_transport_capacity(4);
}

UnitCommand move_to(f32 x, f32 z, bool from_factory) {
    UnitCommand cmd;
    cmd.type = osc::sim::CommandType::Move;
    cmd.target_pos = {x, 10.0f, z};
    cmd.from_factory = from_factory;
    return cmd;
}

/// Whether the unit stands within the cell whose corner is (x, z), or its
/// edge.
bool stands_at(const Unit& u, int x, int z) {
    const auto& at = u.position();
    return std::abs(at.x - (static_cast<f32>(x) + 0.5f)) <= 0.75f &&
           std::abs(at.z - (static_cast<f32>(z) + 0.5f)) <= 0.75f;
}

} // namespace

TEST_CASE("A factory reserves the cells under its skirt while it stands", "[factory_move]") {
    World w;
    w.make("yard", 35.5f, 71.5f, "a");
    // Its skirt, 31.5 to 39.5 and 67.5 to 75.5, out to whole cells.
    CHECK(w.reserved(31, 67));
    CHECK(w.reserved(39, 75));
    CHECK(w.reserved(35, 71));
    CHECK_FALSE(w.reserved(30, 71));
    CHECK_FALSE(w.reserved(40, 71));
    CHECK_FALSE(w.reserved(35, 76));

    // A second, whose skirt overlaps its column 39.
    w.make("yard", 43.5f, 71.5f, "b");
    SECTION("destroyed, the one it overlaps reserves its cells again") {
        REQUIRE(w.state.do_string("moho.entity_methods.Destroy(a)").ok());
        w.sim.tick();
        CHECK_FALSE(w.reserved(31, 67));
        CHECK_FALSE(w.reserved(38, 71));
        CHECK(w.reserved(39, 71));
        CHECK(w.reserved(47, 75));
    }
    SECTION("killed, it frees the overlap too") {
        REQUIRE(w.state.do_string("a:Kill()").ok());
        w.sim.tick();
        CHECK_FALSE(w.reserved(38, 71));
        CHECK_FALSE(w.reserved(39, 71));
        CHECK(w.reserved(40, 71));
    }
}

TEST_CASE("A factory-issued move that is its unit's last order goes to the nearest place off "
          "reserved ground, and reserves it",
          "[factory_move]") {
    World w;
    w.make("yard", 35.5f, 71.5f, "f");
    // The point, rounded to (32, 72), is on the skirt: the nearest of the
    // ring two cells out, off it, is the cell (30, 72).
    Unit& u = *w.make("walker", 32.98f, 71.52f, "u");

    SECTION("its only order") {
        u.push_command(move_to(32.21f, 71.71f, true), true);
        w.sim.tick();
        REQUIRE_FALSE(u.command_queue().empty());
        const UnitCommand& cmd = u.command_queue().front();
        CHECK(cmd.goal_prepared);
        CHECK(cmd.prepared_goal.x == 30.5f);
        CHECK(cmd.prepared_goal.z == 72.5f);
        CHECK(u.order_reservation().held);
        CHECK(u.order_reservation().reserved.x0 == 30);
        CHECK(u.order_reservation().reserved.z0 == 72);
        CHECK(w.reserved(30, 72));
        tick_until([&] { w.sim.tick(); }, "the move ends", 200,
                   [&] { return u.command_queue().empty(); });
        CHECK(stands_at(u, 30, 72));
        CHECK_FALSE(u.order_reservation().held);
        CHECK_FALSE(w.reserved(30, 72));
    }
    SECTION("with an order after it, it goes to the point") {
        u.push_command(move_to(32.21f, 71.71f, true), true);
        u.push_command(move_to(32.21f, 60.0f, false), false);
        w.sim.tick();
        REQUIRE_FALSE(u.command_queue().empty());
        CHECK_FALSE(u.command_queue().front().goal_prepared);
        CHECK_FALSE(u.order_reservation().held);
    }
}

TEST_CASE("A move not from a factory goes to its point, on a skirt or not", "[factory_move]") {
    World w;
    w.make("yard", 35.5f, 71.5f, "f");
    Unit& u = *w.make("walker", 20.5f, 71.5f, "u");
    u.push_command(move_to(32.21f, 71.71f, false), true);
    w.sim.tick();
    REQUIRE_FALSE(u.command_queue().empty());
    CHECK_FALSE(u.command_queue().front().goal_prepared);
    tick_until([&] { w.sim.tick(); }, "the move ends", 300,
               [&] { return u.command_queue().empty(); });
    CHECK(stands_at(u, 32, 71));
}

TEST_CASE("A factory-issued move's goal is no place another unit stands on", "[factory_move]") {
    World w;
    w.make("yard", 70.5f, 46.5f, "f");
    // The yard's initial rally, (70.5, 51.5), rounds to (70, 52), where the
    // unit before stands; the ring's row 50 is on the skirt, and (72, 52)
    // is the nearest left.
    w.make("walker", 70.79f, 52.19f, "a");
    Unit& b = *w.make("walker", 73.02f, 46.52f, "b");
    b.push_command(move_to(70.5f, 51.5f, true), true);
    w.sim.tick();
    REQUIRE_FALSE(b.command_queue().empty());
    const UnitCommand& cmd = b.command_queue().front();
    CHECK(cmd.goal_prepared);
    CHECK(cmd.prepared_goal.x == 72.5f);
    CHECK(cmd.prepared_goal.z == 52.5f);
}

TEST_CASE("A structure next to a factory is placed and built as before, from off the factory's "
          "skirt",
          "[factory_move]") {
    World w;
    w.make("yard", 35.5f, 71.5f, "f");
    Unit& b = *w.make("builder", 36.5f, 62.5f, "b");
    const osc::sim::StructurePlacement placement(w.sim, 0, [&](const std::string& bp) {
        return osc::sim::structure_rules(w.state.raw(), w.sim, bp);
    });
    CHECK(placement.can_build("pgen", 41.0f, 71.0f));
    CHECK_FALSE(placement.can_build("pgen", 40.0f, 71.0f));
    REQUIRE(w.state.do_string("IssueBuildMobile({b}, {41, 0, 71}, 'pgen', {})").ok());
    const Unit* built = nullptr;
    tick_until([&] { w.sim.tick(); }, "the build starts", 300,
               [&] {
                   w.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
                       if (static_cast<Unit&>(e).blueprint_id() == "pgen") {
                           built = &static_cast<Unit&>(e);
                       }
                   });
                   return built != nullptr;
               });
    CHECK(built->position().x == 41.0f);
    CHECK(built->position().z == 71.0f);
    // The nearest place a cell clear of the site, (37, 67), is on the skirt.
    CHECK(stands_at(b, 40, 67));
}

TEST_CASE("A builder's place is no place another unit stands on", "[factory_move]") {
    const bool stands = GENERATE(false, true);
    CAPTURE(stands);
    World w;
    w.make("yard", 35.5f, 71.5f, "f");
    if (stands) {
        w.make("walker", 40.5f, 67.5f, "a");
    }
    Unit& b = *w.make("builder", 36.5f, 62.5f, "b");
    REQUIRE(w.state.do_string("IssueBuildMobile({b}, {41, 0, 71}, 'pgen', {})").ok());
    tick_until([&] { w.sim.tick(); }, "the builder sets out", 10,
               [&] { return b.navigator().busy(); });
    CHECK(b.navigator().goal().x == (stands ? 41.5f : 40.5f));
    CHECK(b.navigator().goal().z == 67.5f);
}

TEST_CASE("An aircraft flies each goal at its cell's centre: a move's, a patrol leg's, a guard's "
          "and one set from Lua",
          "[factory_move]") {
    const std::string kind = GENERATE("move", "patrol", "guard", "navigator");
    CAPTURE(kind);
    World w;
    // A hovering aircraft guards flying winged, with no navigator goal (the
    // original game's gunship circles what it guards); a winged one has one.
    Unit& l = *w.make(kind == "guard" ? "fighter" : "lifter", 20.5f, 50.5f, "l");
    if (kind == "navigator") {
        REQUIRE(w.state.do_string("l:GetNavigator():SetGoal({40.31, 0, 50.77})").ok());
    } else {
        UnitCommand cmd = move_to(40.31f, 50.77f, false);
        cmd.target_pos.y = 0.0f;
        if (kind == "patrol") {
            cmd.type = osc::sim::CommandType::Patrol;
        } else if (kind == "guard") {
            cmd.type = osc::sim::CommandType::Guard;
            cmd.target_id = w.make("walker", 60.31f, 50.77f, "a")->entity_id();
        }
        l.push_command(cmd, true);
        tick_until([&] { w.sim.tick(); }, "it sets out", 30,
                   [&] { return l.navigator().is_moving(); });
        REQUIRE_FALSE(l.command_queue().empty());
        CHECK_FALSE(l.command_queue().front().goal_prepared);
    }
    REQUIRE(l.navigator().waypoint());
    const osc::sim::Vector3& at = *l.navigator().waypoint();
    const OccupancyRect cell = osc::sim::footprint_rect(l.footprint(), at.x, at.z);
    CHECK(at.x == static_cast<f32>(cell.x0 + cell.x1) * 0.5f);
    CHECK(at.z == static_cast<f32>(cell.z0 + cell.z1) * 0.5f);
    CHECK(at.y == w.sim.terrain()->get_terrain_height(at.x, at.z));
    if (kind != "guard") {
        // A 1x4 footprint at (40.31, 50.77) takes the cells 40 by 49-52.
        CHECK(at.x == 40.5f);
        CHECK(at.z == 51.0f);
    }
}

TEST_CASE("An aircraft's factory-issued move settles its goal with a landing footprint, clear of a "
          "unit standing there",
          "[factory_move]") {
    World w;
    // The point rounds to (40, 51); its 4x4 landing footprint there takes
    // the walker's cell, and the nearest of the ring 8 cells out is 8 north.
    w.make("walker", 40.5f, 50.5f, "a");
    Unit& l = *w.make("lifter", 40.5f, 70.5f, "l");
    l.push_command(move_to(40.31f, 50.77f, true), true);
    w.sim.tick();
    REQUIRE_FALSE(l.command_queue().empty());
    const UnitCommand& cmd = l.command_queue().front();
    CHECK(cmd.goal_prepared);
    CHECK(cmd.prepared_goal.x == 40.0f);
    CHECK(cmd.prepared_goal.z == 59.0f);
    CHECK(l.order_reservation().held);
    CHECK(w.reserved(40, 57));
    REQUIRE(l.navigator().waypoint());
    CHECK(l.navigator().waypoint()->x == 40.5f);
    CHECK(l.navigator().waypoint()->z == 59.0f);
}

// The point (40.31, 50.77) takes the cells 38-41 by 49-52 for the lifter's 4x4
// landing footprint; the nearest place of the ring 8 cells out is 8 west.
TEST_CASE("A transport's unload settles its goal where it can come down: off a unit standing at "
          "the point, or an islet too small for it",
          "[factory_move]") {
    const std::string there = GENERATE("nothing", "unit", "islet");
    CAPTURE(there);
    World w(there == "islet");
    Unit& l = *w.make("lifter", 20.5f, 50.5f, "l");
    make_transport(l);
    Unit& cargo = *w.make("walker", 20.5f, 56.5f, "c");
    cargo.attach_to_transport(&l, w.sim.entity_registry(), w.state.raw());
    REQUIRE(cargo.transport_id() == l.entity_id());
    if (there == "unit") {
        w.make("walker", 40.5f, 50.5f, "a");
    }
    UnitCommand cmd;
    cmd.type = osc::sim::CommandType::TransportUnload;
    cmd.target_pos = {40.31f, 10.0f, 50.77f};
    l.push_command(cmd, true);
    tick_until([&] { w.sim.tick(); }, "it sets out", 30, [&] { return l.navigator().is_moving(); });
    const f32 x = there == "nothing" ? 40.5f : 32.5f;
    REQUIRE(l.navigator().waypoint());
    CHECK(l.navigator().waypoint()->x == x);
    CHECK(l.navigator().waypoint()->z == 51.0f);
    CHECK(l.order_reservation().held);
    tick_until([&] { w.sim.tick(); }, "it sets its cargo down", 400,
               [&] { return !cargo.transport_id(); });
    CHECK(std::abs(cargo.position().x - x) < 2.0f);
    CHECK(std::abs(cargo.position().z - 51.0f) < 2.0f);
}

TEST_CASE("A transport's pickup settles off ground a structure holds, not off a unit standing "
          "there",
          "[factory_move]") {
    const std::string there = GENERATE("structure", "unit");
    CAPTURE(there);
    World w;
    Unit& l = *w.make("lifter", 20.5f, 50.5f, "l");
    make_transport(l);
    if (there == "structure") {
        w.make("pgen", 40.0f, 50.0f, "p");
    } else {
        w.make("walker", 40.5f, 50.5f, "a");
    }
    for (const f32 x : {36.5f, 44.5f}) {
        UnitCommand load;
        load.type = osc::sim::CommandType::TransportLoad;
        load.target_id = l.entity_id();
        w.make("walker", x, 50.5f, x < 40.0f ? "c1" : "c2")->push_command(load, true);
    }
    tick_until([&] { w.sim.tick(); }, "it sets out", 30, [&] { return l.navigator().is_moving(); });
    // Their centre, (40.5, 50.5), is the lifter's at (40.5, 50.0).
    REQUIRE(l.navigator().waypoint());
    CHECK(l.navigator().waypoint()->x == (there == "structure" ? 32.5f : 40.5f));
    CHECK(l.navigator().waypoint()->z == 50.0f);
}

TEST_CASE("An empty ferry's stop at its beacon settles off the beacon's own cell",
          "[factory_move]") {
    World w;
    Unit& l = *w.make("lifter", 20.5f, 50.5f, "l");
    make_transport(l);
    UnitCommand cmd = move_to(40.31f, 50.77f, false);
    cmd.type = osc::sim::CommandType::Ferry;
    l.push_command(cmd, true);
    tick_until([&] { w.sim.tick(); }, "it sets out", 30, [&] { return l.navigator().is_moving(); });
    REQUIRE(l.navigator().waypoint());
    CHECK(l.navigator().waypoint()->x == 32.5f);
    CHECK(l.navigator().waypoint()->z == 51.0f);
    CHECK(l.order_reservation().held);
}

TEST_CASE("IsMoving is whether the unit's place differs from its last, whatever its navigator does",
          "[factory_move][unit-state]") {
    World w;
    Unit& u = *w.make("walker", 40.5f, 50.5f, "u");
    for (int i = 0; i < 3; ++i) {
        w.sim.tick();
        CHECK(w.holds("u:IsMoving() == false"));
    }

    SECTION("placed elsewhere with no move, it moves for that tick alone") {
        u.set_position({44.5f, 10.0f, 50.5f});
        w.sim.tick();
        REQUIRE(u.position().x == 44.5f);
        REQUIRE_FALSE(u.navigator().is_moving());
        CHECK(w.holds("u:IsMoving() == true"));
        w.sim.tick();
        CHECK(w.holds("u:IsMoving() == false"));
    }
    SECTION("held still with a move under way, it doesn't move") {
        u.set_immobile(true);
        u.push_command(move_to(60.5f, 50.5f, false), true);
        tick_until([&] { w.sim.tick(); }, "its navigator sets out", 10,
                   [&] { return u.navigator().is_moving(); });
        w.sim.tick();
        REQUIRE(u.navigator().is_moving());
        REQUIRE(u.position().x == 40.5f);
        CHECK(w.holds("u:IsMoving() == false"));
        u.set_immobile(false);
        tick_until([&] { w.sim.tick(); }, "let go, it drives", 20,
                   [&] { return u.position().x > 40.5f; });
        CHECK(w.holds("u:IsMoving() == true"));
    }
    SECTION("its move aborted at speed, it moves until it has rolled out") {
        u.push_command(move_to(60.5f, 50.5f, false), true);
        tick_until([&] { w.sim.tick(); }, "it is under way", 60,
                   [&] { return u.position().x > 44.0f; });
        REQUIRE(w.state.do_string("IssueClearCommands({u})").ok());
        int rolled = 0;
        tick_until(
            [&] {
                const f32 before = u.position().x;
                w.sim.tick();
                const bool moved = u.position().x != before;
                rolled += moved && !u.navigator().is_moving() ? 1 : 0;
                CHECK(w.holds(moved ? "u:IsMoving() == true" : "u:IsMoving() == false"));
            },
            "it stands", 60, [&] { return !u.moved_last_tick(); });
        CHECK(rolled > 0);
    }
}

TEST_CASE("IsIdleState is whether a unit has no order, whatever it does without one",
          "[factory_move][unit-state]") {
    World w;
    Unit& b = *w.make("builder", 36.5f, 62.5f, "b");
    const Unit& hurt = *w.make("walker", 38.5f, 62.5f, "hurt");
    w.sim.tick();
    REQUIRE(w.holds("b:IsIdleState() == true"));

    SECTION("a build or a repair with no order leaves it idle") {
        b.set_build_target_id(hurt.entity_id());
        REQUIRE(b.is_building());
        CHECK(w.holds("b:IsIdleState() == true"));
        b.set_build_target_id({});
        b.set_repair_target_id(hurt.entity_id());
        REQUIRE(b.is_repairing());
        CHECK(w.holds("b:IsIdleState() == true"));
    }
    SECTION("a builder with its order isn't idle; what it builds, which has none, is") {
        REQUIRE(w.state.do_string("IssueBuildMobile({b}, {41, 0, 62}, 'pgen', {})").ok());
        CHECK(w.holds("b:IsIdleState() == false"));
        tick_until([&] { w.sim.tick(); }, "the build starts", 300, [&] { return b.is_building(); });
        lua_rawgeti(w.state.raw(), LUA_REGISTRYINDEX,
                    w.sim.entity_registry().find(b.build_target_id())->lua_table_ref());
        lua_setglobal(w.state.raw(), "site");
        CHECK(w.holds("b:IsIdleState() == false"));
        CHECK(w.holds("site:IsBeingBuilt() and site:IsIdleState()"));
        REQUIRE(w.state.do_string("IssueClearCommands({b})").ok());
        CHECK(w.holds("b:IsIdleState() == true"));
    }
}

TEST_CASE("GetNumBuildOrders sums the counts of a unit's build orders, not a build its guard "
          "has taken up",
          "[factory_move][unit-state]") {
    World w;
    lua_State* L = w.state.raw();
    REQUIRE(w.state
                .do_string("return {BlueprintId = 'plant', Categories = {'FACTORY', 'STRUCTURE'},"
                           " Defense = {MaxHealth = 100}, Footprint = {SizeX = 5, SizeZ = 5},"
                           " Economy = {BuildRate = 1, BuildableCategory = {'MOBILE'}},"
                           " Physics = {MotionType = 'RULEUMT_None'}}")
                .ok());
    w.store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
    w.store.expose_to_lua(L);
    lua_pushstring(L, "__osc_unit_script_classes");
    lua_rawget(L, LUA_REGISTRYINDEX);
    lua_pushstring(L, "plant");
    lua_getglobal(L, "Plain");
    lua_rawset(L, -3);
    lua_settop(L, 0);
    REQUIRE(w.state.do_string("all = {__name = 'ALLUNITS'}").ok());
    const auto build = [](osc::sim::CommandType type, const char* bp, int count = 1) {
        UnitCommand c;
        c.type = type;
        c.blueprint_id = bp;
        c.target_pos = {60.0f, 10.0f, 60.0f};
        c.count = c.max_count = count;
        return c;
    };
    using osc::sim::CommandType;

    SECTION("a factory's") {
        Unit& f = *w.make("plant", 35.5f, 71.5f, "f");
        CHECK(w.holds("f:GetNumBuildOrders(all) == 0"));
        f.push_command(build(CommandType::BuildFactory, "walker", 3), true);
        f.push_command(build(CommandType::BuildFactory, "fighter", 2), false);
        f.push_command(build(CommandType::BuildFactory, "walker"), false);
        CHECK(w.holds("f:GetNumBuildOrders(all) == 6"));
    }
    SECTION("an engineer's, but not a build its guard has taken up") {
        Unit& b = *w.make("builder", 36.5f, 62.5f, "b");
        b.push_command(build(CommandType::BuildMobile, "pgen"), true);
        b.push_command(move_to(50.5f, 62.5f, false), false);
        CHECK(w.holds("b:GetNumBuildOrders(all) == 1"));
        UnitCommand taken = build(CommandType::BuildMobile, "pgen");
        taken.from_guard = true;
        UnitCommand guard;
        guard.type = CommandType::Guard;
        b.push_command(taken, true);
        b.push_command(guard, false);
        CHECK(w.holds("b:GetNumBuildOrders(all) == 0"));
    }
}

TEST_CASE("GetGoalPos is where a unit stands with no move, its move's goal, and an aircraft's last "
          "goal",
          "[factory_move]") {
    World w;
    Unit& walker = *w.make("walker", 20.5f, 50.5f, "w");
    Unit& lifter = *w.make("lifter", 20.5f, 90.5f, "l");
    const auto at = [&](const char* unit, const osc::sim::Vector3& v) {
        const std::string pos = std::string(unit) + ":GetNavigator():GetGoalPos()";
        return w.holds("math.abs(" + pos + "[1] - " + std::to_string(v.x) +
                       ") < 1e-4 and math.abs(" + pos + "[3] - " + std::to_string(v.z) +
                       ") < 1e-4");
    };
    CHECK(at("w", walker.position()));
    walker.push_command(move_to(40.31f, 60.77f, false), true);
    tick_until([&] { w.sim.tick(); }, "the walker sets out", 10,
               [&] { return walker.navigator().busy(); });
    w.sim.tick();
    const osc::sim::Vector3 goal = walker.navigator().goal_pos(walker);
    CHECK(std::fabs(goal.x - 40.31f) < 1.0f);
    CHECK(std::fabs(goal.z - 60.77f) < 1.0f);
    CHECK(at("w", goal));
    REQUIRE(w.state.do_string("l:GetNavigator():SetGoal({40.31, 0, 90.77})").ok());
    const osc::sim::Vector3 aim = lifter.navigator().goal_pos(lifter);
    CHECK(std::fabs(aim.x - 40.31f) < 1.0f);
    CHECK(at("l", aim));
}
