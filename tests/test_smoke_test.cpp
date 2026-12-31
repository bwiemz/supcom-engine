#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include "blueprints/blueprint_store.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "lua/smoke_test.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "lua/sim_sync.hpp"
#include "sim/army_brain.hpp"
#include "sim/sim_random.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/manipulator.hpp"
#include "sim/weapon.hpp"
#include "sim/flight_math.hpp"
#include "sim/platoon.hpp"
#include "sim/projectile.hpp"
#include "sim/script_class.hpp"
#include "sim/entity_registry.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lua.h>
}

#include <cmath>
#include <memory>
#include <tuple>
#include <vector>

using osc::test::tick_until;

TEST_CASE("SmokeTestHarness records and deduplicates entries", "[smoke]") {
    osc::lua::SmokeTestHarness harness;

    harness.record(osc::lua::SmokeCategory::MissingGlobal, "FooFunc", "test.lua:10");
    harness.record(osc::lua::SmokeCategory::MissingGlobal, "FooFunc", "test.lua:20");
    harness.record(osc::lua::SmokeCategory::MissingMethod, "unit.BarMethod", "unit.lua:5");
    harness.record(osc::lua::SmokeCategory::PcallError, "attempt to index nil", "sim.lua:99");

    auto report = harness.generate_report();

    // 3 unique entries (FooFunc deduplicated)
    REQUIRE(report.size() == 3);

    // Find the FooFunc entry — count should be 2
    bool found_foo = false;
    for (auto& e : report) {
        if (e.name == "FooFunc") {
            REQUIRE(e.category == osc::lua::SmokeCategory::MissingGlobal);
            REQUIRE(e.count == 2);
            REQUIRE(e.first_location == "test.lua:10");
            found_foo = true;
        }
    }
    REQUIRE(found_foo);
}

TEST_CASE("SmokeTestHarness total_count sums all occurrences", "[smoke]") {
    osc::lua::SmokeTestHarness harness;
    harness.record(osc::lua::SmokeCategory::MissingGlobal, "A", "a.lua:1");
    harness.record(osc::lua::SmokeCategory::MissingGlobal, "A", "a.lua:2");
    harness.record(osc::lua::SmokeCategory::MissingMethod, "B", "b.lua:1");
    REQUIRE(harness.total_count() == 3);
}

TEST_CASE("SmokeTestHarness intercepts missing globals", "[smoke]") {
    osc::lua::LuaState state;
    osc::lua::SmokeTestHarness harness;
    harness.install_global_interceptor(state.raw());

    // Access a global that doesn't exist - should be logged, return nil
    auto result = state.do_string("local x = SomeMissingGlobal\nreturn type(x)");
    REQUIRE(result.ok());

    // Check that the missing access was recorded
    auto report = harness.generate_report();
    bool found = false;
    for (auto& e : report) {
        if (e.name == "SomeMissingGlobal" &&
            e.category == osc::lua::SmokeCategory::MissingGlobal) {
            found = true;
        }
    }
    REQUIRE(found);
}

TEST_CASE("Sim GetFocusArmy defaults to first playable army", "[focus]") {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store(state.raw());
    osc::sim::SimState sim(state.raw(), &store);
    osc::lua::register_sim_bindings(state, sim);

    auto result = state.do_string("return GetFocusArmy()");
    REQUIRE(result.ok());
    REQUIRE(lua_tonumber(state.raw(), -1) == 1.0);
    lua_pop(state.raw(), 1);

    // FAF's sim SetFocusArmy is 0-based and asks for the next sync beat
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");
    result = state.do_string("SetFocusArmy(1); return GetFocusArmy()");
    REQUIRE(result.ok());
    REQUIRE(lua_tonumber(state.raw(), -1) == 1.0); // not yet
    lua_pop(state.raw(), 1);
    lua_pushstring(state.raw(), osc::lua::kFocusArmyRequestKey);
    lua_rawget(state.raw(), LUA_REGISTRYINDEX);
    REQUIRE(lua_tonumber(state.raw(), -1) == 1.0);
    lua_pop(state.raw(), 1);
}

TEST_CASE("Global interceptor does not log existing globals", "[smoke]") {
    osc::lua::LuaState state;
    osc::lua::SmokeTestHarness harness;

    // Set a global first, then install interceptor
    state.do_string("MyGlobal = 42");
    harness.install_global_interceptor(state.raw());

    state.do_string("local x = MyGlobal");
    REQUIRE(harness.total_count() == 0);
}

TEST_CASE("SmokeTestHarness intercepts missing moho methods", "[smoke]") {
    osc::lua::LuaState state;
    osc::lua::SmokeTestHarness harness;

    lua_State* L = state.raw();

    // Create a fake moho metatable (simulating the cached __osc_*_mt pattern)
    lua_newtable(L);
    int mt = lua_gettop(L);
    lua_pushstring(L, "__index");
    lua_pushvalue(L, mt);
    lua_rawset(L, mt); // mt.__index = mt

    // Add one real method
    lua_pushstring(L, "RealMethod");
    lua_pushcfunction(L, [](lua_State* L) -> int {
        lua_pushnumber(L, 42);
        return 1;
    });
    lua_rawset(L, mt);

    // Cache it
    lua_pushstring(L, "__osc_test_mt");
    lua_pushvalue(L, mt);
    lua_rawset(L, LUA_REGISTRYINDEX);
    lua_pop(L, 1); // pop mt

    // Install method interceptor on this metatable
    harness.install_method_interceptor(L, "__osc_test_mt", "TestObj");

    // Create an object with this metatable
    lua_newtable(L);
    lua_pushstring(L, "__osc_test_mt");
    lua_rawget(L, LUA_REGISTRYINDEX);
    lua_setmetatable(L, -2);
    lua_setglobal(L, "test_obj");

    // Call a real method — should work, no log
    state.do_string("local r = test_obj:RealMethod()");
    REQUIRE(harness.total_count() == 0);

    // Call a missing method — should log, return no-op function
    state.do_string("test_obj:FakeMethod()");
    auto report = harness.generate_report();
    REQUIRE(report.size() == 1);
    REQUIRE(report[0].name == "TestObj.FakeMethod");
    REQUIRE(report[0].category == osc::lua::SmokeCategory::MissingMethod);
}

TEST_CASE("SmokeTestHarness panic handler prevents abort", "[smoke]") {
    osc::lua::LuaState state;
    osc::lua::SmokeTestHarness harness;
    harness.install_panic_handler(state.raw());

    // A pcall error should be caught by our error handler, not crash
    auto result = state.do_string("error('test error')");
    // do_string uses lua_pcall internally, so it should return an error
    REQUIRE_FALSE(result.ok());
}

TEST_CASE("SmokeTestHarness pcall error recording", "[smoke]") {
    osc::lua::LuaState state;
    osc::lua::SmokeTestHarness harness;
    harness.install_panic_handler(state.raw());

    // Run code that will error
    harness.do_string_logged(state.raw(), "local x = nil; x.foo()");

    auto report = harness.generate_report();
    REQUIRE(!report.empty());
    bool found_pcall = false;
    for (auto& e : report) {
        if (e.category == osc::lua::SmokeCategory::PcallError) found_pcall = true;
    }
    REQUIRE(found_pcall);
}

TEST_CASE("ArmyBrain build restriction add/remove/check", "[m154]") {
    osc::sim::ArmyBrain brain;
    REQUIRE_FALSE(brain.is_build_restricted("ueb0101"));
    brain.add_build_restriction({"ueb0101", "ueb0201"});
    REQUIRE(brain.is_build_restricted("UEB0101"));
    brain.remove_build_restriction({"ueb0101"});
    REQUIRE_FALSE(brain.is_build_restricted("ueb0101"));
    REQUIRE(brain.is_build_restricted("ueb0201"));
}

namespace {

void register_test_unit_blueprint(osc::lua::LuaState& state,
                                  osc::blueprints::BlueprintStore& store,
                                  const char* blueprint_id,
                                  std::initializer_list<const char*> categories,
                                  double build_rate = 10.0) {
    lua_State* L = state.raw();

    lua_newtable(L);
    int bp = lua_gettop(L);

    lua_pushstring(L, "BlueprintId");
    lua_pushstring(L, blueprint_id);
    lua_rawset(L, bp);

    lua_pushstring(L, "CategoriesHash");
    lua_newtable(L);
    int cats = lua_gettop(L);
    for (const char* category : categories) {
        lua_pushstring(L, category);
        lua_pushboolean(L, 1);
        lua_rawset(L, cats);
    }
    lua_rawset(L, bp);

    lua_pushstring(L, "Economy");
    lua_newtable(L);
    int economy = lua_gettop(L);
    lua_pushstring(L, "BuildRate");
    lua_pushnumber(L, build_rate);
    lua_rawset(L, economy);
    lua_pushstring(L, "BuildTime");
    lua_pushnumber(L, 10);
    lua_rawset(L, economy);
    lua_pushstring(L, "BuildCostMass");
    lua_pushnumber(L, 10);
    lua_rawset(L, economy);
    lua_pushstring(L, "BuildCostEnergy");
    lua_pushnumber(L, 10);
    lua_rawset(L, economy);
    lua_rawset(L, bp);

    lua_pushstring(L, "Defense");
    lua_newtable(L);
    lua_pushstring(L, "MaxHealth");
    lua_pushnumber(L, 100);
    lua_rawset(L, -3);
    lua_rawset(L, bp);

    store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, bp);
    lua_pop(L, 1);
}

/// A unit's script, as the game's Unit class answers a build order's dispatch.
constexpr const char* kAllowBuilds =
    "moho.unit_methods.CheckBuildRestriction = function() return true end\n"
    "__unit_class = setmetatable({}, {__index = moho.unit_methods})\n"
    "__unit_class.__index = __unit_class\n";

struct BuildRuleHarness {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store;
    osc::sim::SimState sim;

    BuildRuleHarness() : store(state.raw()), sim(state.raw(), &store) {
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        sim.add_army("ARMY_1", "ARMY_1");

        register_test_unit_blueprint(state, store, "test_factory",
                                     {"STRUCTURE", "FACTORY", "RALLYPOINT"}, 20);
        register_test_unit_blueprint(
            state, store, "test_tank", {"MOBILE", "LAND", "TECH1"}, 1);
        register_test_unit_blueprint(
            state, store, "test_experimental",
            {"MOBILE", "LAND", "EXPERIMENTAL"}, 1);
        store.expose_to_lua(state.raw());
        REQUIRE(state.do_string(
            "__blueprints.test_factory.General = {CommandCaps = {RULEUCC_Pause = true}}\n"
            "__blueprints.test_factory.Economy.BuildableCategory = {'MOBILE'}\n"));
        REQUIRE(state.do_string(kAllowBuilds));
        // What the factory makes has no shape: the harness has no scripts to roll
        // a finished unit off the factory, and a unit left on its footprint would
        // hold the next build up (CFactoryBuildTask asks Sim::LocationIsFree).
        REQUIRE(state.do_string("for _, id in {'test_tank', 'test_experimental'} do\n"
                                "    __blueprints[id].CollisionShape = 'None'\n"
                                "end\n"));
    }
};

} // namespace

TEST_CASE("Factory build obeys army unit cap", "[session][rules]") {
    BuildRuleHarness h;
    h.sim.get_army(0)->set_unit_cap(1);

    auto result = h.state.do_string(
        "local factory = CreateUnit('test_factory', 1, 0, 0, 0)\n"
        "IssueBuildFactory({factory}, 'test_tank', 1)\n");
    REQUIRE(result);
    REQUIRE(h.sim.entity_registry().count() == 1);

    h.sim.tick();

    CHECK(h.sim.entity_registry().count() == 1);
    CHECK(h.sim.get_army(0)->get_unit_cost_total(h.sim.entity_registry()) == 1);
}

TEST_CASE("A scenario's build restriction is a category that RemoveBuildRestriction lifts",
          "[session][rules]") {
    BuildRuleHarness h;
    REQUIRE(
        h.state.do_string("__blueprints.test_factory.Economy.BuildableCategory = {'MOBILE LAND'}\n"
                          "AddBuildRestriction(1, categories.EXPERIMENTAL + categories.NAVAL)\n"
                          "__osc_factory = CreateUnit('test_factory', 1, 0, 0, 0)\n"
                          "IssueBuildFactory({__osc_factory}, 'test_experimental', 1)\n"));
    h.sim.tick();
    CHECK(h.sim.entity_registry().count() == 1);
    const auto can_build = [&h] {
        REQUIRE(h.state.do_string(
            "__osc_can = moho.unit_methods.CanBuild(__osc_factory, 'test_experimental')"));
        lua_getglobal(h.state.raw(), "__osc_can");
        const bool can = lua_toboolean(h.state.raw(), -1) != 0;
        lua_pop(h.state.raw(), 1);
        return can;
    };
    CHECK_FALSE(can_build());

    REQUIRE(h.state.do_string("RemoveBuildRestriction(1, categories.EXPERIMENTAL)\n"
                              "IssueClearCommands({__osc_factory})\n"
                              "IssueBuildFactory({__osc_factory}, 'test_experimental', 1)\n"));
    h.sim.tick();
    CHECK(h.sim.entity_registry().count() == 2);
    CHECK(can_build());
}

namespace {

/// The harness's factory, making more than its builds use (they draw 20
/// mass and energy a second), so it builds at full rate.
osc::sim::Unit* find_factory(const BuildRuleHarness& h) {
    osc::sim::Unit* found = nullptr;
    h.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
        auto& u = static_cast<osc::sim::Unit&>(e);
        if (u.blueprint_id() == "test_factory") found = &u;
    });
    if (found) {
        found->economy().production_mass = 100.0;
        found->economy().production_energy = 100.0;
        found->economy().production_active = true;
        found->economy().natural_producer = true;
    }
    return found;
}

/// The factory's build orders, e.g. "test_tank test_experimental".
std::string factory_orders(const osc::sim::Unit& f) {
    std::string s;
    for (const auto& g : f.factory_queue())
        for (int i = 0; i < g.count; ++i) s += (s.empty() ? "" : " ") + g.blueprint_id;
    return s;
}

/// Finished units the army has, not counting the factory.
int finished_units(const BuildRuleHarness& h) {
    int n = 0;
    h.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
        auto& u = static_cast<osc::sim::Unit&>(e);
        if (!u.destroyed() && !u.is_being_built() && u.blueprint_id() != "test_factory") ++n;
    });
    return n;
}

} // namespace

