// A support commander (REBUILDER) rebuilds the structures its player has it assist: Moho's
// Unit::LookForStructureRebuilder and its guard task's rebuilds. A script's Guard rebuilds
// nothing (tools/moho_probes `rebuild`).

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/footprint.hpp"
#include "lua/lua_state.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/manipulator.hpp"
#include "sim/script_class.hpp"
#include "sim/sim_state.hpp"
#include "sim/state_io.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <memory>
#include <string>
#include <utility>
#include <vector>

using osc::f32;
using osc::sim::CommandType;
using osc::sim::EntityId;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::test::tick_until;

namespace {

/// A support commander on open ground, whose builds make units as the engine's do.
struct Base {
    osc::lua::LuaState lua;
    lua_State* L = lua.raw();
    SimState sim{L, nullptr};
    Unit* commander = nullptr;

    Base() {
        set_up(sim);
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");
        REQUIRE(lua.do_string(R"(
            __blueprints = {
                ueb1101 = { BlueprintId = 'ueb1101', Footprint = { SizeX = 1, SizeZ = 1 },
                            Economy = { BuildTime = 10 } },
                ueb0101 = { BlueprintId = 'ueb0101', Footprint = { SizeX = 1, SizeZ = 1 },
                            Economy = { BuildTime = 10 } },
                ueb0201 = { BlueprintId = 'ueb0201', Footprint = { SizeX = 1, SizeZ = 1 },
                            Economy = { BuildTime = 10 } },
                uel0201 = { BlueprintId = 'uel0201', Economy = { BuildTime = 10 },
                            Physics = { MotionType = 'RULEUMT_Land' } },
                uel0301 = { BlueprintId = 'uel0301',
                            Economy = { BuildableCategory = { 'ueb1101' } } },
            }
        )"));
        lua_pushstring(L, "__osc_create_building_unit");
        lua_pushlightuserdata(L, this);
        lua_pushcclosure(L, &Base::create_building_unit, 1);
        lua_rawset(L, LUA_REGISTRYINDEX);
        commander = builder(0, 40.5f, 40.5f);
        commander->add_category("REBUILDER");
    }

    static void set_up(SimState& sim) {
        osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::vector<osc::u16>(129 * 129, 0));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
    }

    static int create_building_unit(lua_State* L) {
        auto* self = static_cast<Base*>(lua_touserdata(L, lua_upvalueindex(1)));
        Unit* u =
            self->spawn(lua_tostring(L, 1), static_cast<int>(lua_tonumber(L, 2)) - 1,
                        static_cast<f32>(lua_tonumber(L, 3)), static_cast<f32>(lua_tonumber(L, 5)));
        u->set_health(0.0f);
        u->set_fraction_complete(0.0f);
        u->set_is_being_built(true);
        osc::sim::push_entity_key(L, u->entity_id());
        lua_rawgeti(L, LUA_REGISTRYINDEX, u->lua_table_ref());
        return 2;
    }

    Unit* spawn(const std::string& bp, int army, f32 x, f32 z) {
        auto u = std::make_unique<Unit>();
        u->set_blueprint_id(bp);
        u->set_unit_id(bp);
        u->set_army(army);
        u->set_position({x, 0.0f, z});
        u->set_max_health(100.0f);
        u->set_health(100.0f);
        osc::blueprints::UnitFootprints footprints;
        footprints.main.size_x = 1;
        footprints.main.size_z = 1;
        footprints.main.caps = osc::blueprints::occupancy::kLand;
        u->set_footprint_size(1.0f, 1.0f);
        u->set_footprints(footprints);
        Unit* raw = u.get();
        sim.entity_registry().register_entity(std::move(u));
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, static_cast<osc::sim::Entity*>(raw));
        lua_rawset(L, -3);
        raw->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        return raw;
    }

    Unit* structure(const std::string& bp, int army, f32 x, f32 z) {
        Unit* u = spawn(bp, army, x, z);
        u->add_category("STRUCTURE");
        return u;
    }

    Unit* builder(int army, f32 x, f32 z) {
        Unit* u = spawn("uel0301", army, x, z);
        u->set_motion_type("RULEUMT_Land");
        u->set_max_speed(5.0f);
        Unit::Drive drive;
        drive.max_accel = 50.0f;
        u->set_drive(drive);
        u->add_category("ENGINEER");
        u->add_command_cap("RULEUCC_Guard");
        u->set_build_rate(10.0f);
        u->set_max_build_distance(10.0f);
        return u;
    }

