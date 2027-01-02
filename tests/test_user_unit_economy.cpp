#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "sim/economy_event.hpp"
#include "sim/manipulator.hpp"
#include "sim/saved_game.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/world_snapshot.hpp"
#include "support/requested.hpp"
#include "support/ui_world.hpp"

extern "C" {
#include <lua.h>
}

#include <string>

using osc::test::Cost;
using osc::test::ui_world::UiWorld;

namespace {

void sim_run(UiWorld& w, const std::string& code) {
    auto result = w.sim_lua.do_string(code);
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
}

void ask(UiWorld& w, const std::string& setter, double per_second) {
    lua_State* L = w.sim_lua.raw();
    lua_pushnumber(L, per_second);
    lua_setglobal(L, "rate");
    sim_run(w, "moho.unit_methods." + setter + "(units[1], rate)");
}

void switch_consumption(UiWorld& w, bool on) {
    sim_run(w, std::string("moho.unit_methods.SetConsumptionActive(units[1], ") +
                   (on ? "true)" : "false)"));
}

struct EconWorld : UiWorld {
    EconWorld() {
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_faf_exe(true);
        osc::lua::register_sim_bindings(sim_lua, sim);
        osc::lua::register_moho_bindings(sim_lua, sim);
        bind_units();
    }

    void bind_units() {
        osc::lua::push_units_for_ui(sim_lua.raw(), {id});
        lua_setglobal(sim_lua.raw(), "units");
        lua_settop(sim_lua.raw(), 0); // a save needs the sim's Lua thread at rest
    }

    Cost requested() { return osc::test::requested(sim, id); }

    void restore(EconWorld& saved) {
        const auto save = osc::sim::save_game(saved.sim, "requested");
        REQUIRE_FALSE(save.snapshot.empty());
        const std::string error = osc::sim::load_snapshot(sim, save.snapshot);
        INFO(error);
        REQUIRE(error.empty());
        bind_units();
    }
};

/// A second's rate as Moho reports it: a float tick's worth, ten times over.
float shown(double per_second) {
    return static_cast<float>(per_second) * 0.1f * 10.0f;
}

} // namespace

TEST_CASE("A unit's requested is the consumption its script last switched on",
          "[userunit][economy]") {
    EconWorld w;
    ask(w, "SetConsumptionPerSecondMass", 0.96);
    ask(w, "SetConsumptionPerSecondEnergy", 1.44);
    CHECK(w.requested() == Cost{0.0f, 0.0f});
    switch_consumption(w, true);
    CHECK(w.requested() == Cost{shown(0.96), shown(1.44)});
    ask(w, "SetConsumptionPerSecondEnergy", 30.75);
    CHECK(w.requested() == Cost{shown(0.96), shown(30.75)});

    w.unit().economy().consumption_mass = 50.0;
    CHECK(w.requested() == Cost{shown(0.96), shown(30.75)});
    switch_consumption(w, true);
    CHECK(w.requested() == Cost{shown(0.96), shown(30.75)});

    switch_consumption(w, false);
    ask(w, "SetConsumptionPerSecondMass", 5.0);
    CHECK(w.requested() == Cost{0.0f, 0.0f});
    switch_consumption(w, true);
    CHECK(w.requested() == Cost{shown(5.0), shown(30.75)});
}

TEST_CASE("An economy event's tick shows as requested until the event ends or goes",
          "[userunit][economy][economy_event]") {
    EconWorld w;
    w.sim.get_army(0)->set_extra_storage(1000.0, 1000.0);
    w.sim.get_army(0)->set_stored_resources(1000.0, 1000.0);
    sim_run(w, "drain = CreateEconomyEvent(units[1], 35, 5, 0.3)");
    CHECK(w.requested() == Cost{0.0f, 0.0f});
    const float third = 1.0f / 3.0f;
    const Cost tick{5.0f * third * 10.0f, 35.0f * third * 10.0f};
    for (int i = 0; i < 3; ++i) {
        w.sim.tick();
        CHECK(w.requested() == tick);
    }
    CHECK(w.sim.economy_events().count() == 0);
    w.sim.tick();
    CHECK(w.requested() == Cost{0.0f, 0.0f});

    sim_run(w, "drain = CreateEconomyEvent(units[1], 100, 10, 10)");
    w.sim.tick();
    CHECK(w.requested() == Cost{10.0f * 0.01f * 10.0f, 100.0f * 0.01f * 10.0f});
    sim_run(w, "RemoveEconomyEvent(units[1], drain)");
    CHECK(w.requested() == Cost{0.0f, 0.0f});
    w.sim.tick();
    CHECK(w.requested() == Cost{0.0f, 0.0f});
}

TEST_CASE("A unit's requested and its script's consumption survive a saved game",
          "[userunit][economy][snapshot]") {
    EconWorld a;
    ask(a, "SetConsumptionPerSecondMass", 0.96);
    ask(a, "SetConsumptionPerSecondEnergy", 1.44);
    switch_consumption(a, true);
    a.unit().economy().consumption_mass = 50.0;

    EconWorld b;
    b.restore(a);
    CHECK(b.requested() == Cost{shown(0.96), shown(1.44)});
    ask(b, "SetConsumptionPerSecondEnergy", 30.75);
    CHECK(b.requested() == Cost{shown(0.96), shown(30.75)});
}