TEST_CASE("A repeating factory sends each finished build to the back of its queue",
          "[session][rules]") {
    BuildRuleHarness h;
    REQUIRE(h.state.do_string("local factory = CreateUnit('test_factory', 1, 0, 0, 0)\n"
                              "IssueBuildFactory({factory}, 'test_tank', 1)\n"
                              "IssueBuildFactory({factory}, 'test_experimental', 1)\n"));
    osc::sim::Unit* f = find_factory(h);
    REQUIRE(f);
    f->set_repeat_queue(true);
    REQUIRE(factory_orders(*f) == "test_tank test_experimental");

    // Each build takes a few ticks (build rate 20, build time 10).
    auto head = [&] {
        const auto q = f->factory_queue();
        return q.empty() ? std::string() : q.front().blueprint_id;
    };
    tick_until([&] { h.sim.tick(); }, "the tank is built", 50,
               [&] { return head() != "test_tank"; });
    CHECK(factory_orders(*f) == "test_experimental test_tank");
    CHECK(finished_units(h) == 1);
    CHECK_FALSE(f->is_building()); // the next build starts next tick, as Moho's does
    h.sim.tick();
    CHECK(f->is_building());

    tick_until([&] { h.sim.tick(); }, "the experimental is built", 50,
               [&] { return head() != "test_experimental"; });
    CHECK(factory_orders(*f) == "test_tank test_experimental");
    CHECK(finished_units(h) == 2);

    tick_until([&] { h.sim.tick(); }, "round again, a second tank is built", 50,
               [&] { return head() != "test_tank"; });
    CHECK(factory_orders(*f) == "test_experimental test_tank");
    CHECK(finished_units(h) == 3);
}

TEST_CASE("A factory not repeating its queue builds each order once", "[session][rules]") {
    BuildRuleHarness h;
    REQUIRE(h.state.do_string("local factory = CreateUnit('test_factory', 1, 0, 0, 0)\n"
                              "IssueBuildFactory({factory}, 'test_tank', 1)\n"));
    osc::sim::Unit* f = find_factory(h);
    REQUIRE(f);
    tick_until([&] { h.sim.tick(); }, "the tank is built", 50,
               [&] { return f->factory_queue().empty(); });
    CHECK(finished_units(h) == 1);
    for (int i = 0; i < 20; ++i) h.sim.tick();
    CHECK(finished_units(h) == 1);
}

TEST_CASE("A factory starts its next unit the tick after one is built, or 9 ticks on at a time "
          "while the roll-off keeps it busy",
          "[session][rules]") {
    const auto [busy, starts] = GENERATE(table<int, int>({{0, 1}, {5, 10}, {12, 19}, {25, 28}}));
    CAPTURE(busy);
    BuildRuleHarness h;
    REQUIRE(h.state.do_string("local factory = CreateUnit('test_factory', 1, 0, 0, 0)\n"
                              "IssueBuildFactory({factory}, 'test_tank', 2)\n"));
    osc::sim::Unit* f = find_factory(h);
    REQUIRE(f);
    tick_until([&] { h.sim.tick(); }, "the first tank is built", 50,
               [&] { return finished_units(h) == 1; });
    f->set_busy(busy > 0);
    int ticks = 0;
    while (!f->is_building() && ticks < 60) {
        if (ticks == busy) {
            f->set_busy(false);
        }
        h.sim.tick();
        ++ticks;
    }
    CHECK(ticks == starts);
}

TEST_CASE(
    "A repeating factory whose frame is destroyed keeps its orders, Building, and begins it anew",
    "[session][rules]") {
    BuildRuleHarness h;
    REQUIRE(h.state.do_string("local factory = CreateUnit('test_factory', 1, 0, 0, 0)\n"
                              "IssueBuildFactory({factory}, 'test_tank', 1)\n"
                              "IssueBuildFactory({factory}, 'test_experimental', 1)\n"));
    osc::sim::Unit* f = find_factory(h);
    REQUIRE(f);
    f->set_repeat_queue(true);
    h.sim.tick();
    REQUIRE(f->is_building());

    h.sim.entity_registry().find(f->build_target_id())->mark_destroyed();
    h.sim.tick();
    CHECK(factory_orders(*f) == "test_tank test_experimental");
    CHECK_FALSE(f->is_building());
    lua_rawgeti(h.state.raw(), LUA_REGISTRYINDEX, f->lua_table_ref());
    lua_setglobal(h.state.raw(), "__osc_factory");
    CHECK(h.state.do_string("if not moho.unit_methods.IsUnitState(__osc_factory, 'Building') then"
                            " error('idle') end"));
    const int ticks = tick_until([&] { h.sim.tick(); }, "the tank is begun anew", 50,
                                 [&] { return f->is_building(); });
    CHECK(ticks == 9);
    CHECK(factory_orders(*f) == "test_tank test_experimental");
}

TEST_CASE("A raised factory order builds its count as one order, then goes", "[session][rules]") {
    BuildRuleHarness h;
    REQUIRE(h.state.do_string("local factory = CreateUnit('test_factory', 1, 0, 0, 0)\n"
                              "IssueBuildFactory({factory}, 'test_tank', 1)\n"));
    osc::sim::Unit* f = find_factory(h);
    REQUIRE(f);
    f->increase_build_count(1, 2); // IncreaseBuildCountInQueue: one order of three
    REQUIRE(f->command_queue().size() == 1);
    CHECK(factory_orders(*f) == "test_tank test_tank test_tank");
    tick_until([&] { h.sim.tick(); }, "the three tanks are built", 200,
               [&] { return f->factory_queue().empty(); });
    CHECK(finished_units(h) == 3);
    CHECK(f->command_queue().empty());
}

TEST_CASE("A repeating factory's raised order goes round whole, its count back at its most",
          "[session][rules]") {
    BuildRuleHarness h;
    REQUIRE(h.state.do_string("local factory = CreateUnit('test_factory', 1, 0, 0, 0)\n"
                              "IssueBuildFactory({factory}, 'test_tank', 1)\n"
                              "IssueBuildFactory({factory}, 'test_experimental', 1)\n"));
    osc::sim::Unit* f = find_factory(h);
    REQUIRE(f);
    f->set_repeat_queue(true);
    f->increase_build_count(1, 3); // four tanks, its most four
    f->decrease_build_count(1, 2, h.sim.entity_registry(), h.state.raw()); // two left
    REQUIRE(f->command_queue().size() == 2);
    CHECK(f->command_queue().front().count == 2);
    CHECK(f->command_queue().front().max_count == 4);
    CHECK(factory_orders(*f) == "test_tank test_tank test_experimental");

    // The first tank done, the next starts at once from the same order
    // (Moho dispatches it again that tick).
    tick_until([&] { h.sim.tick(); }, "the first tank is built", 100,
               [&] { return f->command_queue().front().count != 2; });
    CHECK(f->command_queue().front().count == 1);
    CHECK(f->is_building());
    CHECK(finished_units(h) == 1);

    // Both built, the order goes to the back whole, four again; not two
    // orders of one, as a copy per unit would go.
    tick_until([&] { h.sim.tick(); }, "the second tank is built", 100,
               [&] { return f->command_queue().front().blueprint_id != "test_tank"; });
    CHECK(finished_units(h) == 2);
    REQUIRE(f->command_queue().size() == 2);
    CHECK(f->command_queue().back().blueprint_id == "test_tank");
    CHECK(f->command_queue().back().count == 4);
    CHECK(factory_orders(*f) == "test_experimental test_tank test_tank test_tank test_tank");
}

TEST_CASE("A factory's build under way ends unfinished a beat after its order goes from behind "
          "an order put in ahead of it, and that order goes too",
          "[session][rules]") {
    const bool players = GENERATE(false, true);
    CAPTURE(players);
    for (const bool removed : {false, true}) {
        CAPTURE(removed);
        BuildRuleHarness h;
        REQUIRE(h.state.do_string("__blueprints.test_tank.Economy.BuildTime = 200\n"
                                  "__factory = CreateUnit('test_factory', 1, 0, 0, 0)\n"));
        osc::sim::Unit* f = find_factory(h);
        REQUIRE(f);
        if (players) {
            const auto issue = [&](const char* blueprint, osc::u32 id) {
                osc::sim::UnitCommand build;
                build.type = osc::sim::CommandType::BuildFactory;
                build.blueprint_id = blueprint;
                build.command_id = id;
                h.sim.schedule_command(0, {f->entity_id()}, build, false);
            };
            issue("test_tank", 0x01000000u);
            issue("test_experimental", 0x01000002u);
        } else {
            REQUIRE(h.state.do_string("IssueBuildFactory({__factory}, 'test_tank', 1)\n"
                                      "IssueBuildFactory({__factory}, 'test_experimental', 1)\n"));
        }
        const auto building = [&] {
            const osc::sim::Entity* e = h.sim.entity_registry().find(f->build_target_id());
            return e ? e->blueprint_id() : std::string();
        };
        h.sim.tick();
        REQUIRE(building() == "test_tank");
        const osc::u32 tank = f->command_queue().front().command_id;
        osc::sim::UnitCommand more;
        more.type = osc::sim::CommandType::BuildFactory;
        more.blueprint_id = "test_tank";
        more.command_id = 0x01000001u;
        more.insert_before = tank;
        h.sim.schedule_command(0, {f->entity_id()}, more, false);
        h.sim.tick();
        REQUIRE(f->command_queue().size() == 3);
        REQUIRE(f->command_queue()[1].command_id == tank);
        if (removed) {
            osc::sim::SimCallbackEntry fewer;
            fewer.func_name = osc::sim::kDecreaseCommandCountCallback;
            fewer.args["Command"] = static_cast<osc::f64>(tank);
            fewer.args["Count"] = 1.0;
            h.sim.schedule_callback(0, fewer);
        }
        h.sim.tick();
        CHECK(building() == "test_tank");
        h.sim.tick();
        CHECK(building() == (removed ? "test_experimental" : "test_tank"));
        CHECK(factory_orders(*f) ==
              (removed ? "test_experimental" : "test_tank test_tank test_experimental"));
        CHECK(finished_units(h) == 0);
    }
}

TEST_CASE("A raised factory order whose frame is destroyed still makes its count",
          "[session][rules]") {
    BuildRuleHarness h;
    REQUIRE(h.state.do_string("local factory = CreateUnit('test_factory', 1, 0, 0, 0)\n"
                              "IssueBuildFactory({factory}, 'test_tank', 1)\n"
                              "IssueBuildFactory({factory}, 'test_experimental', 1)\n"));
    osc::sim::Unit* f = find_factory(h);
    REQUIRE(f);
    f->increase_build_count(1, 2);
    h.sim.tick();
    REQUIRE(f->is_building());
    h.sim.entity_registry().find(f->build_target_id())->mark_destroyed();
    h.sim.tick();
    CHECK(factory_orders(*f) == "test_tank test_tank test_tank test_experimental");
    tick_until([&] { h.sim.tick(); }, "the three tanks are built", 300,
               [&] { return factory_orders(*f) == "test_experimental"; });
    CHECK(finished_units(h) == 3);
}

TEST_CASE("A factory guarding a factory sends the order it takes round as the guarded one repeats",
          "[session][rules]") {
    for (const bool guarded_repeats : {true, false}) {
        CAPTURE(guarded_repeats);
        BuildRuleHarness h;
        REQUIRE(h.state.do_string(
            "__blueprints.test_factory.Economy.BuildableCategory = {'MOBILE LAND'}\n"
            "__blueprints.test_factory.General.CommandCaps.RULEUCC_Guard = true\n"
            "__osc_a = CreateUnit('test_factory', 1, 0, 0, 0)\n"
            "IssueBuildFactory({__osc_a}, 'test_tank', 1)\n"
            "IssueBuildFactory({__osc_a}, 'test_experimental', 1)\n"));
        osc::sim::Unit* a = find_factory(h);
        REQUIRE(a);
        a->set_repeat_queue(guarded_repeats);
        REQUIRE(h.state.do_string(std::string("local b = CreateUnit('test_factory', 1, 10, 0, 0)\n"
                                              "moho.unit_methods.SetRepeatQueue(b, ") +
                                  (guarded_repeats ? "false" : "true") +
                                  ")\n"
                                  "IssueFactoryAssist({b}, __osc_a)\n"
                                  "__osc_b = b\n"));
        for (int i = 0; i < 7; ++i) {
            h.sim.tick();
        }
        REQUIRE(h.state.do_string(
            "if not moho.unit_methods.IsUnitState(__osc_b, 'Building') then error('B idle') end"));
        CHECK(factory_orders(*a) ==
              (guarded_repeats ? "test_tank test_experimental" : "test_tank"));
    }
}

namespace {

osc::sim::Unit* find_unit(const BuildRuleHarness& h, const std::string& bp) {
    osc::sim::Unit* found = nullptr;
    h.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
        auto& u = static_cast<osc::sim::Unit&>(e);
        if (!found && u.blueprint_id() == bp) found = &u;
    });
    return found;
}

} // namespace

TEST_CASE("A factory's rally orders are apart from its build orders", "[session][rules]") {
    BuildRuleHarness h;
    REQUIRE(h.state.do_string("factory = CreateUnit('test_factory', 1, 0, 0, 0)\n"
                              "tank = CreateUnit('test_tank', 1, 20, 0, 0)\n"));
    osc::sim::Unit* f = find_factory(h);
    osc::sim::Unit* tank = find_unit(h, "test_tank");
    REQUIRE(f);
    REQUIRE(tank);
    f->add_command_cap("RULEUCC_Move");
    REQUIRE(h.state.do_string("IssueBuildFactory({factory}, 'test_tank', 2)\n"
                              "IssueFactoryRallyPoint({factory, tank}, {50, 0, 60})\n"));
    REQUIRE(f->rally_orders().size() == 2); // after its initial rally, as Moho's appends
    const auto& rally = f->rally_orders().back();
    CHECK(rally.type == osc::sim::CommandType::Move);
    CHECK((rally.target_pos.x == 50.0f && rally.target_pos.z == 60.0f));
    CHECK(rally.command_id != 0);
    CHECK(factory_orders(*f) == "test_tank test_tank"); // not in the build queue
    CHECK(tank->rally_orders().empty());                // only a factory keeps them

    // Retail's AI clears a factory's rally orders before it sets new ones:
    // the builds it queued stay.
    REQUIRE(h.state.do_string("IssueClearFactoryCommands({factory})\n"));
    CHECK(f->rally_orders().empty());
    CHECK(factory_orders(*f) == "test_tank test_tank");
}