    /// A Guard as `player` has it ordered: by a click near `ward`, or by a script.
    void guard(Unit* by, const Unit* ward, bool player, bool clear = true) {
        UnitCommand c;
        c.type = CommandType::Guard;
        c.target_id = ward->entity_id();
        c.target_pos = {ward->position().x + 0.3f, 0.0f, ward->position().z - 0.4f};
        sim.set_human_input_active(player);
        sim.route_command({by->entity_id()}, c, clear);
        sim.set_human_input_active(false);
        sim.tick();
    }

    void tick(int n) {
        for (int t = 0; t < n; ++t) {
            sim.tick();
        }
    }

    /// The live unit of `bp` standing at (x, z), done or not, or null.
    Unit* standing(const std::string& bp, f32 x, f32 z) {
        Unit* found = nullptr;
        sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
            auto& u = static_cast<Unit&>(e);
            if (!u.destroyed() && !u.is_dying() && u.blueprint_id() == bp && u.position().x == x &&
                u.position().z == z) {
                found = &u;
            }
        });
        return found;
    }

    bool done(const std::string& bp, f32 x, f32 z) {
        const Unit* u = standing(bp, x, z);
        return u && !u->is_being_built();
    }

    void rebuilt(const std::string& bp, f32 x, f32 z) {
        tick_until([&] { sim.tick(); }, "the structure stands again", 400,
                   [&] { return done(bp, x, z); });
    }
};

bool guards(const Unit& u) {
    return !u.command_queue().empty() && u.command_queue().front().type == CommandType::Guard;
}

} // namespace

TEST_CASE("A support commander rebuilds a structure its player had it assist, each time it falls",
          "[guard][rebuild]") {
    Base b;
    Unit* pgen = b.structure("ueb1101", 0, 60.5f, 40.5f);
    b.guard(b.commander, pgen, true);
    for (int times = 0; times < 2; ++times) {
        CAPTURE(times);
        b.sim.kill_unit(*b.standing("ueb1101", 60.5f, 40.5f));
        REQUIRE(b.standing("ueb1101", 60.5f, 40.5f) == nullptr);
        b.rebuilt("ueb1101", 60.5f, 40.5f);
        b.tick(1);
        CHECK(guards(*b.commander));
        CHECK(b.commander->command_queue().size() == 1);
        CHECK(b.commander->rebuilds().empty());
    }
}

TEST_CASE("A script's Guard rebuilds nothing", "[guard][rebuild]") {
    Base b;
    Unit* pgen = b.structure("ueb1101", 0, 60.5f, 40.5f);
    b.guard(b.commander, pgen, false);
    b.sim.kill_unit(*pgen);
    b.tick(200);
    CHECK(b.standing("ueb1101", 60.5f, 40.5f) == nullptr);
    CHECK(guards(*b.commander));
}

TEST_CASE("A support commander rebuilds each structure it was ordered to assist, whichever its "
          "Guard is of now",
          "[guard][rebuild]") {
    Base b;
    Unit* near = b.structure("ueb1101", 0, 50.5f, 40.5f);
    Unit* far = b.structure("ueb0101", 0, 80.5f, 40.5f);
    b.guard(b.commander, near, true);
    b.guard(b.commander, far, true, false);
    REQUIRE(b.commander->command_queue().size() == 2);
    b.sim.kill_unit(*far);
    b.rebuilt("ueb0101", 80.5f, 40.5f);
    CHECK(b.commander->command_queue().size() == 2);

    b.sim.kill_unit(*near);
    b.sim.kill_unit(*b.standing("ueb0101", 80.5f, 40.5f));
    b.rebuilt("ueb1101", 50.5f, 40.5f);
    b.rebuilt("ueb0101", 80.5f, 40.5f);
}

TEST_CASE(
    "A support commander waits until a structure's death has played out before it rebuilds it",
    "[guard][rebuild]") {
    Base b;
    Unit* pgen = b.structure("ueb1101", 0, 44.5f, 40.5f);
    b.guard(b.commander, pgen, true);
    b.tick(20);
    pgen->begin_dying();
    b.tick(60);
    CHECK(b.standing("ueb1101", 44.5f, 40.5f) == nullptr);
    CHECK(guards(*b.commander));
    b.sim.entity_registry().destroy(*pgen);
    b.rebuilt("ueb1101", 44.5f, 40.5f);
}

