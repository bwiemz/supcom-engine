#include <catch2/catch_test_macros.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "sim/army_brain.hpp"
#include "sim/sim_state.hpp"

extern "C" {
#include <lua.h>
}

#include <string>
#include <utility>
#include <vector>

namespace {

struct World {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    World() {
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        lua_State* L = state.raw();
        REQUIRE(state
                    .do_string("return {BlueprintId = 'tank', Categories = {'LAND'},"
                               " Defense = {MaxHealth = 100}, Footprint = {SizeX = 1, SizeZ = 1},"
                               " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 1}}")
                    .ok());
        store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
        lua_pop(L, 1);
        store.expose_to_lua(L);
        REQUIRE(state
                    .do_string("Plain = setmetatable({}, {__index = moho.unit_methods})"
                               " Plain.__index = Plain")
                    .ok());
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        lua_pushstring(L, "tank");
        lua_getglobal(L, "Plain");
        lua_rawset(L, -3);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }

    /// The error `call(army)` raises, or "" when it runs.
    std::string error_of(const std::string& call, const std::string& army) {
        std::string code = call;
        code.replace(code.find('@'), 1, army);
        auto r = state.do_string(code);
        return r.ok() ? std::string() : r.error().message;
    }
};

bool says(const std::string& error, const std::string& text) {
    return error.find(text) != std::string::npos;
}

} // namespace

TEST_CASE("A function taking an army raises Moho's error for one that isn't there", "[army]") {
    const std::vector<std::string> calls = {
        "GetArmyBrain(@)",
        "ArmyIsCivilian(@)",
        "ArmyIsOutOfGame(@)",
        "ArmyGetHandicap(@)",
        "OkayToMessWithArmy(@)",
        "IsAlly(@, 1)",
        "IsAlly(1, @)",
        "IsEnemy(@, 1)",
        "IsNeutral(@, 1)",
        "GetArmyUnitCap(@)",
        "GetArmyUnitCostTotal(@)",
        "SetArmyUnitCap(@, 500)",
        "SetIgnoreArmyUnitCap(@, false)",
        "SetArmyShowScore(@, true)",
        "SetAlliedVictory(@, true)",
        "SetIgnorePlayableRect(@, false)",
        "SetArmyEconomy(@, 0, 0)",
        "SetArmyColor(@, 255, 0, 0)",
        "SetArmyColorIndex(@, 1)",
        "SetArmyFactionIndex(@, 1)",
        "SetArmyStart(@, 10, 10)",
        "GenerateArmyStart(@)",
        "SetAlliance(@, 1, 'Enemy')",
        "SetAllianceOneWay(@, 1, 'Enemy')",
        "AddBuildRestriction(@, categories.LAND)",
        "RemoveBuildRestriction(@, categories.LAND)",
        "ArmyInitializePrebuiltUnits(@)",
        "SetArmyOutOfGame(@)",
        "CreateInitialArmyUnit(@, 'tank')",
        "CreateUnitHPR('tank', @, 0, 0, 0, 0, 0, 0)",
    };
    const std::vector<std::pair<std::string, std::string>> bad = {
        {"'NOSUCH'", "Unknown army: NOSUCH"},
        {"'1'", "Unknown army: 1"},
        {"0", "Invalid army 0. (Use a 1-based index)"},
        {"-1", "Invalid army -1. (Use a 1-based index)"},
        {"3", "Invalid army 2"},
        {"4", "Invalid army 3"},
        {"nil", "Unexpected type for army object"},
        {"{}", "Unexpected type for army object"},
        {"true", "Unexpected type for army object"},
    };
    World w;
    for (const auto& call : calls) {
        for (const auto& [army, text] : bad) {
            INFO(call << " with " << army);
            CHECK(says(w.error_of(call, army), text));
        }
        INFO(call);
        CHECK(w.error_of(call, "'ARMY_2'").empty());
        CHECK(w.error_of(call, "1.7").empty());
    }
}

TEST_CASE("GiveStorage and GiveResource take a resource's name in any case, and a number",
          "[army][economy]") {
    World w;
    lua_State* L = w.state.raw();
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, w.sim.get_army(0));
    lua_rawset(L, -3);
    lua_setglobal(L, "brain");
    REQUIRE(w.state.do_string("setmetatable(brain, {__index = moho.aibrain_methods})").ok());
    w.sim.tick();
    osc::sim::EconomyState& economy = w.sim.get_army(0)->economy();

    const std::vector<std::pair<std::string, std::string>> bad = {
        {"nil, 100", "attempt to use as string a nil value"},
        {"{}, 100", "attempt to use as string a table value"},
        {"'Gold', 100", "Invalid enum value Gold"},
        {"'Energy', '100'", "attempt to use as number a string value"},
        {"'Energy', nil", "attempt to use as number a nil value"},
    };
    for (const std::string call : {"brain:GiveStorage(@)", "brain:GiveResource(@)"}) {
        for (const auto& [args, text] : bad) {
            INFO(call << " with " << args);
            CHECK(says(w.error_of(call, args), text));
        }
    }
    w.sim.tick();
    CHECK(economy.energy.max_storage == 0.0f);
    CHECK(economy.energy.income == 0.0);

    struct Good {
        std::string args;
        float mass, energy;
    };
    for (const auto& [args, mass, energy] :
         {Good{"'Energy', 100", 0.0f, 100.0f}, Good{"'energy', 100", 0.0f, 100.0f},
          Good{"'ENERGY', 100.7", 0.0f, 100.0f}, Good{"'ECON_MASS', 100", 100.0f, 0.0f},
          Good{"'mass', 100", 100.0f, 0.0f}}) {
        INFO(args);
        w.sim.get_army(0)->set_extra_storage(0.0, 0.0);
        w.sim.get_army(0)->set_stored_resources(0.0, 0.0);
        CHECK(w.error_of("brain:GiveStorage(@)", args).empty());
        CHECK(economy.mass.max_storage == mass);
        CHECK(economy.energy.max_storage == energy);
        CHECK(w.error_of("brain:GiveResource(@)", args).empty());
        w.sim.tick();
        CHECK(economy.mass.stored == mass);
        CHECK(economy.energy.stored == energy);
    }
}