TEST_CASE("A unit a factory finishes takes the factory's rally orders", "[session][rules]") {
    BuildRuleHarness h;
    REQUIRE(h.state.do_string("factory = CreateUnit('test_factory', 1, 0, 0, 0)\n"));
    osc::sim::Unit* f = find_factory(h);
    REQUIRE(f);
    f->add_command_cap("RULEUCC_Move");
    REQUIRE(h.state.do_string("IssueFactoryRallyPoint({factory}, {50, 0, 60})\n"
                              "IssueBuildFactory({factory}, 'test_tank', 1)\n"));
    // Then a guard order, which never ends: without a pathfinder here, a
    // move is done the tick it starts.
    osc::sim::UnitCommand guard;
    guard.type = osc::sim::CommandType::Guard;
    guard.target_id = f->entity_id();
    h.sim.number_command(guard);
    f->add_rally_order(guard);

    h.sim.tick();
    osc::sim::Unit* tank = find_unit(h, "test_tank");
    REQUIRE(tank);
    CHECK(tank->command_queue().empty()); // nothing while it is being built
    tick_until([&] { h.sim.tick(); }, "the tank is built", 50,
               [&] { return f->factory_queue().empty(); });
    REQUIRE_FALSE(tank->is_being_built());

    // The move went first; the guard, the factory's own command, stays.
    REQUIRE(tank->command_queue().size() == 1);
    CHECK(tank->command_queue().front().type == osc::sim::CommandType::Guard);
    CHECK(tank->command_queue().front().command_id == guard.command_id);
    CHECK(f->rally_orders().size() == 3); // the factory keeps them
}

TEST_CASE("A unit a factory finishes takes its rally orders as they are, none made for it",
          "[session][rules]") {
    for (const bool guarded : {false, true}) {
        BuildRuleHarness h;
        h.sim.set_no_rush(100.0f, 2.0f);
        REQUIRE(h.state.do_string("factory = CreateUnit('test_factory', 1, 0, 0, 0)\n"
                                  "IssueClearFactoryCommands({factory})\n"));
        osc::sim::Unit* f = find_factory(h);
        REQUIRE(f);
        osc::sim::UnitCommand guard;
        guard.type = osc::sim::CommandType::Guard;
        guard.target_id = f->entity_id();
        h.sim.number_command(guard);
        if (guarded) {
            f->add_rally_order(guard);
        }
        REQUIRE(h.state.do_string("IssueBuildFactory({factory}, 'test_tank', 1)\n"));
        h.sim.tick();
        osc::sim::Unit* tank = find_unit(h, "test_tank");
        REQUIRE(tank);
        tick_until([&] { h.sim.tick(); }, "the tank is built", 50,
                   [&] { return f->factory_queue().empty(); });
        REQUIRE_FALSE(tank->is_being_built());
        if (guarded) {
            REQUIRE(f->rally_orders().size() == 1);
            CHECK(f->rally_orders().front().command_id == guard.command_id);
            REQUIRE(tank->command_queue().size() == 1);
            CHECK(tank->command_queue().front().command_id == guard.command_id);
        } else {
            CHECK(f->rally_orders().empty());
            CHECK(tank->command_queue().empty());
        }
    }
}

TEST_CASE("A factory is made with its initial rally, ahead of itself", "[session][rules]") {
    BuildRuleHarness h;
    REQUIRE(h.state.do_string("CreateUnit('test_factory', 1, 10, 0, 20)\n"
                              "CreateUnit('test_tank', 1, 30, 0, 20)\n"));
    osc::sim::Unit* f = find_factory(h);
    osc::sim::Unit* tank = find_unit(h, "test_tank");
    REQUIRE(f);
    REQUIRE(tank);
    REQUIRE(f->rally_orders().size() == 1);
    const osc::sim::UnitCommand rally = f->rally_orders().front();
    CHECK(rally.type == osc::sim::CommandType::Move);
    CHECK(rally.target_pos.x == 10.0f);
    CHECK(rally.target_pos.z == 25.0f);
    CHECK(rally.command_id != 0);
    osc::sim::Vector3 point;
    REQUIRE(f->rally_point(h.state.raw(), point));
    CHECK(point.z == 25.0f);
    CHECK(tank->rally_orders().empty());
    CHECK_FALSE(tank->rally_point(h.state.raw(), point));
    CHECK(f->rally_orders().size() == 1);

    lua_State* L = h.state.raw();
    lua_pushstring(L, "__osc_create_building_unit");
    lua_rawget(L, LUA_REGISTRYINDEX);
    lua_pushstring(L, "test_factory");
    lua_pushnumber(L, 1);
    lua_pushnumber(L, 40);
    lua_pushnumber(L, 0);
    lua_pushnumber(L, 20);
    REQUIRE(lua_pcall(L, 5, 2, 0) == 0);
    const auto built_id = osc::sim::to_entity_key(L, -2);
    lua_pop(L, 2);
    auto* built = static_cast<osc::sim::Unit*>(h.sim.entity_registry().find(built_id));
    REQUIRE(built);
    REQUIRE(built->rally_orders().size() == 1);
    CHECK(built->rally_orders().front().target_pos.x == 40.0f);
    CHECK(built->rally_orders().front().target_pos.z == 25.0f);
}

TEST_CASE("SimState generation increments on construction", "[m155]") {
    osc::u32 gen_before = osc::sim::SimState::sim_generation();
    osc::sim::SimState::increment_sim_generation();
    REQUIRE(osc::sim::SimState::sim_generation() == gen_before + 1);
}

TEST_CASE("SimState playable rect stores and returns bounds", "[m154]") {
    osc::lua::LuaState state;
    osc::sim::SimState sim(state.raw(), nullptr);

    // Default: not set (full map)
    REQUIRE_FALSE(sim.has_playable_rect());

    sim.set_playable_rect(10.0f, 20.0f, 500.0f, 480.0f);
    REQUIRE(sim.has_playable_rect());
    REQUIRE(sim.playable_x0() == 10.0f);
    REQUIRE(sim.playable_z0() == 20.0f);
    REQUIRE(sim.playable_x1() == 500.0f);
    REQUIRE(sim.playable_z1() == 480.0f);
}

TEST_CASE("An army that ignores the playable rect keeps to the map", "[m209]") {
    osc::lua::LuaState state;
    osc::sim::SimState sim(state.raw(), nullptr);
    sim.add_army("PLAYER", "Player");
    sim.add_army("ENEMY", "Enemy");
    sim.set_playable_rect(100.0f, 100.0f, 300.0f, 300.0f);
    // SetIgnorePlayableRect(2, true): the campaign's other armies
    sim.army_at(1)->set_use_whole_map(true);

    const osc::sim::Vector3 outside{50.0f, 0.0f, 400.0f};
    const auto kept = sim.clamp_to_playable(outside, 0);
    CHECK(kept.x == 100.0f);
    CHECK(kept.z == 300.0f);
    // No terrain: nothing bounds the whole map, so it stays where it is.
    const auto free = sim.clamp_to_playable(outside, 1);
    CHECK(free.x == 50.0f);
    CHECK(free.z == 400.0f);
    // No army (-1) or one that isn't: the playable rect.
    CHECK(sim.clamp_to_playable(outside, -1).x == 100.0f);
    CHECK(sim.clamp_to_playable(outside, 7).z == 300.0f);
}

TEST_CASE("Navigator::update_air moves unit along heading", "[m157]") {
    osc::sim::Unit unit;
    unit.set_layer("Air");
    unit.set_max_airspeed(10.0f);
    unit.set_turn_rate_rad(3.14f); // fast turn for test
    unit.set_accel_rate(100.0f);   // instant accel for test
    unit.set_elevation_target(20.0f);
    unit.set_climb_rate(100.0f);   // fast climb for test
    unit.set_position({0, 0, 0});

    auto& nav = unit.navigator();
    nav.set_goal({100, 0, 100}); // straight-line goal

    // Run several ticks
    for (int i = 0; i < 20; i++) {
        nav.update_air(unit, 0.1, nullptr);
    }

    // Should have moved toward goal
    CHECK(unit.position().x > 0);
    CHECK(unit.position().z > 0);
    // Should have gained altitude
    CHECK(unit.current_altitude() > 0);
    // Should have nonzero airspeed
    CHECK(unit.current_airspeed() > 0);
}

TEST_CASE("Weapon layer targeting filters correctly", "[m158]") {
    CHECK(osc::sim::layer_to_bit("Air") == 0x10);
    CHECK(osc::sim::layer_to_bit("Land") == 0x01);
    CHECK(osc::sim::layer_to_bit("Water") == 0x02);
    CHECK(osc::sim::layer_to_bit("Seabed") == 0x04);
    CHECK(osc::sim::layer_to_bit("Sub") == 0x08);

    // AntiAir weapon should only target Air layer
    uint8_t aa_caps = osc::sim::layer_to_bit("Air");
    CHECK((aa_caps & osc::sim::layer_to_bit("Air")) != 0);
    CHECK((aa_caps & osc::sim::layer_to_bit("Land")) == 0);

    // DirectFire should target Land and Water but not Air
    uint8_t df_caps = osc::sim::layer_to_bit("Land") | osc::sim::layer_to_bit("Water") | osc::sim::layer_to_bit("Seabed");
    CHECK((df_caps & osc::sim::layer_to_bit("Air")) == 0);
    CHECK((df_caps & osc::sim::layer_to_bit("Land")) != 0);
    CHECK((df_caps & osc::sim::layer_to_bit("Water")) != 0);

    // AntiNavy should target Water, Sub, Seabed but not Air or Land
    uint8_t an_caps = osc::sim::layer_to_bit("Water") | osc::sim::layer_to_bit("Sub") | osc::sim::layer_to_bit("Seabed");
    CHECK((an_caps & osc::sim::layer_to_bit("Water")) != 0);
    CHECK((an_caps & osc::sim::layer_to_bit("Sub")) != 0);
    CHECK((an_caps & osc::sim::layer_to_bit("Air")) == 0);
    CHECK((an_caps & osc::sim::layer_to_bit("Land")) == 0);
}

TEST_CASE("Weapons do not auto-target cloaked units without omni", "[cloak]") {
    osc::sim::EntityRegistry registry;

    auto owner = std::make_unique<osc::sim::Unit>();
    owner->set_army(0);
    owner->set_position({0.0f, 0.0f, 0.0f});
    auto weapon = std::make_unique<osc::sim::Weapon>();
    weapon->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    weapon->max_range = 100.0f;
    weapon->damage = 10.0f;
    weapon->target_check_period = 1; // exercise the next scheduled target check
    weapon->fire_clock = 100;
    auto* weapon_ptr = weapon.get();
    owner->add_weapon(std::move(weapon));
    auto owner_id = registry.register_entity(std::move(owner));
    auto* owner_ptr =
        static_cast<osc::sim::Unit*>(registry.find(owner_id));

    auto target = std::make_unique<osc::sim::Unit>();
    target->set_army(1);
    target->set_position({20.0f, 0.0f, 0.0f});
    auto target_id = registry.register_entity(std::move(target));
    auto* target_ptr =
        static_cast<osc::sim::Unit*>(registry.find(target_id));

    REQUIRE(owner_ptr != nullptr);
    REQUIRE(target_ptr != nullptr);

    weapon_ptr->update(*owner_ptr, registry, nullptr);
    REQUIRE(weapon_ptr->target_entity_id == target_id);

    target_ptr->set_cloaked(true);
    weapon_ptr->update(*owner_ptr, registry, nullptr);
    REQUIRE_FALSE(weapon_ptr->target_entity_id);
}

TEST_CASE("Weapons do not auto-target BENIGN units but take them on an attack order", "[weapon]") {
    osc::sim::EntityRegistry registry;

    auto owner = std::make_unique<osc::sim::Unit>();
    owner->set_army(0);
    owner->set_position({0.0f, 0.0f, 0.0f});
    auto weapon = std::make_unique<osc::sim::Weapon>();
    weapon->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    weapon->max_range = 100.0f;
    weapon->damage = 10.0f;
    weapon->target_check_period = 1;
    weapon->fire_clock = 100;
    auto* weapon_ptr = weapon.get();
    owner->add_weapon(std::move(weapon));
    auto* owner_ptr =
        static_cast<osc::sim::Unit*>(registry.find(registry.register_entity(std::move(owner))));

    auto wall = std::make_unique<osc::sim::Unit>();
    wall->set_army(1);
    wall->set_position({10.0f, 0.0f, 0.0f});
    wall->add_category("BENIGN");
    const auto wall_id = registry.register_entity(std::move(wall));

    weapon_ptr->update(*owner_ptr, registry, nullptr);
    CHECK_FALSE(weapon_ptr->target_entity_id);

    auto tank = std::make_unique<osc::sim::Unit>();
    tank->set_army(1);
    tank->set_position({30.0f, 0.0f, 0.0f});
    const auto tank_id = registry.register_entity(std::move(tank));
    weapon_ptr->update(*owner_ptr, registry, nullptr);
    CHECK(weapon_ptr->target_entity_id == tank_id);

    osc::sim::UnitCommand attack{};
    attack.type = osc::sim::CommandType::Attack;
    attack.target_id = wall_id;
    attack.engaged = true;
    owner_ptr->push_command(attack, true);
    weapon_ptr->update(*owner_ptr, registry, nullptr);
    CHECK(weapon_ptr->target_entity_id == wall_id);
}

TEST_CASE("Air unit fuel consumption", "[m158]") {
    osc::sim::Unit unit;
    unit.set_layer("Air");
    unit.set_fuel_use_time(10.0f); // 10 seconds
    unit.set_fuel_ratio(1.0f);     // full

    CHECK(unit.fuel_ratio() == 1.0f);

    // Simulate 5 seconds of fuel drain
    float ratio = unit.fuel_ratio();
    for (int i = 0; i < 50; i++) {
        ratio -= 0.1f / 10.0f; // dt=0.1, fuel_use_time=10
    }
    CHECK(ratio > 0.49f);
    CHECK(ratio < 0.51f);

    // Verify sentinel: no fuel system
    osc::sim::Unit unit2;
    unit2.set_layer("Air");
    CHECK(unit2.fuel_ratio() == -1.0f); // sentinel = no fuel
}

