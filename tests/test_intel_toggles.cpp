#include <catch2/catch_test_macros.hpp>

#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "sim/army_brain.hpp"
#include "sim/entity_registry.hpp"
#include "sim/manipulator.hpp"
#include "sim/shield.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

extern "C" {
#include <lua.h>
}

#include <memory>
#include <string_view>
#include <utility>

TEST_CASE("Cloak intel drives cloak flag", "[cloak][economy]") {
    osc::sim::Unit unit;
    unit.add_intel("Cloak", 0.0f);
    REQUIRE_FALSE(unit.is_cloaked()); // blueprint intel starts off

    unit.enable_intel("Cloak");
    REQUIRE(unit.is_cloaked());

    unit.disable_intel("Cloak");
    REQUIRE_FALSE(unit.is_cloaked());
}

TEST_CASE("EnableIntel only enables intel the unit has", "[intel]") {
    // Retail SetupIntel calls EnableIntel for every intel type it knows
    // (Radar, Sonar, Omni, Cloak, stealth, Jammer, ...) and checks
    // IsIntelEnabled afterwards: in Moho the call does nothing for intel the
    // unit lacks. Enabling it anyway cloaked and stealthed every unit.
    osc::sim::Unit unit;
    unit.add_intel("Vision", 26.0f);
    unit.enable_intel("Vision");
    unit.add_intel("RadarStealth", 0.0f);

    for (const char* intel : {"Radar", "Omni", "Cloak", "RadarStealth",
                              "SonarStealth", "Jammer"}) {
        unit.enable_intel(intel);
    }
    REQUIRE(unit.is_intel_enabled("Vision"));
    REQUIRE(unit.is_intel_enabled("RadarStealth"));
    REQUIRE(unit.has_radar_stealth());
    REQUIRE_FALSE(unit.is_intel_enabled("Cloak"));
    REQUIRE_FALSE(unit.is_cloaked());
    REQUIRE_FALSE(unit.is_intel_enabled("SonarStealth"));
    REQUIRE_FALSE(unit.has_sonar_stealth());
    REQUIRE_FALSE(unit.is_intel_enabled("Radar"));
    REQUIRE_FALSE(unit.is_intel_enabled("Jammer"));

    // add_intel never resets intel the unit already has.
    unit.add_intel("Vision", 5.0f);
    REQUIRE(unit.is_intel_enabled("Vision"));
    REQUIRE(unit.get_intel_radius("Vision") == 26.0f);

    // InitIntel makes a new handle, off until EnableIntel (Moho's; retail
    // always enables it next).
    unit.init_intel("Omni", 30.0f);
    REQUIRE_FALSE(unit.is_intel_enabled("Omni"));
    unit.enable_intel("Omni");
    REQUIRE(unit.is_intel_enabled("Omni"));
}

TEST_CASE("Energy stall disables cloak maintenance", "[cloak][economy]") {
    osc::sim::EntityRegistry registry;
    osc::sim::ArmyBrain brain;
    brain.set_index(0);
    brain.set_stored_resources(0.0, 0.0);

    auto cloaked = std::make_unique<osc::sim::Unit>();
    cloaked->set_army(0);
    cloaked->add_intel("Cloak", 0.0f);
    cloaked->enable_intel("Cloak");
    REQUIRE(cloaked->is_cloaked());
    cloaked->economy().maintenance_active = true;
    cloaked->economy().energy_maintenance_override = 100.0;
    auto unit_id = registry.register_entity(std::move(cloaked));

    brain.update_economy(registry, 1.0);

    auto* unit = static_cast<osc::sim::Unit*>(registry.find(unit_id));
    REQUIRE(unit != nullptr);
    // Nothing granted (Moho's report of usage reads full here: see GrantRatios)
    REQUIRE(brain.grant_ratios().of(0.0, 100.0) == 0.0);
    REQUIRE_FALSE(unit->is_cloaked());
    REQUIRE_FALSE(unit->is_intel_enabled("Cloak"));
    REQUIRE_FALSE(unit->economy().maintenance_active);
}

