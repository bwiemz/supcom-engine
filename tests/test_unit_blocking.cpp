// Mobile units in a unit's way (roadmap item 4c-3): Moho's COGrid::
// UnitIsBlocked, SweptPathBlockedByUnit and func_IsSourceUnit, which the
// path search and navigator ask.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "blueprints/footprint.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/path_finder.hpp"
#include "sim/sim_state.hpp"
#include "sim/steering.hpp"
#include "sim/unit.hpp"
#include "sim/unit_blocking.hpp"
#include "sim/unit_command.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lua.h>
}

#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using osc::f32;
using osc::u32;
using osc::sim::CommandType;
using osc::sim::EntityId;
using osc::sim::OrientedBox;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::sim::Vector3;
using osc::sim::path::Cell;
using osc::test::tick_until;

namespace {

OrientedBox axis_box(Vector3 c, f32 ex, f32 ey, f32 ez) {
    OrientedBox b;
    b.centre = c;
    b.axis[0] = {1, 0, 0};
    b.axis[1] = {0, 1, 0};
    b.axis[2] = {0, 0, 1};
    b.extent[0] = ex;
    b.extent[1] = ey;
    b.extent[2] = ez;
    return b;
}

/// A box turned `yaw` radians about Y.
OrientedBox turned_box(Vector3 c, f32 ex, f32 ey, f32 ez, f32 yaw) {
    OrientedBox b = axis_box(c, ex, ey, ez);
    b.axis[0] = {std::cos(yaw), 0, -std::sin(yaw)};
    b.axis[2] = {std::sin(yaw), 0, std::cos(yaw)};
    return b;
}

std::unique_ptr<osc::map::Terrain> flat_terrain(u32 size) {
    std::vector<osc::u16> heights(static_cast<size_t>(size + 1) * (size + 1), 1280);
    osc::map::Heightmap hm(size, size, 1.0f / 128.0f, std::move(heights));
    return std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false);
}

/// A sim on a flat map with a 1x1 tank, a 2x2 one and a gunship, each with
/// a collision box from its sizes.
struct World {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    World() {
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 5;
        sim.set_victory_condition("sandbox"); // no commanders here: nobody is eliminated
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        sim.set_terrain(flat_terrain(128));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_game_setup(game);
        lua_State* L = state.raw();
        for (const char* bp : {
                 "{BlueprintId = 'tank', Categories = {'LAND', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 0.8, SizeY = 0.5, SizeZ = 0.8,"
                 " Footprint = {SizeX = 1, SizeZ = 1},"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 4}}",
                 "{BlueprintId = 'bigtank', Categories = {'LAND', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1.8, SizeY = 1, SizeZ = 1.8,"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 4}}",
                 "{BlueprintId = 'fasttank', Categories = {'LAND', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 0.8, SizeY = 0.5, SizeZ = 0.8,"
                 " Footprint = {SizeX = 1, SizeZ = 1},"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 8}}",
                 "{BlueprintId = 'engineer', Categories = {'LAND', 'MOBILE', 'ENGINEER'},"
                 " Defense = {MaxHealth = 100}, SizeX = 0.8, SizeY = 0.5, SizeZ = 0.8,"
                 " Footprint = {SizeX = 1, SizeZ = 1},"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 4}}",
                 "{BlueprintId = 'block', Categories = {'LAND', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeY = 1, SizeZ = 2,"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 4}}",
                 "{BlueprintId = 'gunship', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeY = 1, SizeZ = 2,"
                 " Footprint = {SizeX = 2, SizeZ = 2}, Air = {CanFly = true, MaxAirspeed = 10},"
                 " Physics = {MotionType = 'RULEUMT_Air', Elevation = 10}}",
             }) {
            REQUIRE(state.do_string(std::string("return ") + bp).ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        }
        store.expose_to_lua(L);
        REQUIRE(state
                    .do_string("Plain = setmetatable({}, {__index = moho.unit_methods})"
                               " Plain.__index = Plain")
                    .ok());
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        for (const char* id : {"tank", "fasttank", "bigtank", "block", "engineer", "gunship"}) {
            lua_pushstring(L, id);
            lua_getglobal(L, "Plain");
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0);
    }

    Unit* make(const char* bp, f32 x, f32 z, int army = 1) {
        REQUIRE(state
                    .do_string("made = CreateUnit('" + std::string(bp) + "', " +
                               std::to_string(army) + ", " + std::to_string(x) + ", 10, " +
                               std::to_string(z) + ")")
                    .ok());
        Unit* found = nullptr;
        sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
            const auto& u = static_cast<Unit&>(e);
            if (u.blueprint_id() == bp && u.position().x == x && u.position().z == z)
                found = static_cast<Unit*>(&e);
        });
        REQUIRE(found);
        lua_settop(state.raw(), 0);
        return found;
    }

    const osc::sim::UnitBlockers& blockers() const { return sim.unit_blockers(); }

    Unit* make_builder(f32 x, f32 z) {
        lua_State* L = state.raw();
        for (const char* bp :
             {"{BlueprintId = 'builder', Categories = {'LAND', 'MOBILE', 'ENGINEER'},"
              " Defense = {MaxHealth = 100}, SizeX = 1.8, SizeY = 1, SizeZ = 1.8,"
              " Footprint = {SizeX = 2, SizeZ = 2},"
              " Economy = {BuildableCategory = {'site'}, BuildRate = 5, MaxBuildDistance = 3},"
              " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 4}}",
              "{BlueprintId = 'site', Categories = {'STRUCTURE'}, Defense = {MaxHealth = 100},"
              " SizeX = 1, SizeY = 1, SizeZ = 1, Footprint = {SizeX = 2, SizeZ = 2},"
              " Economy = {BuildTime = 1000}, Physics = {MotionType = 'RULEUMT_None'}}"}) {
            REQUIRE(state.do_string(std::string("return ") + bp).ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        }
        store.expose_to_lua(L);
        REQUIRE(state.do_string("function Plain:CheckBuildRestriction() return true end").ok());
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_rawget(L, LUA_REGISTRYINDEX);
        for (const char* id : {"builder", "site"}) {
            lua_pushstring(L, id);
            lua_getglobal(L, "Plain");
            lua_rawset(L, -3);
        }
        lua_pop(L, 1);
        return make("builder", x, z);
    }
};