TEST_CASE("An economy event that ended as the game was saved shows nothing requested a tick on",
          "[userunit][economy][economy_event][snapshot]") {
    EconWorld a;
    a.sim.get_army(0)->set_extra_storage(1000.0, 1000.0);
    a.sim.get_army(0)->set_stored_resources(1000.0, 1000.0);
    sim_run(a, "CreateEconomyEvent(units[1], 35, 5, 0.1)");
    a.sim.tick();
    REQUIRE(a.sim.economy_events().count() == 0);
    const Cost tick{5.0f * 10.0f, 35.0f * 10.0f};
    CHECK(a.requested() == tick);

    EconWorld b;
    b.restore(a);
    CHECK(b.requested() == tick);
    b.sim.tick();
    CHECK(b.requested() == Cost{0.0f, 0.0f});
}

TEST_CASE("GetEconData reports the production banked this tick, without its reclaim",
          "[userunit][economy][banked]") {
    const bool natural = GENERATE(false, true);
    const double grant = GENERATE(0.0, 0.25, 0.5, 1.0);
    CAPTURE(natural, grant);
    UiWorld w;
    w.sim.add_army("ARMY_1", "ARMY_1");
    auto& u = w.unit();
    auto& econ = u.economy();
    econ.production_active = true;
    econ.production_mass = 4;
    econ.production_energy = 20;
    econ.consumption_active = true;
    econ.consumption_energy = 10;
    econ.natural_producer = natural;
    econ.consumption_request.granted.energy = static_cast<osc::f32>(grant);
    econ.reclaim_mass = 0.5f;
    econ.reclaim_energy = 2.0f;
    u.award_reclaim(w.sim.get_army(0), 1.0f, 1.0f);
    u.manage_resources(w.sim.get_army(0));
    const double mass = (natural ? 4 : 4 * grant) + 5;
    const double energy = (natural ? 20 : 20 * grant) + 20;

    // A later script callback changes the next tick's rates and request.
    // It cannot change what this tick already credited to the army.
    econ.production_mass = 1000;
    econ.production_energy = 2000;
    econ.consumption_active = false;
    econ.consumption_request.granted.energy = 1.0f;
    econ.reclaim_mass = 50;
    econ.reclaim_energy = 60;
    osc::sim::WorldSnapshot snapshot;
    osc::sim::capture_world(w.sim, snapshot);
    const auto* record = snapshot.find(w.id);
    REQUIRE(record);
    CHECK(record->mass_produced == mass - 5);
    CHECK(record->energy_produced == energy - 20);

    auto result =
        w.ui.do_string("local e = units[1]:GetEconData(); return e.massProduced, e.energyProduced");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    CHECK(lua_tonumber(w.ui.raw(), -2) == mass - 5);
    CHECK(lua_tonumber(w.ui.raw(), -1) == energy - 20);

    osc::lua::register_moho_bindings(w.sim_lua, w.sim);
    osc::lua::push_units_for_ui(w.sim_lua.raw(), {w.id});
    lua_setglobal(w.sim_lua.raw(), "units");
    result = w.sim_lua.do_string("local e = moho.unit_methods.GetEconData(units[1]); return "
                                 "e.massProduced, e.energyProduced");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    CHECK(lua_tonumber(w.sim_lua.raw(), -2) == mass);
    CHECK(lua_tonumber(w.sim_lua.raw(), -1) == energy);

    econ.production_active = false;
    econ.reclaim_mass = 0;
    econ.reclaim_energy = 0;
    u.award_reclaim(w.sim.get_army(0), 1.0f, 1.0f);
    u.manage_resources(w.sim.get_army(0));
    osc::sim::capture_world(w.sim, snapshot);
    const auto* stopped = snapshot.find(w.id);
    REQUIRE(stopped);
    CHECK(stopped->mass_produced == 0);
    CHECK(stopped->energy_produced == 0);
}

TEST_CASE("GetEconData reports whole units a second, as the original game's UI does",
          "[userunit][economy]") {
    const double rate = GENERATE(0.96, 1.44, 9.6);
    CAPTURE(rate);
    UiWorld w;
    w.sim.add_army("ARMY_1", "ARMY_1");
    auto& econ = w.unit().economy();
    econ.spent_mass = rate;
    econ.spent_energy = rate * 10.0;
    econ.produced_mass = rate;
    econ.produced_energy = rate * 10.0;
    osc::lua::register_moho_bindings(w.sim_lua, w.sim);
    osc::lua::push_units_for_ui(w.sim_lua.raw(), {w.id});
    lua_setglobal(w.sim_lua.raw(), "units");
    ask(w, "SetConsumptionPerSecondMass", rate);
    ask(w, "SetConsumptionPerSecondEnergy", rate * 10.0);
    switch_consumption(w, true);
    auto result = w.ui.do_string("local e = units[1]:GetEconData(); return e.massConsumed, "
                                 "e.energyConsumed, e.massProduced, e.energyProduced, "
                                 "e.massRequested, e.energyRequested");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    lua_State* L = w.ui.raw();
    for (int i = -6; i <= -1; ++i) {
        const double asked = (-i % 2 == 0) ? rate : rate * 10.0;
        CHECK(lua_tonumber(L, i) == static_cast<int>(static_cast<osc::f32>(asked)));
    }
}

TEST_CASE("On FAF's data GetEconData reports the float, as FAF's exe does", "[userunit][economy]") {
    UiWorld w;
    w.sim.add_army("ARMY_1", "ARMY_1");
    w.sim.set_faf_exe(true);
    auto& econ = w.unit().economy();
    // A T2 extractor's 6 beside storage, and a fraction of a unit
    econ.produced_mass = 6.75;
    econ.spent_energy = 1.44;
    auto result =
        w.ui.do_string("local e = units[1]:GetEconData(); return e.massProduced, e.energyConsumed");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    lua_State* L = w.ui.raw();
    CHECK(lua_tonumber(L, -2) == 6.75);
    CHECK(lua_tonumber(L, -1) == static_cast<double>(1.44f));
}