TEST_CASE("Air unit fields initialize correctly", "[m157]") {
    osc::sim::Unit unit;
    unit.set_layer("Air");
    unit.set_max_airspeed(15.0f);
    unit.set_turn_rate_rad(1.5f);
    unit.set_elevation_target(20.0f);
    unit.set_accel_rate(7.5f);

    CHECK(unit.is_air_unit());
    CHECK(unit.max_airspeed() == 15.0f);
    CHECK(unit.turn_rate_rad() == 1.5f);
    CHECK(unit.elevation_target() == 20.0f);
    CHECK(unit.heading() == 0.0f);
    CHECK(unit.current_airspeed() == 0.0f);
    CHECK(unit.current_altitude() == 0.0f);
}

TEST_CASE("PathfindingGrid extended passability compiles", "[m160]") {
    // Verify the extended overload compiles (no actual grid test without heightmap)
    // Real passability is tested in integration tests with actual map data
    osc::sim::Unit unit;
    unit.set_layer("Water");
    CHECK(unit.layer() == "Water");
}

namespace {

/// Commit `u`'s steps as a sim tick would, falling dead over flat ground at 0 until it is
/// Crashed (or `ticks` run out): true if it was.
bool fall_dead(osc::sim::Unit& u, int ticks) {
    const osc::map::Terrain flat(
        osc::map::Heightmap(256, 256, 1.0f / 128.0f, std::vector<osc::u16>(257 * 257, 0)), 0.0f);
    osc::sim::SimRandom rng(9);
    for (int i = 0; i < ticks; ++i) {
        u.step_dead_motion(&flat, rng, nullptr, nullptr);
        u.advance_coords();
        if (u.motion_state() == osc::sim::Unit::MotionState::Crashed) return true;
    }
    return false;
}

} // namespace

TEST_CASE("Air crash physics: gravity pulls unit down", "[m159]") {
    osc::sim::Unit unit;
    unit.set_layer("Air");
    unit.set_motion_type("RULEUMT_Air");
    unit.set_heading(0);
    unit.set_current_airspeed(10.0f);
    unit.set_current_altitude(50.0f);
    unit.set_position({100, 50, 100});
    unit.advance_coords();

    unit.begin_dying(); // killed in flight: it falls from its next step
    CHECK(unit.is_dying());
    CHECK_FALSE(unit.is_crashing());

    // Down from 50 at Moho's 4.9 a second squared: ~4.5 s
    CHECK(fall_dead(unit, 100));
    CHECK(unit.position().y == Catch::Approx(0.0f).margin(1e-3));
    CHECK(unit.layer() == "Land");
    CHECK_FALSE(unit.is_crashing());
}

TEST_CASE("Air unit full lifecycle: spawn, fly, die, crash", "[m159]") {
    osc::sim::Unit unit;
    unit.set_layer("Air");
    unit.set_motion_type("RULEUMT_Air");
    unit.set_max_airspeed(15.0f);
    unit.set_turn_rate_rad(2.0f);
    unit.set_accel_rate(10.0f);
    unit.set_elevation_target(20.0f);
    unit.set_climb_rate(10.0f);
    unit.set_position({50, 20, 50});
    unit.set_current_altitude(20.0f);

    // Fly toward target
    unit.navigator().set_goal({200, 0, 200});
    for (int i = 0; i < 30; i++) {
        unit.navigator().update_air(unit, 0.1, nullptr);
    }
    CHECK(unit.position().x > 50);
    CHECK(unit.current_airspeed() > 0);
    unit.advance_coords();

    // Killed in flight, it falls
    unit.begin_dying();
    CHECK(fall_dead(unit, 200));
    CHECK(unit.position().y == Catch::Approx(0.0f).margin(1e-3));
}

TEST_CASE("Naval unit motion type helpers", "[m160]") {
    osc::sim::Unit water_unit;
    water_unit.set_motion_type("RULEUMT_Water");
    water_unit.set_naval_draft(3.0f);
    water_unit.set_elevation_target(-3.0f);
    CHECK(water_unit.is_naval());
    CHECK_FALSE(water_unit.is_amphibious());
    CHECK_FALSE(water_unit.is_hover());
    CHECK_FALSE(water_unit.is_air_unit());
    CHECK(water_unit.naval_draft() == 3.0f);
    CHECK(water_unit.elevation_target() == -3.0f);

    osc::sim::Unit hover_unit;
    hover_unit.set_motion_type("RULEUMT_Hover");
    CHECK(hover_unit.is_hover());
    CHECK_FALSE(hover_unit.is_naval());
    CHECK_FALSE(hover_unit.is_amphibious());

    osc::sim::Unit amphib_unit;
    amphib_unit.set_motion_type("RULEUMT_Amphibious");
    CHECK(amphib_unit.is_amphibious());
    CHECK_FALSE(amphib_unit.is_naval());
    CHECK_FALSE(amphib_unit.is_hover());

    osc::sim::Unit sub_unit;
    sub_unit.set_motion_type("RULEUMT_SurfacingSub");
    CHECK(sub_unit.is_naval());
}

TEST_CASE("Naval sub unit Y positioning target", "[m160]") {
    osc::sim::Unit unit;
    unit.set_layer("Sub");
    unit.set_motion_type("RULEUMT_SurfacingSub");
    unit.set_elevation_target(-3.0f);
    unit.set_naval_draft(3.0f);
    unit.set_position({100, 25, 100});

    // Target Y for Sub layer: water_elevation + elevation_target
    // With water_elevation=25 and elevation_target=-3.0, target_y = 22.0
    osc::f32 water_elev = 25.0f;
    osc::f32 target_y = water_elev + unit.elevation_target();
    CHECK(target_y == 22.0f);

    // Verify draft and amphibious flags for pathfinding
    CHECK(unit.naval_draft() == 3.0f);
    CHECK_FALSE(unit.is_amphibious());
    CHECK_FALSE(unit.is_hover());
}

TEST_CASE("Amphibious unit layer transition logic", "[m161]") {
    osc::sim::Unit unit;
    unit.set_motion_type("RULEUMT_Amphibious");
    unit.set_layer("Land");

    CHECK(unit.is_amphibious());
    CHECK(unit.layer() == "Land");

    // When terrain_h < water_elev, amphibious should transition to Water
    // When terrain_h >= water_elev, amphibious should transition to Land
    // Test the is_amphibious() helper and initial layer
    osc::sim::Unit amphib_float;
    amphib_float.set_motion_type("RULEUMT_AmphibiousFloating");
    CHECK(amphib_float.is_amphibious());

    // Hover units should NOT be amphibious
    osc::sim::Unit hover;
    hover.set_motion_type("RULEUMT_Hover");
    CHECK_FALSE(hover.is_amphibious());
    CHECK(hover.is_hover());
}

TEST_CASE("Projectile homing tracks toward target", "[m160]") {
    osc::sim::EntityRegistry registry;

    // Create a target at (0, 0, 50)
    auto target = std::make_unique<osc::sim::Unit>();
    target->set_position({0, 0, 50});
    osc::sim::EntityId tid = registry.register_entity(std::move(target));

    // A tracking projectile facing and moving +X, its target in +Z. As
    // Moho's UpdateTracking does, it turns its facing (a tenth of its turn
    // rate a tick), keeps what of its velocity lies along it (VelocityAlign)
    // and thrusts along it, up to its top speed.
    osc::sim::Projectile proj;
    proj.set_position({0, 0, 0});
    proj.set_orientation(osc::sim::coords_orient_moho({1, 0, 0}));
    proj.velocity = {10, 0, 0}; // moving +X
    proj.tracking = true;
    proj.velocity_align = true;
    proj.turn_rate = 360.0f; // 36 degrees a tick
    proj.acceleration = 10.0f;
    proj.max_speed = 10.0f;
    proj.set_lifetime(5.0f, 0);
    proj.target_entity_id = tid;

    proj.update(0.1, registry, nullptr, nullptr);
    const osc::sim::Vector3 ahead = osc::sim::forward_of(proj.orientation());
    CHECK(ahead.z == Catch::Approx(std::sin(36.0f * 0.017453292f)).margin(1e-4));
    // Its velocity turned with it: 10 cos 36 along the facing, plus a tick
    // of thrust
    CHECK(proj.velocity.z > 0.0f);
    float spd = std::sqrt(proj.velocity.x * proj.velocity.x +
                        proj.velocity.y * proj.velocity.y +
                        proj.velocity.z * proj.velocity.z);
    CHECK(spd == Catch::Approx(10.0f * std::cos(36.0f * 0.017453292f) + 1.0f).margin(1e-3));
    CHECK(proj.velocity.z / spd == Catch::Approx(ahead.z).margin(1e-4));
}

TEST_CASE("A tracking projectile ignores its gravity; one that doesn't track falls",
          "[m160][projectile]") {
    // Moho's projectile motion integrates gravity only for a shot without
    // TrackTarget: FAF's torpedoes say UseGravity, and sank to the seabed.
    osc::sim::EntityRegistry registry;
    auto target = std::make_unique<osc::sim::Unit>();
    target->set_position({0, 0, 50});
    target->set_size_y(0.0f); // its centre, the point aimed at, level with the shot
    const osc::sim::EntityId tid = registry.register_entity(std::move(target));
    osc::sim::Projectile torpedo;
    torpedo.set_position({0, 0, 0});
    torpedo.velocity = {0, 0, 10};
    torpedo.tracking = true;
    torpedo.turn_rate = 165.0f;
    torpedo.max_speed = 15.0f;
    torpedo.set_lifetime(10.0f, 0);
    torpedo.ballistic_accel = -osc::sim::Projectile::GRAVITY;
    torpedo.target_entity_id = tid;
    osc::sim::Projectile shell = torpedo;
    shell.tracking = false;
    shell.target_entity_id = osc::sim::EntityId();
    for (int i = 0; i < 10; ++i) {
        torpedo.update(0.1, registry, nullptr, nullptr);
        shell.update(0.1, registry, nullptr, nullptr);
    }
    CHECK(std::abs(torpedo.position().y) < 0.01f);
    CHECK(torpedo.position().z > 5.0f);
    CHECK(shell.position().y < -1.0f); // a second's fall
}

TEST_CASE("Teleport destination validates bounds and occupancy", "[teleport]") {
    osc::blueprints::BlueprintStore store(nullptr);
    osc::sim::SimState sim(nullptr, &store);
    sim.set_playable_rect(0.0f, 0.0f, 100.0f, 100.0f);

    auto teleporter = std::make_unique<osc::sim::Unit>();
    teleporter->set_layer("Land");
    teleporter->set_footprint_size(4.0f, 4.0f);
    teleporter->set_position({20.0f, 0.0f, 20.0f});
    auto teleporter_id =
        sim.entity_registry().register_entity(std::move(teleporter));
    auto* unit = static_cast<osc::sim::Unit*>(
        sim.entity_registry().find(teleporter_id));

    REQUIRE(unit != nullptr);
    REQUIRE(sim.is_valid_teleport_destination(*unit, {50.0f, 0.0f, 50.0f}));
    REQUIRE_FALSE(
        sim.is_valid_teleport_destination(*unit, {1.0f, 0.0f, 50.0f}));

    auto blocker = std::make_unique<osc::sim::Unit>();
    blocker->set_layer("Land");
    blocker->set_footprint_size(6.0f, 6.0f);
    blocker->set_position({60.0f, 0.0f, 60.0f});
    sim.entity_registry().register_entity(std::move(blocker));

    REQUIRE_FALSE(
        sim.is_valid_teleport_destination(*unit, {60.0f, 0.0f, 60.0f}));
    REQUIRE(sim.is_valid_teleport_destination(*unit, {70.0f, 0.0f, 60.0f}));
}

TEST_CASE("GetTerrainTypeOffset is a height offset, not a terrain type", "[sim][terrain]") {
    // Retail's CreateWreckageProp adds it to a terrain height; a table there
    // failed every wreck.
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store(state.raw());
    osc::sim::SimState sim(state.raw(), &store);
    osc::lua::register_sim_bindings(state, sim);

    auto result = state.do_string("return GetTerrainHeight(10, 10) + GetTerrainTypeOffset(10, 10)");
    REQUIRE(result.ok());
    CHECK(lua_type(state.raw(), -1) == LUA_TNUMBER);
    lua_pop(state.raw(), 1);

    result = state.do_string("return GetTerrainType(10, 10).Name");
    REQUIRE(result.ok());
    CHECK(std::string(lua_tostring(state.raw(), -1)) == "Default");
    lua_pop(state.raw(), 1);
}

TEST_CASE("GetTerrainTypeOffset answers the terrain type's HeightOffset", "[sim][terrain]") {
    // Moho's STIMap::GetTerrainTypeOffset: the type's HeightOffset, 0 for one
    // without. Retail's Lava01 has -0.15, so a wreck on lava sits in it.
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store(state.raw());
    osc::sim::SimState sim(state.raw(), &store);
    osc::map::Heightmap hm(64, 64, 1.0f / 128.0f, std::vector<osc::u16>(65 * 65, 0));
    auto terrain = std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false);
    std::vector<osc::u8> types(64 * 64, 1);
    for (size_t z = 0; z < 64; ++z) {
        types[z * 64] = 7;
        for (size_t x = 32; x < 64; ++x) types[z * 64 + x] = 7;
    }
    terrain->set_terrain_types(std::move(types));
    sim.set_terrain(std::move(terrain));
    osc::lua::register_sim_bindings(state, sim);
    osc::lua::register_moho_bindings(state, sim); // the bindings' sim, and with it its terrain
    REQUIRE(state
                .do_string("function import(path) return {TerrainTypes = {"
                           "{TypeCode = 1, Name = 'Default'},"
                           "{TypeCode = 7, Name = 'Lava01', HeightOffset = -0.15}}} end")
                .ok());

    auto result = state.do_string("return GetTerrainTypeOffset(40, 10)");
    REQUIRE(result.ok());
    CHECK(std::abs(lua_tonumber(state.raw(), -1) - -0.15) < 1e-6);
    lua_pop(state.raw(), 1);
    result = state.do_string("return GetTerrainTypeOffset(10, 10)");
    REQUIRE(result.ok());
    CHECK(lua_tonumber(state.raw(), -1) == 0.0);
    lua_pop(state.raw(), 1);
    // Truncated: -0.5 is column 0's lava, -1.5 is off the map (Default).
    result = state.do_string("return GetTerrainTypeOffset(-0.5, 10)");
    REQUIRE(result.ok());
    CHECK(std::abs(lua_tonumber(state.raw(), -1) - -0.15) < 1e-6);
    lua_pop(state.raw(), 1);
    result = state.do_string("return GetTerrainTypeOffset(-1.5, 10)");
    REQUIRE(result.ok());
    CHECK(lua_tonumber(state.raw(), -1) == 0.0);
    lua_pop(state.raw(), 1);
}