TEST_CASE("A structure upgraded under a support commander's Guard is rebuilt as what it became",
          "[guard][rebuild]") {
    Base b;
    Unit* first = b.structure("ueb1101", 0, 50.5f, 40.5f);
    Unit* factory = b.structure("ueb0101", 0, 60.5f, 40.5f);
    b.guard(b.commander, first, true);
    b.guard(b.commander, factory, true, false);
    b.sim.entity_registry().destroy(*factory);
    Unit* upgraded = b.structure("ueb0201", 0, 60.5f, 40.5f);
    b.commander->retarget_guard(factory->entity_id(), *upgraded);
    b.sim.kill_unit(*upgraded);
    b.rebuilt("ueb0201", 60.5f, 40.5f);
    CHECK(b.standing("ueb0101", 60.5f, 40.5f) == nullptr);
}

TEST_CASE("Only its own army's structures, killed, are rebuilt, and only by a REBUILDER",
          "[guard][rebuild]") {
    Base b;
    SECTION("a tank it guarded") {
        Unit* tank = b.spawn("uel0201", 0, 50.5f, 40.5f);
        tank->set_motion_type("RULEUMT_Land");
        b.guard(b.commander, tank, true);
        b.sim.kill_unit(*tank);
        b.tick(200);
        CHECK(b.standing("uel0201", 50.5f, 40.5f) == nullptr);
    }
    SECTION("an ally's structure") {
        b.sim.set_alliance(0, 1, osc::sim::Alliance::Ally);
        b.sim.set_alliance(1, 0, osc::sim::Alliance::Ally);
        Unit* pgen = b.structure("ueb1101", 1, 50.5f, 40.5f);
        b.guard(b.commander, pgen, true);
        b.sim.kill_unit(*pgen);
        b.tick(200);
        CHECK(b.standing("ueb1101", 50.5f, 40.5f) == nullptr);
    }
    SECTION("a structure taken down, not killed") {
        Unit* pgen = b.structure("ueb1101", 0, 50.5f, 40.5f);
        b.guard(b.commander, pgen, true);
        b.sim.entity_registry().destroy(*pgen);
        b.tick(200);
        CHECK(b.standing("ueb1101", 50.5f, 40.5f) == nullptr);
    }
    SECTION("an engineer's") {
        Unit* pgen = b.structure("ueb1101", 0, 50.5f, 40.5f);
        Unit* engineer = b.builder(0, 45.5f, 45.5f);
        b.guard(engineer, pgen, true);
        b.sim.kill_unit(*pgen);
        b.tick(200);
        CHECK(b.standing("ueb1101", 50.5f, 40.5f) == nullptr);
        CHECK(engineer->command_queue().empty());
    }
}

TEST_CASE("A support commander ordered elsewhere rebuilds nothing it no longer assists",
          "[guard][rebuild]") {
    Base b;
    Unit* pgen = b.structure("ueb1101", 0, 60.5f, 40.5f);
    const Unit* other = b.structure("ueb0101", 0, 40.5f, 60.5f);
    b.guard(b.commander, pgen, true);
    b.sim.kill_unit(*pgen);
    b.guard(b.commander, other, true);
    b.tick(200);
    CHECK(b.standing("ueb1101", 60.5f, 40.5f) == nullptr);
    CHECK(b.commander->rebuilds().empty());
}

TEST_CASE("A support commander's rebuilds survive a save", "[guard][rebuild][save]") {
    Base b;
    Unit* pgen = b.structure("ueb1101", 0, 60.5f, 40.5f);
    b.guard(b.commander, pgen, true);
    pgen->begin_dying();
    REQUIRE(b.commander->rebuilds().size() == 1);
    const auto bytes = osc::sim::save_sim_state(b.sim);

    osc::lua::LuaState lua;
    SimState loaded(lua.raw(), nullptr);
    Base::set_up(loaded);
    const std::string error = osc::sim::load_sim_state(loaded, bytes);
    INFO(error);
    REQUIRE(error.empty());
    const auto* commander =
        static_cast<const Unit*>(loaded.entity_registry().find(b.commander->entity_id()));
    REQUIRE(commander);
    REQUIRE(commander->rebuilds().size() == 1);
    const Unit::Rebuild& kept = commander->rebuilds().front();
    CHECK(kept.blueprint_id == "ueb1101");
    CHECK(kept.at.x == 60.5f);
    CHECK(kept.at.z == 40.5f);
    CHECK(kept.fallen == pgen->entity_id());
    CHECK(commander->command_queue().front().blueprint_id == "ueb1101");
}