TEST_CASE("Energy stall disables active intel maintenance toggles", "[intel][economy]") {
    osc::sim::EntityRegistry registry;
    osc::sim::ArmyBrain brain;
    brain.set_index(0);
    brain.set_stored_resources(0.0, 0.0);

    auto intel_unit = std::make_unique<osc::sim::Unit>();
    intel_unit->set_army(0);
    for (std::string_view intel : {
             "Radar", "Sonar", "Omni", "Jammer",
             "RadarStealth", "SonarStealth", "CloakField",
         }) {
        intel_unit->add_intel(intel, 10.0f);
        intel_unit->enable_intel(intel);
    }
    intel_unit->economy().maintenance_active = true;
    intel_unit->economy().energy_maintenance_override = 100.0;
    auto unit_id = registry.register_entity(std::move(intel_unit));

    brain.update_economy(registry, 1.0);

    auto* unit = static_cast<osc::sim::Unit*>(registry.find(unit_id));
    REQUIRE(unit != nullptr);
    // Nothing granted (Moho's report of usage reads full here: see GrantRatios)
    REQUIRE(brain.grant_ratios().of(0.0, 100.0) == 0.0);
    for (std::string_view intel : {
             "Radar", "Sonar", "Omni", "Jammer",
             "RadarStealth", "SonarStealth", "CloakField",
         }) {
        REQUIRE_FALSE(unit->is_intel_enabled(intel));
    }
    REQUIRE_FALSE(unit->has_radar_stealth());
    REQUIRE_FALSE(unit->has_sonar_stealth());
    REQUIRE_FALSE(unit->economy().maintenance_active);
}

TEST_CASE("Energy stall turns off maintained shields", "[shield][economy]") {
    osc::sim::EntityRegistry registry;
    osc::sim::ArmyBrain brain;
    brain.set_index(0);
    brain.set_stored_resources(0.0, 0.0);

    auto owner = std::make_unique<osc::sim::Unit>();
    owner->set_army(0);
    owner->economy().maintenance_active = true;
    owner->economy().energy_maintenance_override = 100.0;
    auto owner_id = registry.register_entity(std::move(owner));

    auto shield = std::make_unique<osc::sim::Shield>();
    shield->set_army(0);
    shield->owner_id = owner_id;
    shield->is_on = true;
    auto shield_id = registry.register_entity(std::move(shield));

    auto* owner_unit = static_cast<osc::sim::Unit*>(registry.find(owner_id));
    REQUIRE(owner_unit != nullptr);
    owner_unit->set_shield_entity_id(shield_id);

    brain.update_economy(registry, 1.0);

    auto* updated_owner = static_cast<osc::sim::Unit*>(registry.find(owner_id));
    auto* updated_shield = static_cast<osc::sim::Shield*>(registry.find(shield_id));
    REQUIRE(updated_owner != nullptr);
    REQUIRE(updated_shield != nullptr);
    // Nothing granted (Moho's report of usage reads full here: see GrantRatios)
    REQUIRE(brain.grant_ratios().of(0.0, 100.0) == 0.0);
    REQUIRE_FALSE(updated_shield->is_on);
    REQUIRE_FALSE(updated_owner->economy().maintenance_active);
}

TEST_CASE("Moho cloak and stealth helpers update intel state", "[intel][lua]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::lua::register_moho_bindings(lua, sim);

    osc::sim::Unit unit;
    lua_State* L = lua.raw();
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, &unit);
    lua_rawset(L, -3);
    lua_setglobal(L, "unit");

    auto result = lua.do_string(R"(
        moho.unit_methods.EnableCloak(unit)
        cloak_enabled = moho.unit_methods.IsUnitCloaked(unit)
        moho.unit_methods.EnableStealth(unit)
        moho.unit_methods.EnableSonarStealth(unit)
    )");
    REQUIRE(result.ok());

    REQUIRE(unit.is_cloaked());
    REQUIRE(unit.is_intel_enabled("Cloak"));
    REQUIRE(unit.has_radar_stealth());
    REQUIRE(unit.is_intel_enabled("RadarStealth"));
    REQUIRE(unit.has_sonar_stealth());
    REQUIRE(unit.is_intel_enabled("SonarStealth"));

    result = lua.do_string(R"(
        moho.unit_methods.DisableCloak(unit)
        moho.unit_methods.DisableStealth(unit)
        moho.unit_methods.DisableSonarStealth(unit)
    )");
    REQUIRE(result.ok());

    REQUIRE_FALSE(unit.is_cloaked());
    REQUIRE_FALSE(unit.is_intel_enabled("Cloak"));
    REQUIRE_FALSE(unit.has_radar_stealth());
    REQUIRE_FALSE(unit.is_intel_enabled("RadarStealth"));
    REQUIRE_FALSE(unit.has_sonar_stealth());
    REQUIRE_FALSE(unit.is_intel_enabled("SonarStealth"));
}
