#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "lua/lua_state.hpp"
#include "sim/army_brain.hpp"
#include "sim/entity_registry.hpp"
#include "sim/manipulator.hpp"
#include "sim/shield.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "support/army_economy.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lua.h>
}

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using osc::test::tick_until;
using osc::test::army_economy::economy_tick;

namespace {

struct Economy {
    osc::sim::EntityRegistry registry;
    osc::sim::ArmyBrain brain;
    osc::sim::Unit* store = nullptr;
    osc::sim::Unit* builder = nullptr;
    osc::sim::Unit* upkeep = nullptr;

    Economy(double income_mass, double income_energy) {
        brain.set_index(0);
        auto make = [&]() {
            auto u = std::make_unique<osc::sim::Unit>();
            u->set_army(0);
            auto* raw = u.get();
            registry.register_entity(std::move(u));
            return raw;
        };
        store = make();
        store->economy().storage_mass = 1000;
        store->economy().storage_energy = 5000;
        store->economy().production_mass = income_mass;
        store->economy().production_energy = income_energy;
        store->economy().production_active = true;
        builder = make();
        upkeep = make();
        economy_tick(brain, registry, 0.1); // the storage counted
    }
};

} // namespace

TEST_CASE("A paused unit keeps producing, and its army pays what the unit asks",
          "[army][economy][pause]") {
    osc::sim::EntityRegistry registry;
    osc::sim::ArmyBrain brain;
    brain.set_index(0);
    auto extractor = std::make_unique<osc::sim::Unit>();
    extractor->set_army(0);
    extractor->economy().production_mass = 2.0;
    extractor->economy().production_active = true;
    extractor->set_paused(true);
    auto shield = std::make_unique<osc::sim::Unit>();
    shield->set_army(0);
    shield->economy().consumption_mass = 4.0;
    shield->economy().consumption_active = true;
    shield->set_paused(true);
    auto* s = shield.get();
    registry.register_entity(std::move(extractor));
    registry.register_entity(std::move(shield));

    for (int i = 0; i < 10; ++i) {
        economy_tick(brain, registry, 0.1);
    }
    CHECK(brain.get_stat("Economy_TotalProduced_Mass") == Catch::Approx(2.0));
    CHECK(brain.economy().mass.requested == Catch::Approx(4.0));
    CHECK(brain.get_stat("Economy_TotalConsumed_Mass") > 0.0);

    s->economy().consumption_active = false;
    tick_until([&] { economy_tick(brain, registry, 0.1); }, "the shield stops asking", 20,
               [&] { return brain.economy().mass.requested == 0.0; });
}

TEST_CASE("A reclaimer's own production stays beside its reclaim, and after it",
          "[army][economy]") {
    osc::sim::EntityRegistry registry;
    osc::sim::ArmyBrain brain;
    brain.set_index(0);
    auto acu = std::make_unique<osc::sim::Unit>();
    acu->set_army(0);
    acu->economy().production_mass = 1.0;
    acu->economy().production_active = true;
    acu->economy().reclaim_mass = 0.25f;
    auto* a = acu.get();
    registry.register_entity(std::move(acu));

    for (int i = 0; i < 10; ++i) {
        economy_tick(brain, registry, 0.1);
    }
    CHECK(brain.get_stat("Economy_TotalProduced_Mass") == Catch::Approx(3.5));

    a->stop_reclaiming();
    CHECK(a->economy().production_mass == 1.0);
    CHECK(a->economy().production_active);
    CHECK(a->economy().reclaim_mass == 0.0f);
}