UnitCommand order(CommandType type, const Vector3& at) {
    UnitCommand cmd;
    cmd.type = type;
    cmd.target_pos = at;
    cmd.command_id = 77;
    return cmd;
}

UnitCommand order(CommandType type, const Unit& target) {
    UnitCommand cmd = order(type, target.position());
    cmd.target_id = target.entity_id();
    return cmd;
}

} // namespace

TEST_CASE("Box overlap: touching counts, turned boxes are tested on their own axes",
          "[unit_blocking]") {
    const OrientedBox a = axis_box({0, 0, 0}, 1, 1, 1);
    CHECK(osc::sim::boxes_overlap(a, axis_box({1.5f, 0, 0}, 1, 1, 1)));
    CHECK(osc::sim::boxes_overlap(a, axis_box({2.0f, 0, 0}, 1, 1, 1))); // touching
    CHECK_FALSE(osc::sim::boxes_overlap(a, axis_box({2.01f, 0, 0}, 1, 1, 1)));
    // Turned 45 degrees, its corner reaches sqrt(2) out: their bounds
    // overlap at 2.3 apart, the boxes don't.
    const OrientedBox t = turned_box({2.3f, 0, 2.3f}, 1, 1, 1, 0.785398f);
    CHECK_FALSE(osc::sim::boxes_overlap(a, t));
    CHECK(osc::sim::boxes_overlap(a, turned_box({2.3f, 0, 0}, 1, 1, 1, 0.785398f)));

    CHECK(osc::sim::box_sphere_overlap(a, {2.0f, 0, 0}, 1.0f));          // touching
    CHECK_FALSE(osc::sim::box_sphere_overlap(a, {2.0f, 0, 2.0f}, 1.0f)); // past the corner
    CHECK(osc::sim::box_sphere_overlap(a, {1.6f, 0, 1.6f}, 1.0f));
}

TEST_CASE("func_IsSourceUnit: whom a unit ignores, planning (1) and as a leader (2)",
          "[unit_blocking]") {
    World w;
    Unit& owner = *w.make("tank", 20.5f, 20.5f);
    Unit& other = *w.make("tank", 22.5f, 20.5f);
    Unit& flier = *w.make("gunship", 24.0f, 20.0f);
    w.sim.tick(); // positions noted: nothing has moved
    using osc::sim::is_source_unit;
    CHECK(is_source_unit(2, owner, owner));
    CHECK_FALSE(is_source_unit(2, owner, other));
    CHECK(is_source_unit(2, owner, flier)); // another layer
    // Planning, an idle unit counts unless the owner outranks it (here the
    // lower id goes first: they tie on everything else).
    CHECK(is_source_unit(1, owner, other) == osc::sim::outranks(owner, other));
    CHECK(is_source_unit(1, other, owner) == osc::sim::outranks(other, owner));
    CHECK(is_source_unit(1, owner, other) != is_source_unit(1, other, owner));
    // One that moved over the last tick doesn't count planning; a leader
    // minds it.
    other.set_position({23.5f, other.position().y, 20.5f});
    w.sim.tick();
    REQUIRE(other.moved_last_tick());
    CHECK(is_source_unit(1, owner, other));
    CHECK_FALSE(is_source_unit(2, owner, other));
    // Carried, or made by the upgrading owner, it is ignored.
    other.set_unit_state("Attached", true);
    CHECK(is_source_unit(2, owner, other));
    other.set_unit_state("Attached", false);
    other.set_creator_id(owner.entity_id());
    owner.set_unit_state("Upgrading", true);
    CHECK(is_source_unit(2, owner, other));
}