TEST_CASE("Economy getters and TakeResource read a resource's name as GiveResource does",
          "[army][economy]") {
    World w;
    lua_State* L = w.state.raw();
    for (const int army : {0, 1}) {
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, w.sim.get_army(army));
        lua_rawset(L, -3);
        lua_setglobal(L, army == 0 ? "brain" : "ally");
        w.sim.get_army(army)->set_extra_storage(100.0, 1000.0);
    }
    REQUIRE(w.state
                .do_string("setmetatable(brain, {__index = moho.aibrain_methods})"
                           " setmetatable(ally, {__index = moho.aibrain_methods})"
                           " brain:GiveResource('MASS', 4) brain:GiveResource('ENERGY', 9)")
                .ok());
    w.sim.get_army(0)->set_stored_resources(30.0, 70.0);
    w.sim.tick();

    const auto value = [&](const std::string& code) {
        REQUIRE(w.state.do_string("value = " + code).ok());
        lua_getglobal(L, "value");
        const double v = lua_tonumber(L, -1);
        lua_pop(L, 1);
        return v;
    };
    const std::vector<std::string> getters = {"GetEconomyIncome", "GetEconomyRequested",
                                              "GetEconomyUsage",  "GetEconomyTrend",
                                              "GetEconomyStored", "GetEconomyStoredRatio"};
    const std::vector<double> mass = {4.0, 0.0, 0.0, 4.0, 34.0, 34.0f / 100.0f};
    const std::vector<double> energy = {9.0, 0.0, 0.0, 9.0, 79.0, 79.0f / 1000.0f};
    const std::vector<std::pair<std::string, std::string>> bad = {
        {"", "expected 2 args, but got 1"},
        {"'MASS', 1", "expected 2 args, but got 3"},
        {"nil", "attempt to use as string a nil value"},
        {"{}", "attempt to use as string a table value"},
        {"'Gold'", "Invalid enum value Gold"},
    };
    for (size_t i = 0; i < getters.size(); ++i) {
        const std::string call = "brain:" + getters[i];
        for (const char* name : {"'Mass'", "'MASS'", "'mass'", "'ECON_MASS'"}) {
            INFO(call << "(" << name << ")");
            CHECK(value(call + "(" + name + ")") == mass[i]);
        }
        for (const char* name : {"'Energy'", "'ENERGY'", "'energy'", "'ECON_ENERGY'"}) {
            INFO(call << "(" << name << ")");
            CHECK(value(call + "(" + name + ")") == energy[i]);
        }
        for (const auto& [args, text] : bad) {
            INFO(call << " with " << args);
            CHECK(says(w.error_of(call + "(@)", args), text));
        }
    }

    const std::vector<std::pair<std::string, std::string>> bad_take = {
        {"'Energy'", "TakeResource(type,amount)\n  expected 3 args, but got 2"},
        {"'Energy', 1, 1", "TakeResource(type,amount)\n  expected 3 args, but got 4"},
        {"nil, 1", "attempt to use as string a nil value"},
        {"'Gold', 1", "Invalid enum value Gold"},
        {"'Energy', '1'", "attempt to use as number a string value"},
    };
    for (const auto& [args, text] : bad_take) {
        INFO("brain:TakeResource(" << args << ")");
        CHECK(says(w.error_of("brain:TakeResource(@)", args), text));
    }
    const osc::sim::EconomyState& economy = w.sim.get_army(0)->economy();
    CHECK(economy.mass.stored == 34.0f);
    CHECK(economy.energy.stored == 79.0f);
    CHECK(value("brain:TakeResource('ECON_MASS', 2)") == 2.0);
    CHECK(value("brain:TakeResource('mass', 2)") == 2.0);
    CHECK(value("brain:TakeResource('ECON_ENERGY', 9)") == 9.0);
    CHECK(value("brain:TakeResource('energy', 10)") == 10.0);
    CHECK(economy.mass.stored == 30.0f);
    CHECK(economy.energy.stored == 60.0f);

    REQUIRE(w.state
                .do_string("local m = brain:TakeResource('Mass',"
                           " 0.5 * brain:GetEconomyStored('Mass'))"
                           " local e = brain:TakeResource('Energy',"
                           " 0.25 * brain:GetEconomyStored('Energy'))"
                           " ally:GiveResource('Mass', m) ally:GiveResource('Energy', e)")
                .ok());
    w.sim.tick();
    CHECK(economy.mass.stored == 15.0f);
    CHECK(economy.energy.stored == 45.0f);
    CHECK(w.sim.get_army(1)->economy().mass.stored == 15.0f);
    CHECK(w.sim.get_army(1)->economy().energy.stored == 15.0f);
}