TEST_CASE("A producer with a request produces at its grant, unless it is a natural producer",
          "[army][economy]") {
    const bool natural = GENERATE(false, true);
    const double share = GENERATE(0.0, 0.25, 0.5, 1.0);
    CAPTURE(natural, share);
    osc::sim::EntityRegistry registry;
    osc::sim::ArmyBrain brain;
    brain.set_index(0);
    auto generator = std::make_unique<osc::sim::Unit>();
    generator->set_army(0);
    generator->economy().production_energy = 20.0 * share;
    generator->economy().production_active = true;
    auto extractor = std::make_unique<osc::sim::Unit>();
    extractor->set_army(0);
    extractor->economy().production_mass = 4.0;
    extractor->economy().production_active = true;
    extractor->economy().consumption_energy = 20.0;
    extractor->economy().consumption_active = true;
    extractor->economy().natural_producer = natural;
    auto* x = extractor.get();
    registry.register_entity(std::move(generator));
    registry.register_entity(std::move(extractor));

    for (int i = 0; i < 3; ++i) {
        economy_tick(brain, registry, 0.1);
    }
    CHECK(x->economy().resource_consumed == Catch::Approx(share));
    CHECK(brain.economy().energy.income == Catch::Approx(20.0 * share));
    CHECK(brain.economy().mass.income == Catch::Approx(natural ? 4.0 : 4.0 * share));

    x->economy().consumption_active = false;
    economy_tick(brain, registry, 0.1);
    CHECK(brain.economy().mass.income == Catch::Approx(4.0));
}

TEST_CASE("An army takes in each producer's own tick as a float, in their order",
          "[army][economy]") {
    const auto [rates, as_rates] = GENERATE(std::pair{std::vector<double>{2.0}, true},
                                            std::pair{std::vector<double>{1.1}, false},
                                            std::pair{std::vector{2.0, 1.5, 12.0, 0.9}, false});
    const bool mass = GENERATE(true, false);
    CAPTURE(rates, mass);
    osc::sim::EntityRegistry registry;
    osc::sim::ArmyBrain brain;
    brain.set_index(0);
    brain.set_extra_storage(1000.0, 1000.0);
    osc::f32 banked = 0.0f;
    double per_second = 0.0;
    for (const double rate : rates) {
        auto producer = std::make_unique<osc::sim::Unit>();
        producer->set_army(0);
        producer->economy().production_active = true;
        (mass ? producer->economy().production_mass : producer->economy().production_energy) = rate;
        registry.register_entity(std::move(producer));
        banked += static_cast<osc::f32>(rate) * 0.1f;
        per_second += rate;
    }
    REQUIRE((banked == static_cast<osc::f32>(per_second * 0.1)) == as_rates);

    economy_tick(brain, registry, 0.1);
    const auto& lane = mass ? brain.economy().mass : brain.economy().energy;
    CHECK(lane.stored == banked);
    CHECK(lane.income == banked / 0.1);
    CHECK(brain.get_stat(mass ? "Economy_Income_Mass" : "Economy_Income_Energy") == banked);
}

TEST_CASE("An ally's share is banked as a tick's float, after what the ally has banked",
          "[army][economy]") {
    const bool sharing = GENERATE(true, false);
    CAPTURE(sharing);
    osc::sim::EntityRegistry registry;
    osc::sim::ArmyBrain taker;
    taker.set_index(0);
    taker.set_extra_storage(1000.0, 1000.0);
    auto producer = std::make_unique<osc::sim::Unit>();
    producer->set_army(0);
    producer->economy().production_active = true;
    producer->economy().production_mass = 7.2;
    producer->manage_resources(&taker);
    registry.register_entity(std::move(producer));

    osc::f32 banked = 7.2f * 0.1f;
    int index = 1;
    for (const osc::f32 held : {207.2f, 207.4f}) {
        osc::sim::ArmyBrain giver;
        giver.set_index(index++);
        giver.set_resource_sharing(sharing);
        giver.set_extra_storage(200.0, 200.0);
        giver.set_stored_resources(held, 0.0);
        giver.update_economy(registry, 0.1, {&taker});
        if (sharing) {
            banked += held - 200.0f;
        }
    }
    taker.update_economy(registry, 0.1);
    CHECK(taker.economy().mass.stored == banked);
    CHECK(taker.economy().mass.income == banked / 0.1);
}