TEST_CASE("CreateUnitHPR with an unknown blueprint creates nothing", "[sim][units]") {
    // The creation code read the blueprint's Economy and Categories even
    // when the store didn't know it: a null dereference.
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store(state.raw());
    osc::sim::SimState sim(state.raw(), &store);
    sim.add_army("ARMY_1", "ARMY_1");
    osc::lua::register_sim_bindings(state, sim);
    osc::lua::register_moho_bindings(state, sim);

    auto result = state.do_string("return CreateUnitHPR('xxx9999', 'ARMY_1', 5, 0, 5, 0, 0, 0)");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    CHECK(lua_isnil(state.raw(), -1));
    lua_pop(state.raw(), 1);
    CHECK(sim.entity_registry().count() == 0);
}

TEST_CASE("A player's move goes to a factory as its rally point", "[session][rules]") {
    // M206k: as Moho's UI issues it, a move, patrol or transport call splits
    // the selection: its RALLYPOINT units (factories) take it as a factory
    // command, into their rally orders; the rest as an order.
    BuildRuleHarness h;
    REQUIRE(h.state.do_string("CreateUnit('test_factory', 1, 0, 0, 0)\n"
                              "CreateUnit('test_tank', 1, 20, 0, 0)\n"));
    osc::sim::Unit* f = find_factory(h);
    osc::sim::Unit* tank = find_unit(h, "test_tank");
    REQUIRE(f);
    REQUIRE(tank);
    osc::sim::UnitCommand build;
    build.type = osc::sim::CommandType::BuildFactory;
    build.blueprint_id = "test_tank";
    f->push_command(build, false);
    f->push_command(build, false);
    h.sim.set_recording(true);

    const auto order = [&](osc::sim::CommandType type, osc::f32 x, bool clear) {
        osc::sim::UnitCommand cmd;
        cmd.type = type;
        cmd.target_pos = {x, 0, 60};
        h.sim.set_human_input_active(true);
        h.sim.route_player_command({f->entity_id(), tank->entity_id()}, cmd, clear);
        h.sim.set_human_input_active(false);
        h.sim.tick();
    };
    order(osc::sim::CommandType::Move, 50, true);
    // Two commands: the factory's, flagged, and the tank's.
    const auto& recorded = h.sim.recorded_replay().commands;
    REQUIRE(recorded.size() == 2);
    CHECK(recorded[0].unit_ids == std::vector<osc::sim::EntityId>{tank->entity_id()});
    CHECK_FALSE(recorded[0].command.factory);
    CHECK(recorded[1].unit_ids == std::vector<osc::sim::EntityId>{f->entity_id()});
    CHECK(recorded[1].command.factory);
    // The factory's rally orders take it; its builds are untouched.
    REQUIRE(f->rally_orders().size() == 1);
    CHECK(f->rally_orders()[0].target_pos.x == 50.0f);
    CHECK(factory_orders(*f) == "test_tank test_tank");

    // Queued, it adds one; given fresh, it replaces them.
    order(osc::sim::CommandType::Patrol, 70, false);
    REQUIRE(f->rally_orders().size() == 2);
    CHECK(f->rally_orders()[1].type == osc::sim::CommandType::Patrol);
    order(osc::sim::CommandType::Move, 90, true);
    REQUIRE(f->rally_orders().size() == 1);
    CHECK(f->rally_orders()[0].target_pos.x == 90.0f);
    CHECK(factory_orders(*f) == "test_tank test_tank");

    // Any other order goes to the selection as it is.
    const size_t before = recorded.size();
    order(osc::sim::CommandType::Stop, 0, true);
    REQUIRE(recorded.size() == before + 1);
    CHECK(recorded.back().unit_ids.size() == 2);
    CHECK_FALSE(recorded.back().command.factory);
}

TEST_CASE("A patrol whose point a unit stands on doesn't spin", "[session][rules]") {
    // Reached, a patrol point goes to the back and the next leg waits for the
    // next tick: with every point reached at once it would otherwise go
    // round them for ever inside one tick.
    BuildRuleHarness h;
    REQUIRE(h.state.do_string("CreateUnit('test_tank', 1, 20, 0, 0)\n"));
    osc::sim::Unit* tank = find_unit(h, "test_tank");
    REQUIRE(tank);
    osc::sim::UnitCommand patrol;
    patrol.type = osc::sim::CommandType::Patrol;
    patrol.target_pos = tank->position();
    tank->push_command(patrol, true);
    h.sim.tick();
    REQUIRE(tank->command_queue().size() == 1);
    CHECK(tank->command_queue().front().type == osc::sim::CommandType::Patrol);
}

TEST_CASE("A paused factory holds its build without work, and the unit doesn't decay",
          "[session][rules][pause]") {
    BuildRuleHarness h;
    REQUIRE(h.state.do_string("local factory = CreateUnit('test_factory', 1, 0, 0, 0)\n"
                              "IssueBuildFactory({factory}, 'test_tank', 1)\n"));
    osc::sim::Unit* f = find_factory(h);
    REQUIRE(f);
    h.sim.tick();
    h.sim.tick();
    REQUIRE(f->is_building());
    const osc::sim::Entity* tank = h.sim.entity_registry().find(f->build_target_id());
    const osc::f32 frac = tank->fraction_complete();
    f->set_paused(true);
    for (int i = 0; i < 20; ++i) {
        h.sim.tick();
    }
    CHECK(f->is_building());
    CHECK(tank->fraction_complete() == frac);
    f->set_paused(false);
    h.sim.tick();
    CHECK(tank->fraction_complete() > frac);
}

TEST_CASE("A factory paused before it starts makes its unit only on a retry after unpause",
          "[session][rules][pause]") {
    BuildRuleHarness h;
    REQUIRE(h.state.do_string("local factory = CreateUnit('test_factory', 1, 0, 0, 0)\n"
                              "IssueBuildFactory({factory}, 'test_tank', 1)\n"));
    osc::sim::Unit* f = find_factory(h);
    REQUIRE(f);
    f->set_paused(true);
    for (int i = 0; i < 15; ++i) {
        h.sim.tick();
    }
    CHECK(h.sim.entity_registry().count() == 1);
    f->set_paused(false);
    for (int i = 0; i < 3; ++i) {
        h.sim.tick();
        CHECK(h.sim.entity_registry().count() == 1);
    }
    h.sim.tick();
    CHECK(h.sim.entity_registry().count() == 2);
}

TEST_CASE("A paused unit's enhancement waits", "[session][rules][pause]") {
    BuildRuleHarness h;
    REQUIRE(h.state.do_string(
        "__blueprints.test_factory.Enhancements = {Gun = {BuildTime = 100, BuildCostMass = 1,"
        " BuildCostEnergy = 1}}\n"
        "CreateUnit('test_factory', 1, 0, 0, 0)\n"));
    osc::sim::Unit* f = find_factory(h);
    REQUIRE(f);
    osc::sim::UnitCommand enhance;
    enhance.type = osc::sim::CommandType::Enhance;
    enhance.blueprint_id = "Gun";
    f->push_command(enhance, true);
    // Its request is granted the tick after it is made, and worked from the
    // one after that
    h.sim.tick();
    h.sim.tick();
    h.sim.tick();
    REQUIRE(f->is_enhancing());
    const osc::f32 work = f->work_progress();
    REQUIRE(work > 0.0f);
    f->set_paused(true);
    for (int i = 0; i < 5; ++i) {
        h.sim.tick();
    }
    CHECK(f->is_enhancing());
    CHECK(f->work_progress() == work);
    f->set_paused(false);
    h.sim.tick();
    CHECK(f->work_progress() > work);
}

TEST_CASE("unit:SetPaused calls OnPaused, and a paused unit pays what its script leaves on",
          "[session][rules][pause]") {
    BuildRuleHarness h;
    REQUIRE(h.state.do_string("local M = moho.unit_methods\n"
                              "local function unit(maintenance)\n"
                              "  local u = CreateUnit('test_factory', 1, 0, 0, 0)\n"
                              "  u.Maintenance = maintenance\n"
                              "  M.SetConsumptionPerSecondEnergy(u, maintenance + 20)\n"
                              "  M.SetConsumptionActive(u, true)\n"
                              "  u.OnPaused = function(self)\n"
                              "    M.SetConsumptionPerSecondEnergy(self, self.Maintenance)\n"
                              "    M.SetConsumptionActive(self, self.Maintenance > 0)\n"
                              "  end\n"
                              "  return u\n"
                              "end\n"
                              "local shield, builder = unit(5), unit(0)\n"
                              "M.SetPaused(shield, true)\n"
                              "M.SetPaused(builder, true)\n"));
    h.sim.tick();
    CHECK(h.sim.get_army(0)->economy().energy.requested == Catch::Approx(5.0));
}

TEST_CASE("unit:SetPaused pauses only a unit with RULEUCC_Pause or RULEUTC_GenericToggle",
          "[session][rules][pause]") {
    BuildRuleHarness h;
    REQUIRE(
        h.state.do_string("local M = moho.unit_methods\n"
                          "local function paused(command, toggle)\n"
                          "  local u = CreateUnit('test_tank', 1, 0, 0, 0)\n"
                          "  if command then M.AddCommandCap(u, command) end\n"
                          "  if toggle then M.AddToggleCap(u, toggle) end\n"
                          "  M.SetPaused(u, true)\n"
                          "  return M.IsPaused(u)\n"
                          "end\n"
                          "__osc_paused = tostring(paused()) .. ','\n"
                          "  .. tostring(paused('RULEUCC_Pause')) .. ','\n"
                          "  .. tostring(paused(nil, 'RULEUTC_GenericToggle')) .. ','\n"
                          "  .. tostring(paused('RULEUCC_Stop', 'RULEUTC_ProductionToggle'))\n"));
    lua_State* L = h.state.raw();
    lua_getglobal(L, "__osc_paused");
    CHECK(std::string(lua_tostring(L, -1)) == "false,true,true,false");
    lua_pop(L, 1);
}

namespace {

struct ScriptBitHarness : BuildRuleHarness {
    ScriptBitHarness() {
        run("M = moho.unit_methods heard = {}\n"
            "u = CreateUnit('test_tank', 1, 0, 0, 0)\n"
            "u.OnScriptBitSet = function(self, bit) table.insert(heard, 'set' .. bit) end\n"
            "u.OnScriptBitClear = function(self, bit) table.insert(heard, 'clear' .. bit) end\n");
    }
    void run(const std::string& code) {
        const auto r = state.do_string(code);
        if (!r) {
            FAIL(r.error().message);
        }
    }
    std::string text(const std::string& expr) {
        run("__osc_text = tostring(" + expr + ")");
        lua_State* L = state.raw();
        lua_getglobal(L, "__osc_text");
        std::string out = lua_tostring(L, -1);
        lua_pop(L, 1);
        return out;
    }
    std::string heard() { return text("table.concat(heard, ',')"); }
};

} // namespace

TEST_CASE("A script switches only the script bits the unit has the toggle cap for",
          "[session][scriptbit]") {
    ScriptBitHarness h;
    h.run("M.SetScriptBit(u, 'RULEUTC_ShieldToggle', true) "
          "M.ToggleScriptBit(u, 'RULEUTC_ShieldToggle')");
    CHECK(h.text("M.GetScriptBit(u, 'RULEUTC_ShieldToggle')") == "false");
    CHECK(h.heard().empty());

    h.run("M.AddToggleCap(u, 'RULEUTC_ShieldToggle') "
          "M.SetScriptBit(u, 'RULEUTC_ShieldToggle', true)");
    CHECK(h.text("M.GetScriptBit(u, 'RULEUTC_ShieldToggle')") == "true");
    h.run("M.SetScriptBit(u, 'RULEUTC_ShieldToggle', true)");
    CHECK(h.heard() == "set0");
    h.run("M.ToggleScriptBit(u, 'RULEUTC_ShieldToggle') "
          "M.ToggleScriptBit(u, 'RULEUTC_ShieldToggle') "
          "M.RemoveToggleCap(u, 'RULEUTC_ShieldToggle') "
          "M.ToggleScriptBit(u, 'RULEUTC_ShieldToggle') "
          "M.SetScriptBit(u, 'RULEUTC_ShieldToggle', false)");
    CHECK(h.text("M.GetScriptBit(u, 'RULEUTC_ShieldToggle')") == "true");
    CHECK(h.heard() == "set0,clear0,set0");
}

TEST_CASE("A script switches no script bit of a unit aboard a transport", "[session][scriptbit]") {
    ScriptBitHarness h;
    h.run("carrier = CreateUnit('test_tank', 1, 0, 0, 0)");
    h.sim.entity_registry().for_each_unit([](osc::sim::Entity& e) {
        static_cast<osc::sim::Unit&>(e).set_motion_type("RULEUMT_Land");
    });
    h.run("M.AddToggleCap(u, 'RULEUTC_CloakToggle') moho.entity_methods.AttachTo(u, carrier, -1)");
    REQUIRE(h.text("M.IsUnitState(u, 'Attached')") == "true");
    h.run("M.ToggleScriptBit(u, 'RULEUTC_CloakToggle')");
    CHECK(h.heard() == "set8");
    h.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
        if (!e.parent_entity_id()) {
            static_cast<osc::sim::Unit&>(e).add_category("TRANSPORTATION");
        }
    });
    h.run("M.ToggleScriptBit(u, 'RULEUTC_CloakToggle') "
          "M.SetScriptBit(u, 'RULEUTC_CloakToggle', false)");
    CHECK(h.heard() == "set8");
    h.run("moho.entity_methods.DetachFrom(u) M.ToggleScriptBit(u, 'RULEUTC_CloakToggle')");
    CHECK(h.heard() == "set8,clear8");
}

