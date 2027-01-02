#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "sim/army_brain.hpp"
#include "sim/entity_registry.hpp"
#include "sim/manipulator.hpp"
#include "sim/shield.hpp"
#include "sim/unit.hpp"
#include "support/army_economy.hpp"
#include "support/tick_until.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

using osc::test::tick_until;
using osc::test::army_economy::economy_tick;

TEST_CASE("ArmyBrain stat storage", "[army][stats]") {
    osc::sim::ArmyBrain brain;
    SECTION("default stat returns default value") {
        REQUIRE(brain.get_stat("Units_History", 0.0) == 0.0);
        REQUIRE(brain.get_stat("Mass_Collected", 42.0) == 42.0);
    }
    SECTION("set and get stat") {
        brain.set_stat("Units_History", 5.0);
        REQUIRE(brain.get_stat("Units_History") == 5.0);
    }
    SECTION("add_stat accumulates") {
        brain.add_stat("Units_Killed", 1.0);
        brain.add_stat("Units_Killed", 1.0);
        brain.add_stat("Units_Killed", 1.0);
        REQUIRE(brain.get_stat("Units_Killed") == 3.0);
    }
}

TEST_CASE("Army stats use Moho's names and meanings", "[army][stats]") {
    // Retail's score (aibrain.lua) reads these: Units_Killed is the army's
    // *losses*, Enemies_Killed its kills, Units_History what it built.
    osc::sim::ArmyBrain brain;
    osc::sim::Unit scout;
    scout.set_blueprint_id("uel0101");
    scout.set_is_being_built(true);
    brain.record_unit_made(scout);
    brain.record_unit_made(scout);
    scout.set_is_being_built(false);
    brain.record_unit_built(scout, 52.0, 260.0);
    brain.record_unit_built(scout, 52.0, 260.0);
    brain.record_unit_lost("uel0101", 52.0, 260.0);
    brain.record_enemy_killed("url0001", 18000.0, 5000000.0, /*commander=*/true);
    brain.record_enemy_killed("url0106", 30.0, 150.0, false);

    CHECK(brain.get_stat("Units_History") == 2.0);
    CHECK(brain.get_stat("Units_MassValue_Built") == 104.0);
    CHECK(brain.get_stat("Units_Killed") == 1.0);
    CHECK(brain.get_stat("Units_MassValue_Lost") == 52.0);
    CHECK(brain.get_stat("Units_EnergyValue_Lost") == 260.0);
    CHECK(brain.get_stat("Enemies_Killed") == 2.0);
    CHECK(brain.get_stat("Enemies_MassValue_Destroyed") == 18030.0);
    CHECK(brain.get_stat("Enemies_Commanders_Destroyed") == 1.0);

    // Counts are kept per blueprint too (GetBlueprintStat by category).
    const auto* killed = brain.blueprint_stats("Enemies_Killed");
    REQUIRE(killed);
    CHECK(killed->at("url0001") == 1.0);
    CHECK(killed->at("url0106") == 1.0);
    CHECK(brain.blueprint_stats("Units_History")->at("uel0101") == 2.0);
    CHECK(brain.blueprint_stats("Nope") == nullptr);
}

TEST_CASE("Army economy stats: totals, rates and waste", "[army][stats][economy]") {
    osc::sim::EntityRegistry registry;
    osc::sim::ArmyBrain brain;
    brain.set_index(0);
    brain.set_unit_cap(500);

    auto producer = std::make_unique<osc::sim::Unit>();
    producer->set_army(0);
    producer->economy().production_mass = 10.0; // per second
    producer->economy().production_active = true;
    registry.register_entity(std::move(producer));
    auto spender = std::make_unique<osc::sim::Unit>();
    spender->set_army(0);
    spender->economy().consumption_mass = 4.0;
    spender->economy().consumption_active = true;
    registry.register_entity(std::move(spender));

    for (int i = 0; i < 10; ++i) {
        economy_tick(brain, registry, 0.1); // 1 s
    }
    // The rates are a tick's worth, as Moho's: 10/s and 4/s, 0.1 s a tick.
    CHECK(std::abs(brain.get_stat("Economy_Income_Mass") - 1.0) < 1e-9);
    CHECK(std::abs(brain.get_stat("Economy_TotalProduced_Mass") - 10.0) < 1e-9);
    CHECK(brain.get_stat("Economy_TotalConsumed_Mass") == Catch::Approx(4.0));
    CHECK(brain.get_stat("Economy_Output_Mass") == Catch::Approx(0.4));
    CHECK(brain.get_stat("UnitCap_Current") == 2.0);
    CHECK(brain.get_stat("UnitCap_MaxCap") == 500.0);

    // Full storage wastes the surplus: 6/s over the 200 base storage.
    tick_until([&] { economy_tick(brain, registry, 0.1); }, "the full storage wastes the surplus",
               800, [&] { return brain.get_stat("Economy_AccumExcess_Mass") > 0.0; });
}