TEST_CASE("UnitIsBlocked: a still unit blocks the cells its box reaches; a flier and a far "
          "unit don't",
          "[unit_blocking]") {
    World w;
    Unit& owner = *w.make("tank", 10.5f, 10.5f);
    Unit& parked = *w.make("bigtank", 30.0f, 30.0f); // footprint 29..31
    w.make("gunship", 50.0f, 50.0f);
    w.sim.tick();
    w.sim.tick();
    const EntityId id = owner.entity_id();
    REQUIRE_FALSE(parked.moved_last_tick());
    // A leader minds it at every cell its box (0.9 each way) reaches.
    CHECK(w.blockers().unit_blocked(id, Cell{29, 29}, 2));
    CHECK(w.blockers().unit_blocked(id, Cell{30, 30}, 2));
    CHECK_FALSE(w.blockers().unit_blocked(id, Cell{32, 30}, 2));
    CHECK_FALSE(w.blockers().unit_blocked(id, Cell{10, 10}, 2));
    CHECK_FALSE(w.blockers().unit_blocked(id, Cell{50, 50}, 2)); // in the air
    // At a world point: the cell a 1x1 footprint centred there takes.
    CHECK(w.blockers().unit_blocked_at(id, 30.5f, 30.5f, 2));
    // Planning, the bigger one outranks a 1x1 tank, so it counts.
    CHECK(osc::sim::outranks(parked, owner));
    CHECK(w.blockers().unit_blocked(id, Cell{30, 30}, 1));
    // The same unit seen by the bigger one: the 1x1 tank is outranked, and
    // planning ignores it; a leader doesn't.
    CHECK_FALSE(w.blockers().unit_blocked(parked.entity_id(), Cell{10, 10}, 1));
    CHECK(w.blockers().unit_blocked(parked.entity_id(), Cell{10, 10}, 2));
}

TEST_CASE("UnitIsBlocked sees a box as far as it reaches turned, and stretched by a quaternion "
          "off unit length",
          "[unit_blocking]") {
    World w;
    Unit& owner = *w.make("tank", 10.5f, 10.5f);
    Unit& parked = *w.make("bigtank", 30.0f, 30.0f);
    w.sim.tick();
    w.sim.tick();
    const EntityId id = owner.entity_id();
    // Turned 45 degrees, its corner (0.9 * sqrt 2 = 1.27 out) reaches the
    // next cell along x.
    const f32 half = std::sqrt(0.5f);
    parked.set_orientation({0.0f, std::sin(0.3926991f), 0.0f, std::cos(0.3926991f)});
    parked.place_now();
    CHECK(w.blockers().unit_blocked(id, Cell{31, 30}, 2));
    CHECK_FALSE(w.blockers().unit_blocked(id, Cell{32, 30}, 2));
    // A script's quaternion of length 2 stretches the box sevenfold along x
    // and z (the rotation formula assumes unit length): 6.3 out, far past
    // the shape's own reach, as far as the grid's COLLIDER_REACH looks.
    parked.set_orientation({0.0f, 2.0f, 0.0f, 0.0f});
    parked.place_now();
    CHECK(w.blockers().unit_blocked(id, Cell{35, 30}, 2));
    CHECK_FALSE(w.blockers().unit_blocked(id, Cell{37, 30}, 2));
    parked.set_orientation({0.0f, half, 0.0f, half});
    parked.place_now();
    CHECK_FALSE(w.blockers().unit_blocked(id, Cell{35, 30}, 2));
    // A NaN (a script's normalized zero vector) puts its box in no collision cell.
    parked.set_orientation({std::nanf(""), 0.0f, 0.0f, 1.0f});
    parked.place_now();
    CHECK_FALSE(w.blockers().unit_blocked(id, Cell{30, 30}, 2));
}

TEST_CASE("SweptPathBlockedByUnit: a unit across the way blocks it; beside it, not",
          "[unit_blocking]") {
    World w;
    Unit& owner = *w.make("tank", 10.5f, 10.5f);
    w.make("bigtank", 30.0f, 30.0f);
    w.sim.tick();
    w.sim.tick();
    const EntityId id = owner.entity_id();
    using osc::sim::path::WorldPoint;
    CHECK(w.blockers().swept_blocked(id, WorldPoint{20, 0, 30}, WorldPoint{40, 0, 30}, 2));
    // 3 to the side: the box (0.9 each way) and the sweep (0.44 each way)
    // stay apart.
    CHECK_FALSE(w.blockers().swept_blocked(id, WorldPoint{20, 0, 33}, WorldPoint{40, 0, 33}, 2));
    // Stopping short of it.
    CHECK_FALSE(w.blockers().swept_blocked(id, WorldPoint{20, 0, 30}, WorldPoint{28, 0, 30}, 2));
    // No way at all.
    CHECK_FALSE(w.blockers().swept_blocked(id, WorldPoint{30, 0, 30}, WorldPoint{30, 0, 30}, 2));
}