TEST_CASE("A support commander's guard of a mobile unit ends with the unit, one of a structure "
          "keeps guarding its place",
          "[guard][guard_end]") {
    const bool mobile = GENERATE(false, true);
    const std::string end = GENERATE("dying", "gone", "gone after a load");
    CAPTURE(mobile, end);
    Base b;
    Unit* ward = b.spawn(mobile ? "uel0201" : "ueb1101", 0, 50.5f, 40.5f);
    if (mobile) {
        ward->set_motion_type("RULEUMT_Land");
    }
    b.guard(b.commander, ward, false);
    b.tick(2);
    REQUIRE(guards(*b.commander));
    if (end == "gone after a load") {
        const auto bytes = osc::sim::save_sim_state(b.sim);
        osc::lua::LuaState lua;
        SimState loaded(lua.raw(), nullptr);
        Base::set_up(loaded);
        const std::string error = osc::sim::load_sim_state(loaded, bytes);
        INFO(error);
        REQUIRE(error.empty());
        auto& registry = loaded.entity_registry();
        registry.destroy(*registry.find(ward->entity_id()));
        const auto* commander = static_cast<const Unit*>(registry.find(b.commander->entity_id()));
        for (int t = 0; t < 10; ++t) {
            loaded.tick();
        }
        CHECK(guards(*commander) == !mobile);
        return;
    }
    if (end == "dying") {
        ward->begin_dying();
    } else {
        b.sim.entity_registry().destroy(*ward);
    }
    b.tick(10);
    CHECK(guards(*b.commander) == !mobile);
}

TEST_CASE("A factory builds on the unit it took from a factory it guards as that one dies or is "
          "taken out of the game, and its guard ends after",
          "[guard][guard_end]") {
    const bool taken_out = GENERATE(false, true);
    CAPTURE(taken_out);
    Base b;
    REQUIRE(b.lua.do_string("__blueprints.ueb0101.Economy.BuildableCategory = { 'MOBILE' }"
                            " __blueprints.uel0201.Categories = { 'MOBILE' }"));
    std::vector<Unit*> factories;
    for (const f32 x : {40.5f, 60.5f}) {
        Unit* factory = b.structure("ueb0101", 0, x, 60.5f);
        factory->add_category("FACTORY");
        factory->add_command_cap("RULEUCC_Guard");
        factory->set_build_rate(10.0f);
        lua_rawgeti(b.L, LUA_REGISTRYINDEX, factory->lua_table_ref());
        lua_setglobal(b.L, "factory");
        REQUIRE(b.lua.do_string("function factory:CheckBuildRestriction() return true end"));
        factories.push_back(factory);
    }
    Unit* ward = factories[0];
    Unit* helper = factories[1];
    UnitCommand build;
    build.type = CommandType::BuildFactory;
    build.blueprint_id = "uel0201";
    build.count = 3;
    build.max_count = 3;
    ward->push_command(build, true);
    b.guard(helper, ward, false);
    tick_until([&] { b.sim.tick(); }, "the helper takes a build", 20,
               [&] { return helper->factory_assist_build() && helper->build_target_id(); });
    const auto* unit =
        static_cast<const Unit*>(b.sim.entity_registry().find(helper->build_target_id()));
    REQUIRE(unit->is_being_built());
    if (taken_out) {
        b.sim.entity_registry().destroy(*ward);
    } else {
        ward->begin_dying();
    }
    b.tick(1);
    CHECK(guards(*helper));
    CHECK(helper->build_target_id() == unit->entity_id());
    tick_until([&] { b.sim.tick(); }, "the unit is built", 400,
               [&] { return !unit->is_being_built(); });
    tick_until([&] { b.sim.tick(); }, "the guard ends", 20,
               [&] { return helper->command_queue().empty(); });
}