TEST_CASE("GiveStorage replaces the army's one extra pair, which outlives the recount",
          "[army][economy]") {
    osc::sim::EntityRegistry registry;
    osc::sim::ArmyBrain brain;
    brain.set_index(0);

    auto unit = std::make_unique<osc::sim::Unit>();
    unit->set_army(0);
    unit->economy().storage_energy = 4000.0;
    unit->economy().storage_mass = 650.0;
    unit->economy().production_active = true;
    registry.register_entity(std::move(unit));

    // An army has no storage of its own: its commander's, as the original's
    // starts with 4000 and 650
    economy_tick(brain, registry, 0.1);
    REQUIRE(brain.economy().energy.max_storage == 4000.0);
    REQUIRE(brain.economy().mass.max_storage == 650.0);

    brain.set_extra_storage(0.0, 10000.0);
    // Usable at once: storage can be filled before the next economy tick.
    REQUIRE(brain.economy().energy.max_storage == 14000.0);
    economy_tick(brain, registry, 0.1);
    economy_tick(brain, registry, 0.1);
    REQUIRE(brain.economy().energy.max_storage == 14000.0);
    REQUIRE(brain.economy().mass.max_storage == 650.0);

    // A second call replaces the pair: GiveStorage('MASS', 500) after
    // GiveStorage('ENERGY', 10000) leaves no extra energy (the original:
    // energy stays at its units' 4000)
    brain.set_extra_storage(500.0, 0.0);
    REQUIRE(brain.economy().energy.max_storage == 4000.0);
    REQUIRE(brain.economy().mass.max_storage == 1150.0);
    economy_tick(brain, registry, 0.1);
    REQUIRE(brain.economy().energy.max_storage == 4000.0);
    REQUIRE(brain.economy().mass.max_storage == 1150.0);

    // Never under nothing
    brain.set_extra_storage(-5000.0, 0.0);
    economy_tick(brain, registry, 0.1);
    REQUIRE(brain.economy().mass.max_storage == 0.0);
}

TEST_CASE("Each storage adds its whole number to the army's", "[army][economy]") {
    struct Case {
        std::vector<double> units;
        double extra;
        osc::f32 held;
    };
    const auto [units, extra, held] =
        GENERATE(Case{{650.0}, 0.0, 650.0f}, Case{{650.0, 1000.0}, 100.0, 1750.0f},
                 Case{{650.7}, 0.0, 650.0f}, Case{{0.6, 0.6}, 0.0, 0.0f},
                 Case{{650.7, 0.6}, 100.7, 750.0f}, Case{{650.7}, -100.7, 550.0f});
    const bool mass = GENERATE(true, false);
    CAPTURE(units, extra, mass);
    osc::lua::LuaState lua;
    osc::sim::SimState sim{lua.raw(), nullptr};
    sim.add_army("ARMY_1", "ARMY_1");
    osc::sim::ArmyBrain& brain = *sim.get_army(0);
    for (const double amount : units) {
        auto store = std::make_unique<osc::sim::Unit>();
        store->set_army(0);
        store->economy().production_active = true;
        (mass ? store->economy().storage_mass : store->economy().storage_energy) = amount;
        sim.entity_registry().register_entity(std::move(store));
    }
    const osc::f32& most =
        mass ? brain.economy().mass.max_storage : brain.economy().energy.max_storage;
    sim.tick();
    brain.set_extra_storage(mass ? extra : 0.0, mass ? 0.0 : extra);
    CHECK(most == held);
    sim.tick();
    CHECK(most == held);
    CHECK(brain.get_stat(mass ? "Economy_MaxStorage_Mass" : "Economy_MaxStorage_Energy") == held);
}

TEST_CASE("A unit's storage joins and leaves its army's total at the unit's own step",
          "[army][economy]") {
    enum class Next { Produces, Paused, Dying, BeingBuilt };
    const Next next = GENERATE(Next::Produces, Next::Paused, Next::Dying, Next::BeingBuilt);
    CAPTURE(next);
    osc::sim::ArmyBrain brain;
    brain.set_extra_storage(0.0, 100.0);
    osc::sim::Unit store;
    store.set_army(0);
    store.economy().production_active = true;
    store.economy().storage_mass = 650.0;
    store.economy().storage_energy = 4000.0;
    store.manage_resources(&brain);
    CHECK(brain.economy().mass.max_storage == 650.0f);
    CHECK(brain.economy().energy.max_storage == 4100.0f);

    if (next == Next::Paused) {
        store.economy().production_active = false;
    } else if (next == Next::Dying) {
        store.begin_dying();
    } else if (next == Next::BeingBuilt) {
        store.set_is_being_built(true);
    }
    store.manage_resources(&brain);
    const bool holds = next == Next::Produces;
    CHECK(brain.economy().mass.max_storage == (holds ? 650.0f : 0.0f));
    CHECK(brain.economy().energy.max_storage == (holds ? 4100.0f : 100.0f));
}