TEST_CASE("A search minds mobile units only past its first: a leader's goes round one",
          "[unit_blocking]") {
    World w;
    Unit& owner = *w.make("tank", 10.5f, 10.5f);
    w.make("bigtank", 30.0f, 30.0f);
    w.sim.tick();
    w.sim.tick();
    osc::sim::path::PathWorld world{
        w.sim.terrain(), &w.sim.occupancy(), {0, 0, 128, 128}, false, 100000};
    world.blockers = &w.sim.unit_blockers();
    world.owner = owner.entity_id();
    osc::sim::path::PathFinder finder;
    finder.set_unit(owner.footprint(), 0, false);
    finder.prepare(world, osc::sim::path::SearchType::None, Cell{10, 10}, 10.5f, 10.5f);
    CHECK(finder.can_traverse(Cell{30, 30}));
    finder.prepare(world, osc::sim::path::SearchType::Leader, Cell{10, 10}, 10.5f, 10.5f);
    CHECK_FALSE(finder.can_traverse(Cell{30, 30}));
    CHECK(finder.can_traverse(Cell{35, 30}));
}

namespace {

/// Give `u` an order of `type` (at the head, the queue cleared).
void order(Unit& u, osc::sim::CommandType type, u32 command_id, bool formed, EntityId target = {}) {
    osc::sim::UnitCommand cmd;
    cmd.type = type;
    cmd.command_id = command_id;
    cmd.formed = formed;
    cmd.target_id = target;
    cmd.target_pos = u.position();
    u.push_command(cmd, true);
}

} // namespace

TEST_CASE("Formation layers: one formation order's slots, and a unit's guards (no engineers)",
          "[unit_blocking]") {
    World w;
    using osc::sim::CommandType;
    using osc::sim::formation_layer;
    using osc::sim::same_formation_layer;
    Unit& a = *w.make("tank", 10.5f, 10.5f);
    Unit& b = *w.make("tank", 12.5f, 10.5f);
    Unit& c = *w.make("tank", 14.5f, 10.5f);
    Unit& guarded = *w.make("bigtank", 30.0f, 30.0f);
    Unit& g1 = *w.make("tank", 20.5f, 20.5f);
    Unit& g2 = *w.make("tank", 22.5f, 20.5f);
    Unit& eng = *w.make("engineer", 24.5f, 20.5f);
    CHECK(formation_layer(a) == 0); // no orders
    order(a, CommandType::Move, 7, true);
    order(b, CommandType::Move, 7, true);
    order(c, CommandType::Move, 7, false); // the same order, not laid out
    CHECK(formation_layer(a) != 0);
    CHECK(same_formation_layer(a, b));
    CHECK_FALSE(same_formation_layer(a, c));
    // Attacking, it leaves the formation's exemptions.
    b.set_unit_state("Attacking", true);
    CHECK_FALSE(same_formation_layer(a, b));
    b.set_unit_state("Attacking", false);
    // A unit's guards share its guard formation; an engineer guards alone.
    order(g1, CommandType::Guard, 11, false, guarded.entity_id());
    order(g2, CommandType::Guard, 12, false, guarded.entity_id());
    order(eng, CommandType::Guard, 13, false, guarded.entity_id());
    CHECK(same_formation_layer(g1, g2));
    CHECK(formation_layer(eng) == 0);
    // An ally's guard of the same unit is in its own army's formation.
    Unit& ally = *w.make("tank", 26.5f, 20.5f, 2);
    order(ally, CommandType::Guard, 14, false, guarded.entity_id());
    CHECK(formation_layer(ally) == formation_layer(g1));
    CHECK_FALSE(same_formation_layer(g1, ally));
    CHECK_FALSE(same_formation_layer(g1, a));
}

TEST_CASE("A dead unit's guards and the guards of the unit with its Moho id are two formations",
          "[unit_blocking][ids]") {
    World w;
    Unit& g1 = *w.make("tank", 20.5f, 20.5f);
    Unit& g2 = *w.make("tank", 22.5f, 20.5f);
    order(g1, osc::sim::CommandType::Guard, 11, false, EntityId::of(7, 1));
    order(g2, osc::sim::CommandType::Guard, 12, false, EntityId::of(7, 2));
    CHECK_FALSE(osc::sim::same_formation_layer(g1, g2));
}