TEST_CASE("The economy sets the stored, storage and peak storage stats each tick",
          "[army][stats][economy]") {
    const bool mass = GENERATE(true, false);
    const auto [first, second] =
        GENERATE(std::pair{500.0, 100.0}, std::pair{100.0, 800.0}, std::pair{300.0, 300.0});
    const std::string lane = mass ? "Mass" : "Energy";
    osc::sim::EntityRegistry registry;
    osc::sim::ArmyBrain brain;
    brain.set_index(0);
    auto store = std::make_unique<osc::sim::Unit>();
    store->set_army(0);
    store->economy().production_active = true;
    (mass ? store->economy().production_mass : store->economy().production_energy) = 30.0;
    double& storage = mass ? store->economy().storage_mass : store->economy().storage_energy;
    storage = first;
    registry.register_entity(std::move(store));

    for (int i = 0; i < 10; ++i) {
        economy_tick(brain, registry, 0.1);
    }
    CHECK(brain.get_stat("Economy_Stored_" + lane) == Catch::Approx(30.0));
    CHECK(brain.get_stat("Economy_MaxStorage_" + lane) == first);
    CHECK(brain.get_stat("Economy_PeakStorage_" + lane) == first);

    storage = second;
    tick_until([&] { economy_tick(brain, registry, 0.1); }, "the store fills to its new storage",
               800, [&] { return brain.get_stat("Economy_Stored_" + lane) == second; });
    CHECK(brain.get_stat("Economy_MaxStorage_" + lane) == second);
    CHECK(brain.get_stat("Economy_PeakStorage_" + lane) == std::max(first, second));
}

TEST_CASE("Economy_Reclaimed totals what reclaim brought in, and nothing else",
          "[army][stats][economy]") {
    const bool mass = GENERATE(true, false);
    const osc::f32 take = GENERATE(0.0f, 0.25f, 2.5f);
    const std::string lane = mass ? "Mass" : "Energy";
    osc::sim::EntityRegistry registry;
    osc::sim::ArmyBrain brain;
    brain.set_index(0);
    auto engineer = std::make_unique<osc::sim::Unit>();
    engineer->set_army(0);
    engineer->economy().production_active = true;
    engineer->economy().production_mass = 1.0;
    engineer->economy().production_energy = 20.0;
    (mass ? engineer->economy().reclaim_mass : engineer->economy().reclaim_energy) = take;
    auto* e = engineer.get();
    registry.register_entity(std::move(engineer));

    for (int i = 0; i < 10; ++i) {
        brain.bank({0.5f, 5.0f});
        economy_tick(brain, registry, 0.1);
    }
    CHECK(brain.get_stat("Economy_Reclaimed_" + lane) == take * 10.0f);
    CHECK(brain.get_stat(mass ? "Economy_Reclaimed_Energy" : "Economy_Reclaimed_Mass") == 0.0);

    e->stop_reclaiming();
    for (int i = 0; i < 10; ++i) {
        economy_tick(brain, registry, 0.1);
    }
    CHECK(brain.get_stat("Economy_Reclaimed_" + lane) == take * 10.0f);
}

TEST_CASE("Economy_Trend is what the units produce less what the army asks, a second",
          "[army][stats][economy]") {
    const bool mass = GENERATE(true, false);
    const auto [produced, asked] =
        GENERATE(std::pair{10.0, 4.0}, std::pair{2.0, 9.0}, std::pair{0.0, 0.0});
    const std::string lane = mass ? "Mass" : "Energy";
    osc::sim::EntityRegistry registry;
    osc::sim::ArmyBrain brain;
    brain.set_index(0);
    auto unit = std::make_unique<osc::sim::Unit>();
    unit->set_army(0);
    unit->economy().production_active = true;
    unit->economy().consumption_active = true;
    (mass ? unit->economy().production_mass : unit->economy().production_energy) = produced;
    (mass ? unit->economy().consumption_mass : unit->economy().consumption_energy) = asked;
    (mass ? unit->economy().reclaim_mass : unit->economy().reclaim_energy) = 7.0;
    registry.register_entity(std::move(unit));

    for (int i = 0; i < 5; ++i) {
        brain.bank({3.0f, 30.0f});
        economy_tick(brain, registry, 0.1);
    }
    CHECK(brain.get_stat("Economy_Trend_" + lane) == Catch::Approx(produced - asked).margin(1e-9));
}