TEST_CASE("A unit destroyed as a beat starts keeps its storage in its army's total until the "
          "beat deletes it",
          "[army][economy]") {
    const bool destroyed = GENERATE(true, false);
    CAPTURE(destroyed);
    osc::lua::LuaState lua;
    osc::sim::SimState sim{lua.raw(), nullptr};
    sim.add_army("ARMY_1", "ARMY_1");
    osc::sim::ArmyBrain& brain = *sim.get_army(0);
    brain.set_extra_storage(200.0, 0.0);
    auto store = std::make_unique<osc::sim::Unit>();
    store->set_army(0);
    store->economy().production_active = true;
    store->economy().storage_mass = 800.0;
    osc::sim::Unit* unit = store.get();
    sim.entity_registry().register_entity(std::move(store));
    sim.tick();
    REQUIRE(brain.economy().mass.max_storage == 1000.0f);
    brain.set_stored_resources(900.0, 0.0);

    if (destroyed) {
        sim.entity_registry().destroy(*unit);
    }
    sim.tick();
    CHECK(brain.economy().mass.stored == 900.0f);
    CHECK(brain.economy().mass.max_storage == (destroyed ? 200.0f : 1000.0f));
    sim.tick();
    CHECK(brain.economy().mass.stored == (destroyed ? 200.0f : 900.0f));
}

TEST_CASE("A save keeps each unit's storage in its army's total", "[army][economy][savegame]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim{lua.raw(), nullptr};
    sim.add_army("ARMY_1", "ARMY_1");
    sim.get_army(0)->set_extra_storage(0.0, 100.0);
    auto store = std::make_unique<osc::sim::Unit>();
    store->set_army(0);
    store->economy().production_active = true;
    store->economy().storage_energy = 4000.0;
    const osc::sim::EntityId id = sim.entity_registry().register_entity(std::move(store));
    sim.tick();

    std::vector<osc::u8> snapshot;
    lua_settop(lua.raw(), 0);
    REQUIRE(osc::sim::save_snapshot(sim, snapshot).empty());
    osc::lua::LuaState lua2;
    lua_settop(lua2.raw(), 0);
    osc::sim::SimState restored{lua2.raw(), nullptr};
    restored.add_army("ARMY_1", "ARMY_1");
    REQUIRE(osc::sim::load_snapshot(restored, snapshot).empty());
    const osc::sim::ArmyBrain& army = *restored.get_army(0);
    CHECK(army.economy().energy.max_storage == 4100.0f);

    auto* unit = static_cast<osc::sim::Unit*>(restored.entity_registry().find(id));
    REQUIRE(unit);
    unit->economy().production_active = false;
    restored.tick();
    CHECK(army.economy().energy.max_storage == 100.0f);
}

TEST_CASE("A request is granted by whether it wants the resource that ran short", "[economy]") {
    // Energy ran short: every request wanting energy gets the pooled share
    osc::sim::GrantRatios energy_short{0.5f, 0.8f, false};
    CHECK(energy_short.of(0.0, 20.0) == 0.5f); // an upkeep
    CHECK(energy_short.of(4.0, 20.0) == 0.5f); // a build
    CHECK(energy_short.of(4.0, 0.0) == 0.8f);  // mass alone
    // Mass ran short: the build gets the pooled share, the upkeep its share
    // of what was left
    osc::sim::GrantRatios mass_short{0.3f, 0.9f, true};
    CHECK(mass_short.of(0.0, 20.0) == 0.9f);
    CHECK(mass_short.of(4.0, 20.0) == 0.3f);
}