TEST_CASE("Units in one formation don't block each other's way", "[unit_blocking]") {
    World w;
    using osc::sim::CommandType;
    Unit& owner = *w.make("tank", 10.5f, 10.5f);
    Unit& parked = *w.make("bigtank", 30.0f, 30.0f);
    w.sim.tick();
    w.sim.tick();
    const EntityId id = owner.entity_id();
    order(owner, CommandType::Move, 21, true);
    order(parked, CommandType::Move, 21, true);
    CHECK_FALSE(w.blockers().unit_blocked(id, Cell{30, 30}, 2));
    using osc::sim::path::WorldPoint;
    CHECK_FALSE(w.blockers().swept_blocked(id, WorldPoint{20, 0, 30}, WorldPoint{40, 0, 30}, 2));
    order(parked, CommandType::Move, 22, true); // another formation
    CHECK(w.blockers().unit_blocked(id, Cell{30, 30}, 2));
    CHECK(w.blockers().swept_blocked(id, WorldPoint{20, 0, 30}, WorldPoint{40, 0, 30}, 2));
}

TEST_CASE("Head-on, the one the other comes at makes for beside the other, on its own side, "
          "and the other stops",
          "[unit_blocking]") {
    using osc::sim::CommandType;
    World w;
    Unit& a = *w.make("tank", 20.5f, 64.5f);
    Unit& b = *w.make("tank", 100.5f, 64.0f); // half a unit to -z
    const auto go = [](Unit& u, f32 x, f32 z) {
        osc::sim::UnitCommand cmd;
        cmd.type = CommandType::Move;
        cmd.command_id = 41;
        cmd.target_pos = {x, 10.0f, z};
        u.push_command(cmd, true);
    };
    go(a, 100.5f, 64.5f);
    go(b, 20.5f, 64.0f);
    // Retail's resolution (0x0059DA00): meeting head-on, the point is the
    // other's position plus its side axis toward the one stepping aside.
    const Unit* stepper = nullptr;
    const Unit* other = nullptr;
    osc::sim::Vector3 point{}, other_at{};
    bool other_held = false;
    tick_until([&] { w.sim.tick(); }, "one of them steps aside", 400,
               [&] {
                   for (Unit* u : {&a, &b}) {
                       if (!u->navigator().sidestepping() || !u->navigator().waypoint()) {
                           continue;
                       }
                       stepper = u;
                       other = u == &a ? &b : &a;
                       point = *u->navigator().waypoint();
                       other_at = other->position();
                       other_held = other->navigator().holding();
                       break;
                   }
                   return stepper != nullptr;
               });
    INFO("point " << point.x << ", " << point.z << "; other at " << other_at.x << ", "
                  << other_at.z);
    CHECK(std::abs(point.x - other_at.x) < 1.0f); // beside it, not ahead
    CHECK((point.z - other_at.z) * (stepper->position().z - other_at.z) > 0); // its own side
    CHECK(other_held);
}

TEST_CASE("Overtaking in one formation, the slower unit isn't stopped for the faster",
          "[unit_blocking]") {
    using osc::sim::CommandType;
    // A fast tank comes up behind a slow one on its line, both going north;
    // whether the slow one is ever held for it.
    const auto slow_held = [](bool formed) {
        World w;
        Unit& slow = *w.make("tank", 64.5f, 20.5f);
        Unit& fast = *w.make("fasttank", 64.5f, 12.5f);
        const auto go = [&](Unit& u, f32 z) {
            osc::sim::UnitCommand cmd;
            cmd.type = CommandType::Move;
            cmd.command_id = 31;
            cmd.formed = formed;
            cmd.target_pos = {64.5f, 10.0f, z};
            u.push_command(cmd, true);
        };
        go(slow, 60.5f);
        go(fast, 100.5f);
        bool held = false;
        for (int t = 0; t < 200; ++t) {
            w.sim.tick();
            held = held || slow.navigator().holding();
        }
        return held;
    };
    CHECK(slow_held(false)); // the steering stops it for the overtaker
    CHECK_FALSE(slow_held(true));
}

TEST_CASE("A blocking test offers the units of the collision cells its box covers: one touching "
          "it on a cell's edge is not seen, one touching it inside a cell is",
          "[unit_blocking]") {
    const bool cells = GENERATE(true, false);
    const bool on_edge = GENERATE(true, false);
    CAPTURE(cells, on_edge);
    World w;
    if (cells) {
        w.sim.build_spatial_grid();
    }
    Unit& mover = *w.make("tank", 20.5f, 20.5f);
    const osc::i16 x = on_edge ? 8 : 7;
    w.make("block", static_cast<f32>(x) - 1.0f, 30.5f);
    w.sim.tick();
    w.sim.tick();
    REQUIRE(w.sim.entity_registry().collision_cells().initialized() == cells);
    CHECK(osc::sim::can_move_at(w.sim, mover, x, 30) == on_edge);
    CHECK(w.blockers().unit_blocked(mover.entity_id(), Cell{x, 30}, 2) == !on_edge);
}