TEST_CASE("Economy_TotalProduced sums each tick's Economy_Income, whatever its sign",
          "[army][stats][economy]") {
    const osc::f32 given = GENERATE(-3.0f, -1.0f, 0.0f, 2.0f);
    osc::sim::EntityRegistry registry;
    osc::sim::ArmyBrain brain;
    brain.set_index(0);
    auto producer = std::make_unique<osc::sim::Unit>();
    producer->set_army(0);
    producer->economy().production_active = true;
    producer->economy().production_mass = 10.0;
    producer->economy().production_energy = 10.0;
    registry.register_entity(std::move(producer));

    double incomes_mass = 0.0;
    double incomes_energy = 0.0;
    for (int i = 0; i < 10; ++i) {
        brain.bank({given, given});
        economy_tick(brain, registry, 0.1);
        incomes_mass += brain.get_stat("Economy_Income_Mass");
        incomes_energy += brain.get_stat("Economy_Income_Energy");
    }
    CHECK(incomes_mass == Catch::Approx(10.0 + 10.0 * given).margin(1e-9));
    CHECK(brain.get_stat("Economy_TotalProduced_Mass") == Catch::Approx(incomes_mass).margin(1e-9));
    CHECK(brain.get_stat("Economy_TotalProduced_Energy") ==
          Catch::Approx(incomes_energy).margin(1e-9));
}

TEST_CASE("A stats trigger fires once, when all its conditions hold", "[army][stats]") {
    osc::sim::ArmyBrain brain;
    brain.set_stat("Units_Active", 3);
    brain.set_stat("Economy_Ratio_Mass", 0.05);
    brain.add_stat_trigger({"Economy_Ratio_Mass", "Low", "LessThan", 0.1, std::nullopt});
    brain.add_stat_trigger({"Units_Active", "Both", "GreaterThanOrEqual", 3, std::nullopt});
    brain.add_stat_trigger({"Economy_Ratio_Mass", "Both", "GreaterThan", 0.5, std::nullopt});
    brain.add_stat_trigger({"Units_Active", "Cat", "GreaterThan", 0, std::set<std::string>{}});

    CHECK(brain.take_fired_triggers() == std::vector<std::string>{"Low"});
    CHECK(brain.take_fired_triggers().empty());

    brain.set_stat("Economy_Ratio_Mass", 0.6);
    CHECK(brain.take_fired_triggers() == std::vector<std::string>{"Both"});

    brain.remove_stat_trigger("Units_Active", "Cat");
    brain.add_stat_trigger({"Units_Active", "Equal3", "Equal", 3, std::nullopt});
    CHECK(brain.take_fired_triggers() == std::vector<std::string>{"Equal3"});
}

TEST_CASE("ArmyBrain explicit color state", "[army][color]") {
    osc::sim::ArmyBrain brain;

    SECTION("default brain has no explicit color override") {
        REQUIRE_FALSE(brain.has_color());
    }

    SECTION("set_color marks color as explicit") {
        brain.set_color(32, 64, 128);
        REQUIRE(brain.has_color());
        REQUIRE(brain.color_r() == 32);
        REQUIRE(brain.color_g() == 64);
        REQUIRE(brain.color_b() == 128);
    }
}

TEST_CASE("The economy's stats are added up as floats", "[army][stats][economy]") {
    osc::sim::EntityRegistry registry;
    osc::sim::ArmyBrain brain;
    osc::sim::ArmyBrain ally;
    brain.set_index(0);
    ally.set_index(1);
    ally.set_extra_storage(20.0, 0.0);
    auto producer = std::make_unique<osc::sim::Unit>();
    producer->set_army(0);
    producer->economy().production_active = true;
    producer->economy().production_mass = 7.3;
    producer->economy().production_energy = 1.3;
    producer->economy().consumption_active = true;
    producer->economy().consumption_mass = 2.9;
    producer->economy().natural_producer = true;
    auto* unit = producer.get();
    registry.register_entity(std::move(producer));

    const osc::f32 made = 7.3f * 0.1f;
    const osc::f32 made_energy = 1.3f * 0.1f;
    const osc::f32 asked = 2.9f * 0.1f;
    osc::f32 produced = 0.0f;
    osc::f32 consumed = 0.0f;
    osc::f32 shared = 0.0f;
    osc::f32 wasted = 0.0f;
    osc::f32 wasted_energy = 0.0f;
    ally.update_economy(registry, 0.1);
    for (int i = 0; i < 1000; ++i) {
        unit->manage_resources(&brain);
        const osc::f32 room = ally.economy().mass.max_storage - ally.economy().mass.stored;
        brain.update_economy(registry, 0.1, {&ally});
        ally.update_economy(registry, 0.1);
        const osc::f32 left = made - asked;
        const osc::f32 given = std::min(left, std::max(room, 0.0f));
        produced += made;
        consumed += asked;
        shared += given;
        wasted += left - given;
        wasted_energy += made_energy;
    }
    REQUIRE(wasted > 0.0f);
    CHECK(brain.get_stat("Economy_TotalProduced_Mass") == produced);
    CHECK(brain.get_stat("Economy_TotalConsumed_Mass") == consumed);
    CHECK(brain.get_stat("Economy_Shared_Mass") == shared);
    CHECK(brain.get_stat("Economy_AccumExcess_Mass") == wasted);
    CHECK(brain.get_stat("Economy_AccumExcess_Energy") == wasted_energy);
    CHECK(brain.get_stat("Economy_Trend_Mass") == (made - asked) * 10.0f);
}