namespace {

osc::sim::Unit* enhancing_factory(BuildRuleHarness& h) {
    REQUIRE(h.state.do_string(
        "__blueprints.test_factory.Enhancements = {Gun = {BuildTime = 100, BuildCostMass = 1,"
        " BuildCostEnergy = 1}}\n"
        "__osc_factory = CreateUnit('test_factory', 1, 0, 0, 0)\n"
        "local M = moho.unit_methods\n"
        "__osc_factory.OnPaused = function(self) M.SetConsumptionActive(self, false) end\n"
        "__osc_factory.OnUnpaused = function(self)\n"
        "  if M.IsUnitState(self, 'Upgrading') then M.SetConsumptionActive(self, true) end\n"
        "end\n"));
    osc::sim::Unit* f = find_factory(h);
    REQUIRE(f);
    osc::sim::UnitCommand enhance;
    enhance.type = osc::sim::CommandType::Enhance;
    enhance.blueprint_id = "Gun";
    f->push_command(enhance, true);
    return f;
}

} // namespace

TEST_CASE("An enhancement begun while paused pays without progress", "[session][rules][pause]") {
    BuildRuleHarness h;
    osc::sim::Unit* f = enhancing_factory(h);
    f->set_paused(true);
    for (int i = 0; i < 3; ++i) {
        h.sim.tick();
    }
    REQUIRE(f->is_enhancing());
    CHECK(f->work_progress() == 0.0f);
    const double rate = f->build_rate() / 100.0;
    CHECK(h.sim.get_army(0)->economy().energy.requested == Catch::Approx(rate));
}

TEST_CASE("StopSiloBuild zeroes the work progress of a unit building or enhancing, whose work goes "
          "on from its own the next tick",
          "[session][rules][silo]") {
    const bool enhancing = GENERATE(false, true);
    CAPTURE(enhancing);
    BuildRuleHarness h;
    osc::sim::Unit* f = nullptr;
    if (enhancing) {
        f = enhancing_factory(h);
    } else {
        REQUIRE(h.state.do_string("__osc_factory = CreateUnit('test_factory', 1, 0, 0, 0)\n"
                                  "IssueBuildFactory({__osc_factory}, 'test_tank', 1)\n"));
        f = find_factory(h);
    }
    REQUIRE(f);
    auto launcher = std::make_unique<osc::sim::Weapon>();
    launcher->counted_projectile = true;
    f->add_weapon(std::move(launcher));
    osc::test::tick_until([&] { h.sim.tick(); }, "it works", 20,
                          [&] {
                              return (enhancing ? f->is_enhancing() : f->is_building()) &&
                                     f->work_progress() > 0.0f;
                          });
    h.sim.tick();
    const osc::f32 work = f->work_progress();
    REQUIRE(h.state.do_string("moho.unit_methods.StopSiloBuild(__osc_factory)\n"));
    CHECK(f->work_progress() == 0.0f);
    h.sim.tick();
    CHECK((enhancing ? f->is_enhancing() : f->is_building()));
    CHECK(f->work_progress() > work);
}

TEST_CASE("An enhancing unit is Upgrading, so its OnUnpaused resumes paying",
          "[session][rules][pause]") {
    BuildRuleHarness h;
    osc::sim::Unit* f = enhancing_factory(h);
    h.sim.tick();
    REQUIRE(f->is_enhancing());
    REQUIRE(h.state.do_string("moho.unit_methods.SetPaused(__osc_factory, true)\n"));
    h.sim.tick();
    CHECK(h.sim.get_army(0)->economy().energy.requested == 0.0);
    REQUIRE(h.state.do_string("moho.unit_methods.SetPaused(__osc_factory, false)\n"));
    h.sim.tick();
    CHECK(h.sim.get_army(0)->economy().energy.requested > 0.0);
}

namespace {

struct UpgradeHarness {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};
    osc::sim::Unit* factory = nullptr;

    UpgradeHarness() {
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        sim.add_army("ARMY_1", "ARMY_1");
        lua_State* L = state.raw();
        for (const char* bp : {
                 "return {BlueprintId = 'f1', CategoriesHash = {STRUCTURE = true, FACTORY = true},"
                 " Economy = {BuildRate = 20, BuildTime = 100, BuildCostMass = 10,"
                 " BuildCostEnergy = 10, BuildableCategory = {'MOBILE TECH1', 'f2'}},"
                 " General = {UpgradesTo = 'f2'}, Defense = {MaxHealth = 100}}",
                 "return {BlueprintId = 'f2', CategoriesHash = {STRUCTURE = true, FACTORY = true},"
                 " Economy = {BuildRate = 20, BuildTime = 100, BuildCostMass = 10,"
                 " BuildCostEnergy = 10, BuildableCategory = {'MOBILE', 'f3'}},"
                 " General = {UpgradesFrom = 'f1', UpgradesTo = 'f3'}, Defense = {MaxHealth = "
                 "100}}",
                 "return {BlueprintId = 'f3', CategoriesHash = {STRUCTURE = true, FACTORY = true},"
                 " Economy = {BuildRate = 20, BuildTime = 100, BuildCostMass = 10,"
                 " BuildCostEnergy = 10, BuildableCategory = {'MOBILE'}},"
                 " General = {UpgradesFrom = 'f2'}, Defense = {MaxHealth = 100}}",
                 "return {BlueprintId = 't1', CategoriesHash = {MOBILE = true, TECH1 = true},"
                 " Economy = {BuildTime = 10, BuildCostMass = 1, BuildCostEnergy = 1},"
                 " Defense = {MaxHealth = 10}}",
                 "return {BlueprintId = 't2', CategoriesHash = {MOBILE = true, TECH2 = true},"
                 " Economy = {BuildTime = 10, BuildCostMass = 1, BuildCostEnergy = 1},"
                 " Defense = {MaxHealth = 10}}",
             }) {
            REQUIRE(state.do_string(bp).ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        }
        store.expose_to_lua(L);
        REQUIRE(state.do_string(kAllowBuilds).ok());
        REQUIRE(state.do_string("CreateUnit('f1', 1, 0, 0, 0)").ok());
        sim.entity_registry().for_each_unit(
            [&](osc::sim::Entity& e) { factory = static_cast<osc::sim::Unit*>(&e); });
        REQUIRE(factory);
        factory->economy().production_mass = 100.0;
        factory->economy().production_energy = 100.0;
        factory->economy().production_active = true;
        factory->economy().natural_producer = true;
    }

    void queue(osc::sim::CommandType type, const char* bp) {
        osc::sim::UnitCommand c;
        c.type = type;
        c.blueprint_id = bp;
        factory->push_command(c, false);
    }

    std::string shown() const {
        std::string s;
        for (const auto& g : factory->factory_queue()) {
            s += (s.empty() ? "" : " ") + g.blueprint_id + "x" + std::to_string(g.count);
        }
        return s;
    }
};

} // namespace

TEST_CASE("A factory's queue shows its upgrade orders", "[session][rules]") {
    using osc::sim::CommandType;
    UpgradeHarness h;
    h.queue(CommandType::BuildFactory, "t1");
    h.queue(CommandType::Upgrade, "f2");
    h.queue(CommandType::BuildFactory, "t2");
    CHECK(h.shown() == "t1x1 f2x1 t2x1");
}

TEST_CASE("Taking a queued upgrade off the factory's queue drops what only it led to",
          "[session][rules]") {
    using osc::sim::CommandType;
    UpgradeHarness h;
    h.queue(CommandType::BuildFactory, "t1");
    h.queue(CommandType::Upgrade, "f2");
    h.queue(CommandType::BuildFactory, "t2");
    h.queue(CommandType::Upgrade, "f3");
    h.queue(CommandType::BuildFactory, "t1");
    REQUIRE(h.shown() == "t1x1 f2x1 t2x1 f3x1 t1x1");

    h.factory->decrease_build_count(2, 1, h.sim.entity_registry(), h.state.raw());
    CHECK(h.shown() == "t1x2");
    CHECK(h.factory->command_queue().size() == 2);
}

TEST_CASE("Taking an upgrade under way off the factory's queue ends it", "[session][rules]") {
    UpgradeHarness h;
    h.queue(osc::sim::CommandType::Upgrade, "f2");
    h.sim.tick();
    REQUIRE(h.factory->is_building());
    const osc::sim::EntityId upgrade = h.factory->build_target_id();
    REQUIRE(h.shown() == "f2x1");

    h.factory->decrease_build_count(1, 1, h.sim.entity_registry(), h.state.raw());
    CHECK(h.factory->command_queue().empty());
    CHECK_FALSE(h.factory->is_building());
    const osc::sim::Entity* left = h.sim.entity_registry().find(upgrade);
    CHECK((!left || left->destroyed()));
}

TEST_CASE("A stopped upgrade takes its unfinished unit with it", "[session][rules]") {
    UpgradeHarness h;
    lua_State* L = h.state.raw();
    lua_pushstring(L, "__f");
    lua_rawgeti(L, LUA_REGISTRYINDEX, h.factory->lua_table_ref());
    lua_settable(L, LUA_GLOBALSINDEX);
    REQUIRE(h.state
                .do_string("__heard = ''\n"
                           "function __f:OnFailedToBuild() __heard = __heard .. 'failed ' end\n"
                           "function __f:OnStopBuild(u, order)\n"
                           "  __heard = __heard .. 'stop ' .. order .. ' ' ..\n"
                           "            tostring(u == __frame)\n"
                           "end")
                .ok());
    h.queue(osc::sim::CommandType::Upgrade, "f2");
    h.sim.tick();
    h.sim.tick();
    REQUIRE(h.factory->is_building());
    const osc::sim::EntityId upgrade = h.factory->build_target_id();
    lua_pushstring(L, "__frame");
    lua_rawgeti(L, LUA_REGISTRYINDEX, h.sim.entity_registry().find(upgrade)->lua_table_ref());
    lua_settable(L, LUA_GLOBALSINDEX);
    REQUIRE(
        h.state.do_string("function __frame:OnFailedToBeBuilt() __heard = __heard .. 'frame ' end")
            .ok());

    SECTION("by Stop") {
        osc::sim::UnitCommand stop;
        stop.type = osc::sim::CommandType::Stop;
        h.sim.route_command({h.factory->entity_id()}, stop, true);
    }
    SECTION("by taking its order off") {
        osc::sim::SimContext ctx = h.sim.sim_context();
        ctx.L = L;
        h.factory->remove_command(h.factory->command_queue().front().command_id, ctx);
    }
    h.sim.tick();

    const osc::sim::Entity* left = h.sim.entity_registry().find(upgrade);
    CHECK((!left || left->destroyed()));
    CHECK_FALSE(h.factory->destroyed());
    CHECK_FALSE(h.factory->is_building());
    CHECK_FALSE(h.factory->economy().consumption_active);
    CHECK(h.factory->work_progress() == 0.0f);
    lua_pushstring(L, "__heard");
    lua_gettable(L, LUA_GLOBALSINDEX);
    CHECK(std::string(lua_tostring(L, -1)) == "failed frame stop Upgrade true");
    lua_pop(L, 1);
}

TEST_CASE("Every way of clearing the queue cancels the build or upgrade under way",
          "[session][rules]") {
    const auto [type, order] =
        GENERATE(std::pair{osc::sim::CommandType::BuildFactory, std::string("FactoryBuild")},
                 std::pair{osc::sim::CommandType::Upgrade, std::string("Upgrade")});
    const std::string path =
        GENERATE("a player's Stop", "IssueClearCommands({__f})", "__f:Stop()",
                 "IssueToUnitClearCommands(__f)", "platoon:Stop()", "a new order");
    CAPTURE(order, path);
    UpgradeHarness h;
    lua_State* L = h.state.raw();
    const auto run = [&](const std::string& code) {
        const auto r = h.state.do_string(code);
        INFO((r.ok() ? std::string() : r.error().message));
        REQUIRE(r.ok());
    };
    lua_pushstring(L, "__f");
    lua_rawgeti(L, LUA_REGISTRYINDEX, h.factory->lua_table_ref());
    lua_settable(L, LUA_GLOBALSINDEX);
    run("__unit_class = {__index = function(_, k)\n"
        "  return moho.unit_methods[k] or moho.entity_methods[k]\n"
        "end}\n"
        "setmetatable(__f, __unit_class)");
    REQUIRE(h.state
                .do_string("__heard = ''\n"
                           "function __f:OnFailedToBuild() __heard = __heard .. 'failed ' end\n"
                           "function __f:OnStopBuild(u, order)\n"
                           "  __heard = __heard .. 'stop ' .. order .. ' ' ..\n"
                           "            tostring(u == __frame)\n"
                           "end")
                .ok());
    h.queue(type, type == osc::sim::CommandType::Upgrade ? "f2" : "t1");
    h.sim.tick();
    h.sim.tick();
    REQUIRE(h.factory->is_building());
    const osc::sim::EntityId frame = h.factory->build_target_id();
    lua_pushstring(L, "__frame");
    lua_rawgeti(L, LUA_REGISTRYINDEX, h.sim.entity_registry().find(frame)->lua_table_ref());
    lua_settable(L, LUA_GLOBALSINDEX);
    REQUIRE(h.state
                .do_string("function __frame:OnFailedToBeBuilt()\n"
                           "  __heard = __heard .. 'frame '\n"
                           "  if not IsDestroyed(self) then self:Destroy() end\n"
                           "end")
                .ok());

    if (path == "a player's Stop") {
        osc::sim::UnitCommand stop;
        stop.type = osc::sim::CommandType::Stop;
        h.sim.route_command({h.factory->entity_id()}, stop, true);
    } else if (path == "a new order") {
        osc::sim::UnitCommand next;
        next.type = osc::sim::CommandType::BuildFactory;
        next.blueprint_id = "t1";
        h.sim.route_command({h.factory->entity_id()}, next, true);
    } else if (path == "platoon:Stop()") {
        osc::sim::Platoon* platoon = h.sim.army_at(0)->create_platoon("");
        platoon->add_unit(h.factory->entity_id());
        platoon->set_unit_squad(h.factory->entity_id(), "Attack");
        lua_pushstring(L, "__p");
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, platoon);
        lua_rawset(L, -3);
        lua_settable(L, LUA_GLOBALSINDEX);
        run("moho.platoon_methods.Stop(__p)");
    } else {
        run(path);
    }

    const osc::sim::Entity* left = h.sim.entity_registry().find(frame);
    CHECK((!left || left->destroyed()));
    CHECK_FALSE(h.factory->destroyed());
    CHECK_FALSE(h.factory->build_target_id());
    CHECK_FALSE(h.factory->economy().consumption_active);
    CHECK(h.factory->work_progress() == 0.0f);
    lua_pushstring(L, "__heard");
    lua_gettable(L, LUA_GLOBALSINDEX);
    CHECK(std::string(lua_tostring(L, -1)) == "failed frame stop " + order + " true");
    lua_pop(L, 1);

    h.sim.tick();
    CHECK(h.factory->build_target_id() != frame);
}