TEST_CASE("UnitBlockers' cell lookup leaves out unregistered graveyard units, and doesn't wrap at "
          "the map's edge",
          "[unit_blocking]") {
    World w;
    w.sim.build_spatial_grid();
    Unit& owner = *w.make("tank", 10.5f, 10.5f);
    Unit& grave = *w.make("bigtank", 30.0f, 30.0f);
    w.make("bigtank", 0.5f, 50.0f);
    w.make("bigtank", 127.5f, 50.0f);
    w.sim.tick();
    w.sim.tick();
    const EntityId id = owner.entity_id();

    // Unregistered graveyard unit stays in CollisionCells until collect_garbage(), yet must not
    // block unit_blocked or swept_blocked.
    using osc::sim::path::WorldPoint;
    REQUIRE(w.blockers().unit_blocked(id, Cell{30, 30}, 2));
    REQUIRE(w.blockers().swept_blocked(id, WorldPoint{20, 0, 30}, WorldPoint{40, 0, 30}, 2));
    w.sim.entity_registry().unregister_entity(grave.entity_id());
    CHECK_FALSE(w.blockers().unit_blocked(id, Cell{30, 30}, 2));
    CHECK_FALSE(w.blockers().swept_blocked(id, WorldPoint{20, 0, 30}, WorldPoint{40, 0, 30}, 2));

    CHECK(w.blockers().unit_blocked(id, Cell{0, 50}, 2));
    CHECK(w.blockers().unit_blocked(id, Cell{127, 50}, 2));
    CHECK_FALSE(w.blockers().unit_blocked(id, Cell{0, 54}, 2));
}

TEST_CASE("units_meeting_sphere takes a unit whose box reaches into the sphere, not one it touches",
          "[unit_blocking]") {
    const f32 off = GENERATE(2.5f, 4.5f);
    CAPTURE(off);
    World w;
    Unit& tank = *w.make("tank", 40.0f, 40.0f);
    w.sim.tick();
    const Vector3& p = tank.position();
    const Vector3 c{p.x + off, p.y + 0.25f, p.z};
    const f32 gap = off - 0.4f;
    const auto met = [&](f32 r) {
        for (const osc::sim::Entity* e : osc::sim::units_meeting_sphere(w.sim, c, r)) {
            if (e == &tank) {
                return true;
            }
        }
        return false;
    };
    CHECK(met(std::nextafter(gap, 10.0f)));
    CHECK_FALSE(met(gap));
}

TEST_CASE("units_meeting_sphere catches r > 3 inner-box corners and collide_surface short-circuits "
          "on same_order",
          "[unit_blocking]") {
    World w;
    // tank half-extent is 0.4: at (57.3, 57.3) its box [56.9, 57.7] overlaps the r=10 inner box
    // [42.93, 57.07] even though XZ center distance is sqrt(7.3^2 + 7.3^2) = 10.32 > 10.
    Unit& corner = *w.make("tank", 57.3f, 57.3f);
    Unit& far_tank = *w.make("tank", 65.0f, 65.0f);
    // Registered in exact unit_cells_ visit order: other1, ally (same_order), other2.
    Unit& other1 = *w.make("tank", 30.6f, 30.5f);
    Unit& ally = *w.make("tank", 30.55f, 30.5f);
    Unit& other2 = *w.make("tank", 30.4f, 30.5f);
    Unit& owner = *w.make("tank", 30.5f, 30.5f);
    w.sim.tick();
    w.sim.tick();

    const auto met = osc::sim::units_meeting_sphere(w.sim, {50.0f, 10.0f, 50.0f}, 10.0f);
    const auto has = [&](const Unit& u) {
        for (const osc::sim::Entity* e : met) {
            if (e == &u) return true;
        }
        return false;
    };
    CHECK(has(corner));
    CHECK_FALSE(has(far_tank));

    order(owner, osc::sim::CommandType::Move, 77, false);
    order(ally, osc::sim::CommandType::Move, 77, false);
    order(other1, osc::sim::CommandType::Move, 81, false);
    order(other2, osc::sim::CommandType::Move, 82, false);
    // Re-stack them after settling ticks (which separate overlapping units) so all three overlap
    // owner's box at the moment collide_surface() runs.
    other1.set_position({30.6f, 10.0f, 30.5f});
    ally.set_position({30.55f, 10.0f, 30.5f});
    other2.set_position({30.4f, 10.0f, 30.5f});
    owner.set_position({30.5f, 10.0f, 30.5f});
    for (Unit* u : {&owner, &other1, &ally, &other2}) {
        u->place_now();
        u->set_average_density(1.0f);
        u->set_pushed(false);
        u->set_motion_velocity({0.0f, 0.0f, 0.0f});
    }
    owner.set_motion_velocity({0.2f, 0.0f, 0.0f});
    osc::sim::collide_surface(w.sim.entity_registry(), w.state.raw(), w.sim.random(), owner,
                              w.sim.tick_count(), true);

    CHECK(other1.pushed());
    CHECK_FALSE(ally.pushed());
    CHECK_FALSE(other2.pushed());
}