TEST_CASE("An energy stall grants a build as little mass as energy, as Moho's economy does",
          "[economy]") {
    // The original game's probe (2026-10-14): a factory asking 4 mass and
    // 19 energy a second beside a Monkeylord's 250 energy upkeep, on 20
    // energy and 1 mass a second, no energy stored. Its progress ran at
    // income over asked; its army's mass rose (it took 0.036 a tick of the
    // 0.4 asked), where the engine had spent all 0.4 and its mass fell.
    Economy e(1.0, 20.0);
    e.brain.set_stored_resources(500.0, 0.0);
    e.builder->economy().consumption_active = true;
    e.builder->economy().consumption_mass = 4.0;
    e.builder->economy().consumption_energy = 19.0;
    e.upkeep->economy().maintenance_active = true;
    e.upkeep->economy().energy_maintenance_override = 250.0;
    economy_tick(e.brain, e.registry, 0.1);

    const osc::sim::GrantRatios& g = e.brain.grant_ratios();
    CHECK_FALSE(g.mass_limits);
    CHECK(g.dual == Catch::Approx(2.0 / 26.9));
    CHECK(g.of(4.0, 19.0) == g.dual);
    CHECK(g.of(0.0, 250.0) == g.dual); // it wants the limiting resource too
    CHECK(e.brain.economy().energy.stored == Catch::Approx(0.0).margin(1e-9));
    // 0.1 income less 0.4 x 2/26.9 spent
    CHECK(e.brain.economy().mass.stored == Catch::Approx(500.0 + 0.1 - 0.4 * 2.0 / 26.9));
    CHECK(e.brain.economy().mass.stored > 500.0);
}

TEST_CASE("A mass stall slows a build but not an energy upkeep", "[economy]") {
    // The pooled request (the build) is bounded by mass; the upkeep, wanting
    // only energy, shares what the build left of the energy, all of it here
    Economy e(0.0, 1000.0);
    e.brain.set_stored_resources(0.5, 4000.0);
    e.builder->economy().consumption_active = true;
    e.builder->economy().consumption_mass = 10.0;
    e.builder->economy().consumption_energy = 50.0;
    e.upkeep->economy().maintenance_active = true;
    e.upkeep->economy().energy_maintenance_override = 100.0;
    e.upkeep->add_intel("Radar", 50.0f);
    e.upkeep->enable_intel("Radar");
    economy_tick(e.brain, e.registry, 0.1);

    const osc::sim::GrantRatios& g = e.brain.grant_ratios();
    CHECK(g.mass_limits);
    CHECK(g.dual == Catch::Approx(0.5));
    CHECK(g.single == 1.0);
    CHECK(g.of(10.0, 50.0) == Catch::Approx(0.5));
    CHECK(g.of(0.0, 100.0) == 1.0);
    CHECK(e.builder->economy().consumption_request.limiting_rate() == Catch::Approx(0.5));
    // The upkeep is granted in full, so it stays on (a mass stall stops no
    // radar, cloak or shield)
    CHECK(e.upkeep->economy().maintenance_active);
    CHECK(e.upkeep->is_intel_enabled("Radar"));
    // The build's energy at its share, the upkeep's in full
    CHECK(e.brain.economy().energy.stored ==
          Catch::Approx(4000.0 + 100.0 - 5.0 * 0.5 - 10.0).margin(1e-9));
    CHECK(e.brain.economy().mass.stored == Catch::Approx(0.0).margin(1e-9));
    // As Moho reports them: mass used at the build's share; energy at each
    // request's
    CHECK(e.brain.mass_efficiency() == Catch::Approx(0.5));
    CHECK(e.brain.energy_efficiency() == Catch::Approx((50.0 * 0.5 + 100.0) / 150.0));
}