TEST_CASE("A factory's build and an upgrade tell OnStartBuild and OnStopBuild their order",
          "[session][rules]") {
    const auto [type, bp, order] =
        GENERATE(std::tuple{osc::sim::CommandType::BuildFactory, "t1", "FactoryBuild"},
                 std::tuple{osc::sim::CommandType::Upgrade, "f2", "Upgrade"});
    CAPTURE(order);
    UpgradeHarness h;
    lua_State* L = h.state.raw();
    lua_pushstring(L, "__f");
    lua_rawgeti(L, LUA_REGISTRYINDEX, h.factory->lua_table_ref());
    lua_settable(L, LUA_GLOBALSINDEX);
    REQUIRE(h.state
                .do_string("__heard = ''\n"
                           "function __f:OnStartBuild(u, order)\n"
                           "  __heard = __heard .. 'start ' .. tostring(order) .. ' '\n"
                           "end\n"
                           "function __f:OnStopBuild(u, order)\n"
                           "  __heard = __heard .. 'stop ' .. tostring(order) .. ' '\n"
                           "end")
                .ok());
    h.queue(type, bp);
    tick_until([&] { h.sim.tick(); }, "the factory finishes its order", 200,
               [&] { return h.factory->command_queue().empty(); });
    lua_pushstring(L, "__heard");
    lua_gettable(L, LUA_GLOBALSINDEX);
    CHECK(std::string(lua_tostring(L, -1)) ==
          "start " + std::string(order) + " stop " + std::string(order) + " ");
    lua_pop(L, 1);
}

TEST_CASE("A factory's build hears OnAssignedFocusEntity before OnStartBuild, and an upgrade "
          "hears it twice",
          "[session][rules][focus]") {
    // CBuildTaskHelper::SetFocus calls it, self alone, before OnStartBuild;
    // CUnitUpgradeTask::TaskTick sets the focus itself first
    const auto [type, bp, heard] = GENERATE(
        std::tuple{osc::sim::CommandType::BuildFactory, "t1", "focus 0 start FactoryBuild "},
        std::tuple{osc::sim::CommandType::Upgrade, "f2", "focus 0 focus 0 start Upgrade "});
    CAPTURE(heard);
    UpgradeHarness h;
    lua_State* L = h.state.raw();
    lua_pushstring(L, "__f");
    lua_rawgeti(L, LUA_REGISTRYINDEX, h.factory->lua_table_ref());
    lua_settable(L, LUA_GLOBALSINDEX);
    REQUIRE(h.state
                .do_string("__heard = ''\n"
                           "function __f:OnAssignedFocusEntity(...)\n"
                           "  __heard = __heard .. 'focus ' .. arg.n .. ' '\n"
                           "end\n"
                           "function __f:OnStartBuild(u, order)\n"
                           "  __heard = __heard .. 'start ' .. tostring(order) .. ' '\n"
                           "end")
                .ok());
    h.queue(type, bp);
    tick_until([&] { h.sim.tick(); }, "the factory starts its order", 20,
               [&] { return h.factory->is_building(); });
    lua_pushstring(L, "__heard");
    lua_gettable(L, LUA_GLOBALSINDEX);
    CHECK(std::string(lua_tostring(L, -1)) == heard);
    lua_pop(L, 1);
}

TEST_CASE("A factory whose script clears its orders as it hears OnAssignedFocusEntity is still "
          "told the order it started, and builds nothing",
          "[session][rules][focus]") {
    // The callback runs inside the build's start, and IssueClearCommands
    // takes the order (and the start's `cmd` with it) at once: the start
    // reads nothing of the order after its scripts, nor does its caller
    const auto [type, bp, heard] =
        GENERATE(std::tuple{osc::sim::CommandType::BuildFactory, "t1", "focus start FactoryBuild "},
                 std::tuple{osc::sim::CommandType::Upgrade, "f2", "focus focus start Upgrade "});
    CAPTURE(heard);
    UpgradeHarness h;
    lua_State* L = h.state.raw();
    lua_pushstring(L, "__f");
    lua_rawgeti(L, LUA_REGISTRYINDEX, h.factory->lua_table_ref());
    lua_settable(L, LUA_GLOBALSINDEX);
    REQUIRE(h.state
                .do_string("__heard = ''\n"
                           "function __f:OnAssignedFocusEntity()\n"
                           "  __heard = __heard .. 'focus '\n"
                           "  IssueClearCommands({self})\n"
                           "end\n"
                           "function __f:OnStartBuild(u, order)\n"
                           "  __heard = __heard .. 'start ' .. tostring(order) .. ' '\n"
                           "end")
                .ok());
    const auto told = [&] {
        lua_pushstring(L, "__heard");
        lua_gettable(L, LUA_GLOBALSINDEX);
        std::string s = lua_tostring(L, -1);
        lua_pop(L, 1);
        return s;
    };
    h.queue(type, bp);
    tick_until([&] { h.sim.tick(); }, "the factory starts its order", 20,
               [&] { return told().find("start") != std::string::npos; });
    CHECK(told() == heard);
    CHECK(h.factory->command_queue().empty());
    for (int i = 0; i < 3; ++i) h.sim.tick();
    CHECK(told() == heard);
    CHECK_FALSE(h.factory->is_building());
    CHECK(h.factory->command_queue().empty());
}

TEST_CASE("Unit:SetFocusEntity tells the unit's script, and ClearFocusEntity doesn't",
          "[session][rules][focus]") {
    // faf-re cfunc_UnitSetFocusEntityL and cfunc_UnitClearFocusEntityL
    UpgradeHarness h;
    lua_State* L = h.state.raw();
    lua_pushstring(L, "__f");
    lua_rawgeti(L, LUA_REGISTRYINDEX, h.factory->lua_table_ref());
    lua_settable(L, LUA_GLOBALSINDEX);
    REQUIRE(h.state
                .do_string("__t = CreateUnit('t1', 1, 5, 0, 5)\n"
                           "__heard = ''\n"
                           "function __f:OnAssignedFocusEntity(...)\n"
                           "  __heard = __heard .. 'focus ' .. arg.n .. ' '\n"
                           "end\n"
                           "moho.unit_methods.SetFocusEntity(__f, __t)\n"
                           "__heard = __heard .. 'set '\n"
                           "moho.unit_methods.ClearFocusEntity(__f)\n"
                           "moho.unit_methods.SetFocusEntity(__f, nil)\n"
                           "__heard = __heard .. 'cleared'")
                .ok());
    lua_pushstring(L, "__heard");
    lua_gettable(L, LUA_GLOBALSINDEX);
    CHECK(std::string(lua_tostring(L, -1)) == "focus 0 set cleared");
    lua_pop(L, 1);
}

TEST_CASE("A platoon's AttackTarget and GuardTarget go behind its units' orders",
          "[session][rules]") {
    const std::string call = GENERATE("AttackTarget", "GuardTarget");
    CAPTURE(call);
    UpgradeHarness h;
    lua_State* L = h.state.raw();
    REQUIRE(h.state.do_string("__t = CreateUnit('t1', 1, 5, 0, 5)").ok());
    osc::sim::Unit* tank = nullptr;
    h.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
        if (&e != h.factory) {
            tank = static_cast<osc::sim::Unit*>(&e);
        }
    });
    REQUIRE(tank);
    tank->add_command_cap("RULEUCC_Guard");
    osc::sim::UnitCommand move;
    move.type = osc::sim::CommandType::Move;
    move.target_pos = {50.0f, 0.0f, 50.0f};
    tank->push_command(move, false);
    osc::sim::Platoon* platoon = h.sim.army_at(0)->create_platoon("");
    platoon->add_unit(tank->entity_id());
    platoon->set_unit_squad(tank->entity_id(), "Attack");
    lua_pushstring(L, "__p");
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, platoon);
    lua_rawset(L, -3);
    lua_settable(L, LUA_GLOBALSINDEX);
    lua_pushstring(L, "__f");
    lua_rawgeti(L, LUA_REGISTRYINDEX, h.factory->lua_table_ref());
    lua_settable(L, LUA_GLOBALSINDEX);

    REQUIRE(h.state.do_string("moho.platoon_methods." + call + "(__p, __f)").ok());
    REQUIRE(tank->command_queue().size() == 2);
    CHECK(tank->command_queue().front().type == osc::sim::CommandType::Move);
}

TEST_CASE("A platoon's FindClosestUnit reads its alliance in any case, as SCR_GetEnum",
          "[session][platoon]") {
    // Retail's AttackForceAI asks FindClosestUnit('attack', 'enemy', ...);
    // compared exactly, 'enemy' matched no alliance and the platoon was
    // handed its own closest unit to attack.
    UpgradeHarness h;
    h.sim.add_army("ARMY_2", "ARMY_2");
    lua_State* L = h.state.raw();
    REQUIRE(h.state
                .do_string("__mine = CreateUnit('t1', 1, 5, 0, 5) "
                           "__theirs = CreateUnit('t1', 2, 40, 0, 40)")
                .ok());
    osc::sim::Platoon* platoon = h.sim.army_at(0)->create_platoon("");
    platoon->add_unit(h.factory->entity_id());
    platoon->set_unit_squad(h.factory->entity_id(), "Attack");
    lua_pushstring(L, "__p");
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, platoon);
    lua_rawset(L, -3);
    lua_settable(L, LUA_GLOBALSINDEX);
    lua_pushstring(L, "__f");
    lua_rawgeti(L, LUA_REGISTRYINDEX, h.factory->lua_table_ref());
    lua_settable(L, LUA_GLOBALSINDEX);

    const auto r = h.state.do_string(R"(
        local find = moho.platoon_methods.FindClosestUnit
        for _, name in {'enemy', 'Enemy', 'ENEMY', 'ALLIANCE_Enemy'} do
            if find(__p, 'Attack', name, true, nil) ~= __theirs then
                error(name .. ': not the enemy')
            end
        end
        local own = find(__p, 'attack', 'ally', true, nil)
        if own ~= __f and own ~= __mine then error('ally: not its own army') end
        if pcall(find, __p, 'Attack', 'bogus', true, nil) then error('bogus was taken') end
    )");
    if (!r) FAIL(r.error().message);
}

TEST_CASE("IssueStop queues a Stop behind the build under way, which finishes",
          "[session][rules]") {
    const std::string call = GENERATE("IssueStop({__f})", "IssueToUnitStop(__f)");
    CAPTURE(call);
    UpgradeHarness h;
    lua_State* L = h.state.raw();
    lua_pushstring(L, "__f");
    lua_rawgeti(L, LUA_REGISTRYINDEX, h.factory->lua_table_ref());
    lua_settable(L, LUA_GLOBALSINDEX);
    h.queue(osc::sim::CommandType::BuildFactory, "t1");
    h.sim.tick();
    h.sim.tick();
    REQUIRE(h.factory->is_building());
    const osc::sim::EntityId frame = h.factory->build_target_id();

    REQUIRE(h.state.do_string(call).ok());
    REQUIRE(h.factory->command_queue().size() == 2);
    CHECK(h.factory->command_queue().back().type == osc::sim::CommandType::Stop);
    CHECK(h.factory->build_target_id() == frame);

    tick_until([&] { h.sim.tick(); }, "the build finishes and the Stop runs", 100,
               [&] { return h.factory->command_queue().empty(); });
    const auto* built = static_cast<const osc::sim::Unit*>(h.sim.entity_registry().find(frame));
    REQUIRE(built);
    CHECK_FALSE(built->destroyed());
    CHECK_FALSE(built->is_being_built());
}

namespace {

/// Factories in a row, 10 apart, making more than their builds use: `count` of them, as the Lua
/// globals f1, f2...
struct AssistHarness : BuildRuleHarness {
    std::vector<osc::sim::Unit*> f;
    int now = 0;

    explicit AssistHarness(int count) {
        REQUIRE(state.do_string("local bp = __blueprints.test_factory\n"
                                "bp.Economy.BuildableCategory = {'MOBILE LAND'}\n"
                                "bp.General.CommandCaps.RULEUCC_Guard = true\n"));
        run("for i = 1, " + std::to_string(count) +
            " do _G['f' .. i] = CreateUnit('test_factory', 1, 10 * i, 0, 0) end");
        for (int i = 1; i <= count; ++i) {
            lua_getglobal(state.raw(), ("f" + std::to_string(i)).c_str());
            lua_pushstring(state.raw(), "_c_object");
            lua_rawget(state.raw(), -2);
            f.push_back(static_cast<osc::sim::Unit*>(lua_touserdata(state.raw(), -1)));
            lua_pop(state.raw(), 2);
            REQUIRE(f.back());
            auto& economy = f.back()->economy();
            economy.production_mass = economy.production_energy = 100.0;
            economy.production_active = economy.natural_producer = true;
        }
    }
    void run(const std::string& code) {
        const auto r = state.do_string(code);
        if (!r) {
            FAIL(r.error().message);
        }
    }
    void tick() {
        sim.tick();
        ++now;
    }
    void tick_to(int then) {
        while (now < then) {
            tick();
        }
    }
    /// The tick `u` next begins a build at.
    int next_build(const osc::sim::Unit& u) {
        tick_until([&] { tick(); }, "the build under way ends", 400,
                   [&] { return !u.is_building(); });
        return begins(u);
    }
    int begins(const osc::sim::Unit& u) {
        tick_until([&] { tick(); }, "a build begins", 400, [&] { return u.is_building(); });
        return now;
    }
    /// The tick `u`'s build under way is done at.
    int built(const osc::sim::Unit& u) {
        tick_until([&] { tick(); }, "the build is done", 400, [&] { return !u.is_building(); });
        return now;
    }
};

} // namespace

TEST_CASE("A factory assisting another begins its builds when the original game's does",
          "[session][rules]") {
    AssistHarness h(2);
    // As long as the build of the game measured, where the helper began at ticks 14 and 155.
    h.run("__blueprints.test_tank.Economy.BuildTime = 266");
    h.tick_to(7);
    h.run("IssueBuildFactory({f1}, 'test_tank', 9)\n"
          "IssueFactoryAssist({f2}, f1)");
    CHECK(h.begins(*h.f[0]) == 8);
    CHECK(h.begins(*h.f[1]) == 14);
    CHECK(h.next_build(*h.f[1]) == 155);
}