TEST_CASE("A unit a move task drives gives way to a smaller one standing still, and one that "
          "attacks, patrols or follows what it guards doesn't",
          "[unit_blocking][steering]") {
    struct Row {
        const char* order;
        bool moving;
    };
    const Row row =
        GENERATE(Row{"move", true}, Row{"a walk to its build site", true}, Row{"attack", false},
                 Row{"patrol", false}, Row{"attack-move", false}, Row{"a guard's follow", false});
    CAPTURE(row.order);
    const std::string kind = row.order;
    World w;
    const Unit& standing = *w.make("tank", 20.5f, 40.5f);
    Unit& driven = kind == "a walk to its build site" ? *w.make_builder(20.0f, 20.0f)
                                                      : *w.make("bigtank", 20.0f, 20.0f);
    REQUIRE(osc::sim::outranks(driven, standing));
    const Vector3 there{90.0f, 10.0f, 20.0f};
    if (kind == "move") {
        driven.push_command(order(CommandType::Move, there), true);
    } else if (kind == "a walk to its build site") {
        UnitCommand build = order(CommandType::BuildMobile, there);
        build.blueprint_id = "site";
        driven.push_command(build, true);
    } else if (kind == "attack") {
        driven.add_category("DIRECTFIRE");
        driven.push_command(order(CommandType::Attack, *w.make("tank", 90.5f, 20.5f, 2)), true);
    } else if (kind == "patrol") {
        driven.push_command(order(CommandType::Patrol, there), true);
    } else if (kind == "attack-move") {
        driven.push_command(order(CommandType::AggressiveMove, there), true);
    } else {
        driven.push_command(order(CommandType::Guard, *w.make("tank", 90.5f, 20.5f)), true);
    }
    tick_until([&] { w.sim.tick(); }, "it is on its way", 10,
               [&] { return driven.navigator().busy(); });
    w.sim.tick();
    REQUIRE(driven.navigator().busy());
    REQUIRE(driven.command_queue().size() == 1);
    CHECK(osc::sim::outranks(standing, driven) == row.moving);
    CHECK(osc::sim::outranks(driven, standing) == !row.moving);

    driven.navigator().abort_move();
    CHECK_FALSE(osc::sim::outranks(standing, driven));
    CHECK(osc::sim::outranks(driven, standing));
}

TEST_CASE("Of an order that walks its unit to its work only the walk counts as a move",
          "[unit_blocking][steering]") {
    struct Row {
        const char* phase;
        CommandType type;
        void (*set)(UnitCommand&);
        bool moving;
    };
    const Row row = GENERATE(
        Row{"a move not begun", CommandType::Move, [](UnitCommand& c) { c.begun = false; }, false},
        Row{"build, before its walk", CommandType::BuildMobile, [](UnitCommand&) {}, false},
        Row{"build, walking", CommandType::BuildMobile, [](UnitCommand& c) { c.approached = true; },
            true},
        Row{"build, at its site", CommandType::BuildMobile,
            [](UnitCommand& c) { c.approached = c.reached = true; }, false},
        Row{"build, walking to a wreck on its site", CommandType::BuildMobile,
            [](UnitCommand& c) {
                c.clearing_prop_id = EntityId::of(9, 1);
                c.clearing_approached = true;
            },
            true},
        Row{"repair, on what its patrol left it", CommandType::Repair, [](UnitCommand&) {}, false},
        Row{"repair, walking", CommandType::Repair, [](UnitCommand& c) { c.approached = true; },
            true},
        Row{"repair, there", CommandType::Repair,
            [](UnitCommand& c) { c.approached = c.reached = true; }, false},
        Row{"reclaim, before its walk", CommandType::Reclaim, [](UnitCommand&) {}, false},
        Row{"reclaim, walking", CommandType::Reclaim, [](UnitCommand& c) { c.approached = true; },
            true},
        Row{"capture, before its walk", CommandType::Capture, [](UnitCommand&) {}, false},
        Row{"capture, walking", CommandType::Capture, [](UnitCommand& c) { c.approached = true; },
            true},
        Row{"sacrifice, walking", CommandType::Sacrifice,
            [](UnitCommand& c) { c.approached = true; }, true},
        Row{"sacrifice, giving itself", CommandType::Sacrifice,
            [](UnitCommand& c) { c.approached = c.started = true; }, false},
        Row{"load", CommandType::TransportLoad, [](UnitCommand&) {}, true},
        Row{"unload", CommandType::TransportUnload, [](UnitCommand&) {}, true},
        Row{"ferry", CommandType::Ferry, [](UnitCommand&) {}, true},
        Row{"wait for a ferry", CommandType::WaitForFerry, [](UnitCommand&) {}, true},
        Row{"assist-move", CommandType::AssistMove, [](UnitCommand&) {}, true},
        Row{"overcharge", CommandType::Overcharge, [](UnitCommand&) {}, false},
        Row{"tactical launch", CommandType::Tactical, [](UnitCommand&) {}, false},
        Row{"script", CommandType::Script, [](UnitCommand&) {}, false});
    CAPTURE(row.phase);
    World w;
    const Unit& standing = *w.make("tank", 20.5f, 40.5f);
    const Unit& target = *w.make("tank", 90.5f, 40.5f, 2);
    Unit& driven = *w.make("bigtank", 20.0f, 20.0f);
    UnitCommand cmd = order(row.type, target);
    cmd.begun = true;
    row.set(cmd);
    driven.push_command(cmd, true);
    CHECK(osc::sim::outranks(driven, standing));
    driven.navigator().set_goal({90.0f, 10.0f, 20.0f});
    REQUIRE(driven.navigator().busy());
    CHECK(osc::sim::outranks(standing, driven) == row.moving);
}