TEST_CASE("A request is worked from two ticks after it is made, as Moho's ResourceConsumed",
          "[economy]") {
    // The original game (the timing probe, 2026-10-14): a factory's new
    // unit appears a tick after the order, GetResourceConsumed answers 0 for
    // that tick and the next, and progress starts the tick after. A request
    // made in one tick is granted in the next, and worked from the one after.
    Economy e(5.0, 100.0);
    e.brain.set_stored_resources(800.0, 4000.0);
    auto& econ = e.builder->economy();
    CHECK(econ.resource_consumed == 0.0); // asking for nothing
    // The request is made during a tick's orders, after its economy
    econ.consumption_active = true;
    econ.consumption_mass = 4.0;
    econ.consumption_energy = 19.0;
    economy_tick(e.brain, e.registry, 0.1); // the next tick: granted
    CHECK(econ.consumption_request.limiting_rate() == 1.0f);
    CHECK(econ.resource_consumed == 0.0);
    economy_tick(e.brain, e.registry, 0.1); // the one after: worked
    CHECK(econ.resource_consumed == 1.0);
    // And when it stops asking, its work stops at once (the original: 0 the
    // tick after a factory's unit is done)
    econ.consumption_active = false;
    economy_tick(e.brain, e.registry, 0.1);
    CHECK(econ.resource_consumed == 0.0);
}

TEST_CASE("A request that stops before working its grant gives it back", "[economy]") {
    // Moho's SetConsumptionActive(false) returns the request's mGranted to
    // the army's next income: a build done (or cancelled) the tick after a
    // grant wastes nothing
    Economy e(0.0, 0.0);
    e.brain.set_stored_resources(500.0, 2000.0);
    auto& econ = e.builder->economy();
    econ.consumption_active = true;
    econ.consumption_mass = 4.0;
    econ.consumption_energy = 20.0;
    economy_tick(e.brain, e.registry, 0.1); // granted, taken from the stores
    CHECK(e.brain.economy().mass.stored == Catch::Approx(499.6));
    CHECK(e.brain.economy().energy.stored == Catch::Approx(1998.0));
    e.builder->set_consumption_active(false, &e.brain); // done before working it
    economy_tick(e.brain, e.registry, 0.1);
    CHECK(e.brain.economy().mass.stored == Catch::Approx(500.0));
    CHECK(e.brain.economy().energy.stored == Catch::Approx(2000.0));
    CHECK(e.brain.economy().mass.income == Catch::Approx(4.0));
}

TEST_CASE("An upkeep set through the engine's own fields reads granted too", "[economy]") {
    // Retail's scripts fold upkeep into the unit's consumption request; the
    // engine's SetMaintenanceConsumptionActive binding keeps it apart. Either
    // way GetResourceConsumed reads its grant: retail's IntelWatchThread
    // turns a radar off when it is not 1.
    Economy e(5.0, 100.0);
    e.brain.set_stored_resources(800.0, 4000.0);
    auto& econ = e.upkeep->economy();
    econ.maintenance_active = true;
    econ.energy_maintenance_override = 20.0;
    economy_tick(e.brain, e.registry, 0.1);
    economy_tick(e.brain, e.registry, 0.1);
    CHECK(econ.resource_consumed == 1.0);
    econ.maintenance_active = false;
    economy_tick(e.brain, e.registry, 0.1);
    CHECK(econ.resource_consumed == 0.0);
}

TEST_CASE("An economy with enough grants every request in full", "[economy]") {
    Economy e(5.0, 100.0);
    e.brain.set_stored_resources(800.0, 4000.0);
    e.builder->economy().consumption_active = true;
    e.builder->economy().consumption_mass = 4.0;
    e.builder->economy().consumption_energy = 19.0;
    economy_tick(e.brain, e.registry, 0.1);
    CHECK(e.brain.grant_ratios().dual == 1.0);
    CHECK(e.brain.grant_ratios().single == 1.0);
    CHECK(e.brain.mass_efficiency() == 1.0);
    CHECK(e.brain.economy().mass.stored == Catch::Approx(800.0 + 0.5 - 0.4));
}