TEST_CASE("A factory assisting another looks for work every 6 ticks, and begins it 6 later",
          "[session][rules]") {
    const auto [given, begins] = GENERATE(table<int, int>({{0, 7}, {1, 13}, {6, 13}, {7, 19}}));
    CAPTURE(given);
    AssistHarness h(2);
    h.run("IssueFactoryAssist({f2}, f1)");
    h.tick_to(given);
    h.run("IssueBuildFactory({f1}, 'test_tank', 2)");
    CHECK(h.begins(*h.f[1]) == begins);
}

TEST_CASE("A factory assisting another looks for work as its last build rolls off",
          "[session][rules]") {
    const auto [busy, waits] = GENERATE(table<int, int>({{0, 7}, {5, 16}, {12, 25}}));
    CAPTURE(busy);
    AssistHarness h(2);
    h.run("IssueBuildFactory({f1}, 'test_tank', 9)\n"
          "IssueFactoryAssist({f2}, f1)");
    h.begins(*h.f[1]);
    const int built = h.built(*h.f[1]);
    h.f[1]->set_busy(busy > 0);
    h.tick_to(built + busy);
    h.f[1]->set_busy(false);
    CHECK(h.begins(*h.f[1]) == built + waits);
}

TEST_CASE("A factory's own builds begin 6 ticks after its guard finds them", "[session][rules]") {
    const std::string own = GENERATE("two orders", "an order of two", "a repeating order");
    const bool guards = GENERATE(true, false);
    CAPTURE(own, guards);
    AssistHarness h(2);
    if (guards) {
        h.run("IssueFactoryAssist({f2}, f1)");
    }
    h.run("IssueBuildFactory({f2}, 'test_tank', 1)");
    if (own == "two orders") {
        h.run("IssueBuildFactory({f2}, 'test_experimental', 1)");
    } else if (own == "an order of two") {
        h.f[1]->increase_build_count(1, 1);
    } else {
        h.f[1]->set_repeat_queue(true);
    }
    CHECK(h.begins(*h.f[1]) == (guards ? 7 : 1));
    int wait = guards ? 7 : 1;
    if (!guards && own == "a repeating order") {
        wait = 2;
    }
    int built = 0;
    if (!guards && own == "an order of two") {
        tick_until([&] { h.tick(); }, "the first is built", 100,
                   [&] { return finished_units(h) == 1; });
        built = h.now;
    } else {
        built = h.built(*h.f[1]);
    }
    CHECK(h.begins(*h.f[1]) == built + wait);
}

TEST_CASE("A paused factory takes a build for the one it assists, and begins it 9 ticks on at a "
          "time",
          "[session][rules]") {
    const auto [paused, begins] = GENERATE(table<int, int>({{6, 7}, {7, 16}, {16, 25}}));
    CAPTURE(paused);
    AssistHarness h(2);
    h.run("IssueBuildFactory({f1}, 'test_tank', 2)\n"
          "IssueFactoryAssist({f2}, f1)");
    h.f[1]->set_paused(true);
    h.tick();
    CHECK(h.f[0]->command_queue().size() == 1);
    h.tick_to(paused);
    h.f[1]->set_paused(false);
    CHECK(h.begins(*h.f[1]) == begins);
}

TEST_CASE("At the unit cap an assisting factory takes the order and tries it at its build's ticks",
          "[session][rules]") {
    const auto [capped, begins] = GENERATE(table<int, int>({{0, 7}, {6, 7}, {7, 16}, {16, 25}}));
    CAPTURE(capped);
    AssistHarness h(2);
    h.run("IssueBuildFactory({f1}, 'test_tank', 2)\n"
          "IssueFactoryAssist({f2}, f1)");
    if (capped > 0) {
        h.sim.get_army(0)->set_unit_cap(2);
    }
    h.tick_to(capped);
    if (capped > 0) {
        CHECK(h.f[0]->command_queue().size() == 1);
        CHECK(h.f[1]->assist_pending_bp() == "test_tank");
        CHECK_FALSE(h.f[1]->is_building());
    }
    h.f[0]->set_paused(true);
    h.sim.get_army(0)->set_unit_cap(100);
    CHECK(h.begins(*h.f[1]) == begins);
    CHECK(h.f[0]->command_queue().size() == 1);
}

namespace {

/// f1 assists f2, which assists f3. f3 is paused, a tank its order under way.
struct ChainHarness : AssistHarness {
    osc::sim::Unit& a = *f[0];
    osc::sim::Unit& b = *f[1];
    osc::sim::Unit& c = *f[2];

    ChainHarness() : AssistHarness(3) {
        c.set_paused(true);
        run("IssueBuildFactory({f3}, 'test_tank', 1)\n"
            "IssueFactoryAssist({f2}, f3)");
        tick();
    }
    /// Of f3's orders b takes the first it may, and holds it.
    void occupy_b() {
        b.set_paused(true);
        run("IssueBuildFactory({f3}, 'test_tank', 1)");
        tick_until([&] { tick(); }, "b takes an order", 10,
                   [&] { return c.command_queue().size() == 1; });
    }
    std::string builds(const osc::sim::Unit& u) {
        begins(u);
        return sim.entity_registry().find(u.build_target_id())->blueprint_id();
    }
};

} // namespace

TEST_CASE("A factory assisting one that assists a third builds the third's orders",
          "[session][rules]") {
    const bool repeats = GENERATE(false, true);
    const bool raised = GENERATE(false, true);
    CAPTURE(repeats, raised);
    ChainHarness h;
    h.occupy_b();
    h.run("IssueBuildFactory({f3}, 'test_experimental', 1)\n"
          "IssueBuildFactory({f3}, 'test_tank', 1)\n"
          "IssueFactoryAssist({f1}, f2)");
    h.c.set_repeat_queue(repeats);
    if (raised) {
        h.c.increase_build_count(2, 1);
    }
    CHECK(h.builds(h.a) == "test_experimental");
    CHECK(factory_orders(h.c) == (raised    ? "test_tank test_experimental test_tank"
                                  : repeats ? "test_tank test_tank test_experimental"
                                            : "test_tank test_tank"));
}

TEST_CASE("A factory assisting one with builds of its own to spare takes them, not a third's",
          "[session][rules]") {
    const std::string own = GENERATE("one", "one of two", "one, repeating");
    CAPTURE(own);
    ChainHarness h;
    h.run("__blueprints.test_experimental.Economy.BuildTime = 1000\n"
          "IssueBuildFactory({f2}, 'test_experimental', 1)");
    if (own == "one of two") {
        h.b.increase_build_count(1, 1);
    } else if (own == "one, repeating") {
        h.b.set_repeat_queue(true);
    }
    h.begins(h.b);
    const osc::sim::EntityId frame = h.b.build_target_id();
    h.run("IssueBuildFactory({f3}, 'test_tank', 1)\n"
          "IssueFactoryAssist({f1}, f2)");
    const bool spare = own != "one";
    CHECK(h.builds(h.a) == (spare ? "test_experimental" : "test_tank"));
    CHECK(factory_orders(h.b) == "test_experimental");
    CHECK(factory_orders(h.c) == (spare ? "test_tank test_tank" : "test_tank"));
    CHECK(h.b.build_target_id() == frame);
}

TEST_CASE("A chain of assisting factories that loops back ends where it does", "[session][rules]") {
    const int back_to = GENERATE(1, 2);
    CAPTURE(back_to);
    AssistHarness h(4);
    h.run("IssueFactoryAssist({f1}, f2)\n"
          "IssueFactoryAssist({f2}, f3)\n"
          "IssueFactoryAssist({f3}, f4)\n"
          "IssueFactoryAssist({f4}, f" +
          std::to_string(back_to) + ")");
    h.tick_to(20);
    for (const osc::sim::Unit* u : h.f) {
        CHECK_FALSE(u->is_building());
        CHECK(u->command_queue().size() == 1);
    }
    h.f[1]->set_paused(true);
    h.f[2]->set_paused(true);
    h.run("IssueBuildFactory({f4}, 'test_tank', 4)");
    h.begins(*h.f[0]);
}

TEST_CASE("A unit built down a chain of assisting factories takes the rally of the one it is for",
          "[session][rules]") {
    const bool gone = GENERATE(false, true);
    CAPTURE(gone);
    ChainHarness h;
    h.occupy_b();
    std::vector<osc::u32> rallies;
    for (osc::sim::Unit* u : h.f) {
        osc::sim::UnitCommand guard;
        guard.type = osc::sim::CommandType::Guard;
        guard.target_id = h.b.entity_id();
        h.sim.number_command(guard);
        u->add_rally_order(guard);
        rallies.push_back(guard.command_id);
    }
    h.run("IssueBuildFactory({f3}, 'test_experimental', 1)\n"
          "IssueFactoryAssist({f1}, f2)");
    REQUIRE(h.builds(h.a) == "test_experimental");
    REQUIRE(factory_orders(h.c) == "test_tank");
    const osc::sim::EntityId id = h.a.build_target_id();
    if (gone) {
        h.c.mark_destroyed();
    }
    h.built(h.a);
    const auto* unit = static_cast<const osc::sim::Unit*>(h.sim.entity_registry().find(id));
    REQUIRE(unit);
    REQUIRE_FALSE(unit->is_being_built());
    REQUIRE_FALSE(unit->command_queue().empty());
    CHECK(unit->command_queue().back().command_id == rallies[gone ? 0 : 2]);
}

TEST_CASE("At the unit cap a factory down a chain takes the order and holds it for its build",
          "[session][rules]") {
    ChainHarness h;
    h.occupy_b();
    h.run("IssueBuildFactory({f3}, 'test_experimental', 1)\n"
          "IssueBuildFactory({f3}, 'test_tank', 1)\n"
          "IssueFactoryAssist({f1}, f2)");
    h.sim.get_army(0)->set_unit_cap(3);
    const int start = h.now;
    h.tick_to(start + 20);
    CHECK_FALSE(h.a.is_building());
    CHECK(h.a.assist_pending_bp() == "test_experimental");
    CHECK(factory_orders(h.c) == "test_tank test_tank");
    h.sim.get_army(0)->set_unit_cap(100);
    CHECK(h.builds(h.a) == "test_experimental");
    CHECK(factory_orders(h.c) == "test_tank test_tank");
}

TEST_CASE("A factory down a chain looks through another once that one's assist has begun",
          "[session][rules]") {
    const bool together = GENERATE(true, false);
    CAPTURE(together);
    AssistHarness h(3);
    h.f[2]->set_paused(true);
    h.run("IssueBuildFactory({f3}, 'test_tank', 1)\n"
          "IssueBuildFactory({f3}, 'test_experimental', 1)\n"
          "IssueBuildFactory({f3}, 'test_tank', 1)");
    if (!together) {
        h.run("IssueFactoryAssist({f2}, f3)");
        h.tick();
    }
    const int given = h.now;
    h.run(together ? "IssueFactoryAssist({f2}, f3)\nIssueFactoryAssist({f1}, f2)"
                   : "IssueFactoryAssist({f1}, f2)");
    CHECK(h.begins(*h.f[0]) == given + (together ? 13 : 7));
}

TEST_CASE("A factory assisting another passes over an order it may not build", "[session][rules]") {
    const bool restricted = GENERATE(false, true);
    CAPTURE(restricted);
    AssistHarness h(2);
    h.f[0]->set_paused(true);
    if (restricted) {
        h.run("moho.unit_methods.AddBuildRestriction(f2, categories.EXPERIMENTAL)");
    }
    h.run("IssueBuildFactory({f1}, 'test_tank', 1)\n"
          "IssueBuildFactory({f1}, 'test_experimental', 1)\n"
          "IssueBuildFactory({f1}, 'test_tank', 1)\n"
          "IssueFactoryAssist({f2}, f1)");
    CHECK(h.begins(*h.f[1]) == 7);
    CHECK(h.sim.entity_registry().find(h.f[1]->build_target_id())->blueprint_id() ==
          (restricted ? "test_tank" : "test_experimental"));
    CHECK(factory_orders(*h.f[0]) ==
          (restricted ? "test_tank test_experimental" : "test_tank test_tank"));
}

TEST_CASE(
    "A guarding factory building an order of its own keeps its Guard at the head of its queue",
    "[session][rules]") {
    AssistHarness h(2);
    h.run("IssueFactoryAssist({f2}, f1)\n"
          "IssueBuildFactory({f2}, 'test_tank', 1)");
    h.begins(*h.f[1]);
    h.run("local u = moho.unit_methods\n"
          "local q = u.GetCommandQueue(f2)\n"
          "if table.getn(q) ~= 2 or q[1].commandType ~= 15 or q[2].commandType ~= 7 then\n"
          "    error('queue ' .. table.getn(q) .. ', ' .. tostring(q[1].commandType) .. ' first')\n"
          "end\n"
          "if not u.IsUnitState(f2, 'Guarding') then error('not guarding') end");
    h.built(*h.f[1]);
    tick_until([&] { h.tick(); }, "the order is gone", 20,
               [&] { return h.f[1]->command_queue().size() == 1; });
    CHECK(h.f[1]->command_queue().front().type == osc::sim::CommandType::Guard);
}

TEST_CASE("A factory assisting one with two orders of its own takes the one that one builds",
          "[session][rules]") {
    const bool repeats = GENERATE(false, true);
    CAPTURE(repeats);
    ChainHarness h;
    h.run("__blueprints.test_experimental.Economy.BuildTime = 1000\n"
          "IssueBuildFactory({f2}, 'test_experimental', 1)\n"
          "IssueBuildFactory({f2}, 'test_tank', 1)");
    h.b.set_repeat_queue(repeats);
    h.begins(h.b);
    const osc::sim::EntityId frame = h.b.build_target_id();
    h.run("IssueFactoryAssist({f1}, f2)");
    const int given = h.now;
    CHECK(h.builds(h.a) == "test_experimental");
    CHECK(h.now == given + 7);
    if (repeats) {
        CHECK(h.b.build_target_id() == frame);
        CHECK(factory_orders(h.b) == "test_tank test_experimental");
    } else {
        CHECK(h.b.build_target_id() != frame);
        CHECK(h.builds(h.b) == "test_tank");
        CHECK(h.now == given + 8);
        CHECK(factory_orders(h.b) == "test_tank");
    }
}