TEST_CASE("The path speculator's key of a unit's state tells a move from an attack on the same way",
          "[unit_blocking][steering]") {
    World w;
    Unit& driven = *w.make("bigtank", 20.0f, 20.0f);
    UnitCommand cmd = order(CommandType::Move, {90.0f, 10.0f, 20.0f});
    cmd.begun = true;
    driven.push_command(cmd, true);
    const auto keys = [&] {
        const EntityId id = driven.entity_id();
        driven.commands_with_id(77).front()->type = CommandType::Move;
        const auto move = w.blockers().owner_fingerprint(id);
        driven.commands_with_id(77).front()->type = CommandType::Attack;
        return std::pair{move, w.blockers().owner_fingerprint(id)};
    };
    const auto [idle_move, idle_attack] = keys();
    CHECK(idle_move == idle_attack);
    driven.navigator().set_goal({90.0f, 10.0f, 20.0f});
    const auto [move, attack] = keys();
    CHECK(move != attack);
    driven.set_orientation({0.0f, 1.0f, 0.0f, 0.0f});
    driven.advance_coords();
    CHECK(keys().first != move);
}

namespace {

osc::sim::CollisionShape box_shape(f32 half_x, f32 half_y, f32 half_z) {
    osc::sim::CollisionShape s;
    s.type = osc::sim::CollisionShapeType::BOX;
    s.sx = half_x;
    s.sy = half_y;
    s.sz = half_z;
    return s;
}

} // namespace

TEST_CASE("units_meeting_sphere's inner box meets a unit's box by its corners' bounds",
          "[unit_blocking][corners]") {
    World w;
    Unit& u = *w.make("tank", 66.7f, 40.0f);
    u.set_collision_shape(box_shape(2.7f, 0.5f, 2.7f));
    const Vector3 p = u.position();
    REQUIRE(p.x == 66.7f);
    const f32 r = 10.0f;
    const f32 inner = r * 0.70700002f;
    // The box's centre less its half-extent; its corners' bounds begin at 64.
    const f32 short_of = 66.7f - 2.7f;
    REQUIRE(short_of < 64.0f);
    const auto edge_at = [inner](f32 x) {
        f32 cx = x - inner;
        for (int i = 0; i < 64 && cx + inner != x; ++i) {
            cx = std::nextafter(cx, cx + inner < x ? 1000.0f : -1000.0f);
        }
        REQUIRE(cx + inner == x);
        return cx;
    };
    const auto met = [&](f32 cx) {
        const Vector3 c{cx, p.y + 0.5f + (inner - 0.1f), (p.z - 2.7f) - (inner - 0.1f)};
        for (const osc::sim::Entity* e : osc::sim::units_meeting_sphere(w.sim, c, r)) {
            if (e == &u) {
                return true;
            }
        }
        return false;
    };
    CHECK(met(edge_at(64.0f)));
    CHECK_FALSE(met(edge_at(short_of)));
}

TEST_CASE("A swept path's box is turned across its way as Moho's MultQuadVec turns it",
          "[unit_blocking][corners]") {
    using osc::sim::path::WorldPoint;
    World w;
    const Unit& owner = *w.make("tank", 60.5f, 60.5f);
    Unit& side = *w.make("tank", 2.0f, 15.0f);
    // A box 0.25 each way whose near side is where a cross axis of exactly (1, 0, 0) would end
    // a sweep along z at x = 0.6.
    const f32 square_end = 0.6f + owner.size_x() * 0.55555558f;
    side.set_position({1.29444456f, side.position().y, 15.0f});
    side.place_now();
    side.set_collision_shape(box_shape(0.25f, 0.25f, 0.25f));
    Vector3 lo;
    Vector3 hi;
    REQUIRE(side.cached_world_aabb(lo, hi));
    REQUIRE(lo.x == square_end);
    const f32 y = side.position().y;
    CHECK_FALSE(w.blockers().swept_blocked(owner.entity_id(), WorldPoint{0.6f, y, 10.0f},
                                           WorldPoint{0.6f, y, 20.0f}, 2));
    CHECK(w.blockers().swept_blocked(owner.entity_id(), WorldPoint{0.7f, y, 10.0f},
                                     WorldPoint{0.7f, y, 20.0f}, 2));
}