TEST_CASE("A unit's request keeps what it was granted, and works at the share of what it asks "
          "that the grant covers",
          "[economy]") {
    enum class Change { None, Raised, Lowered, Stopped, Restarted };
    const Change change =
        GENERATE(Change::None, Change::Raised, Change::Lowered, Change::Stopped, Change::Restarted);
    CAPTURE(static_cast<int>(change));
    Economy e(5.0, 100.0);
    e.brain.set_stored_resources(800.0, 4000.0);
    auto& econ = e.builder->economy();
    econ.consumption_active = true;
    econ.consumption_energy = 2.0;
    for (int i = 0; i < 3; ++i) {
        economy_tick(e.brain, e.registry, 0.1);
    }
    switch (change) {
    case Change::None: break;
    case Change::Raised:
        econ.consumption_energy = 62.0;
        econ.consumption_mass = 10.0;
        break;
    case Change::Lowered: econ.consumption_energy = 1.0; break;
    case Change::Stopped:
    case Change::Restarted: e.builder->set_consumption_active(false, &e.brain); break;
    }
    e.registry.for_each_unit(
        [&](osc::sim::Entity& u) { static_cast<osc::sim::Unit&>(u).manage_resources(&e.brain); });
    const double worked = econ.resource_consumed;
    e.brain.update_economy(e.registry, 0.1);
    const double asked = e.brain.economy().energy.requested;
    const double income = e.brain.economy().energy.income;
    if (change == Change::Restarted) {
        e.builder->set_consumption_active(true, &e.brain);
        e.builder->manage_resources(&e.brain);
    }
    switch (change) {
    case Change::None:
        CHECK(worked == 1.0);
        CHECK(asked == Catch::Approx(2.0));
        CHECK(income == Catch::Approx(100.0));
        break;
    case Change::Raised:
        CHECK(worked == 0.0);
        CHECK(asked == Catch::Approx(60.0));
        CHECK(e.brain.economy().mass.requested == Catch::Approx(10.0));
        break;
    case Change::Lowered:
        CHECK(worked == 1.0);
        CHECK(asked == Catch::Approx(0.0).margin(1e-6));
        break;
    case Change::Stopped:
        CHECK(worked == 0.0);
        CHECK(asked == Catch::Approx(0.0).margin(1e-6));
        CHECK(income == Catch::Approx(102.0));
        break;
    case Change::Restarted:
        CHECK(income == Catch::Approx(102.0));
        CHECK(econ.resource_consumed == 1.0);
        break;
    }
}

TEST_CASE("An army's store is a float, as Moho's economy holds it", "[economy]") {
    // The original game's stallstart probe (2026-10-23, "midbuild"): a
    // factory asking 4 mass and 19 energy a second beside a Monkeylord's 250
    // energy upkeep, on 20 energy and 1 mass a second, 277 energy stored.
    // The store runs dry on the twelfth tick, granting 0.189592 of what was
    // asked, and the mass store reads 647.50 five ticks later. A double
    // store gave 0.189591 and 647.51.
    Economy e(1.0, 20.0);
    e.brain.set_stored_resources(650.5, 277.0);
    e.builder->economy().consumption_active = true;
    e.builder->economy().consumption_mass = 4.0;
    e.builder->economy().consumption_energy = 19.0;
    e.upkeep->economy().maintenance_active = true;
    e.upkeep->economy().energy_maintenance_override = 250.0;
    for (int tick = 0; tick < 12; ++tick) {
        economy_tick(e.brain, e.registry, 0.1);
    }
    CHECK(e.brain.grant_ratios().dual == Catch::Approx(0.1895923).epsilon(0).margin(3e-7));
    for (int tick = 0; tick < 4; ++tick) {
        economy_tick(e.brain, e.registry, 0.1);
    }
    CHECK(e.brain.economy().mass.stored == Catch::Approx(647.50).epsilon(0).margin(0.005));
}

TEST_CASE("An army sums what its requests are short of in floats, as Moho's economy does",
          "[economy]") {
    const float short_of = GENERATE(6e-8f, 1e-6f);
    CAPTURE(short_of);
    Economy e(0.0, 0.0);
    e.brain.set_stored_resources(0.0, 50.0);
    e.builder->economy().consumption_active = true;
    e.builder->economy().consumption_energy = 1000.0;
    osc::sim::EconRequest whole;
    whole.requested.energy = 1.0f;
    whole.granted.energy = 1.0f - short_of;
    e.brain.add_request(whole);
    e.brain.update_economy(e.registry, 0.1);
    CHECK(e.brain.grant_ratios().dual == 0.5);
}
