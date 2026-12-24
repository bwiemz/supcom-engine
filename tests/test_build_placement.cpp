// Structure placement rules behind brain:CanBuildStructureAt and
// brain:FindPlaceToBuild (roadmap M185): the retail AI queues a base by
// asking for a spot, ordering the build, and asking again, so a spot with a
// pending order must read as taken.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "map/heightmap.hpp"
#include "map/pathfinding_grid.hpp"
#include "map/terrain.hpp"
#include "renderer/input_handler.hpp"
#include "renderer/renderer.hpp"
#include "sim/army_brain.hpp"
#include "sim/build_placement.hpp"
#include "sim/manipulator.hpp"
#include "sim/shield.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <cmath>
#include <lua.h>
}

#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

using osc::sim::PlacementRules;
using osc::sim::SimState;
using osc::sim::StructurePlacement;
using osc::sim::Unit;

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

constexpr osc::u32 kMapSize = 128;

/// 128x128 map: dry land for x < 64, sea (water elevation above ground) beyond.
void make_coast_world(SimState& sim) {
    std::vector<osc::u16> heights((kMapSize + 1) * (kMapSize + 1), 1000);
    for (osc::u32 z = 0; z <= kMapSize; ++z)
        for (osc::u32 x = 64; x <= kMapSize; ++x)
            heights[z * (kMapSize + 1) + x] = 100; // ~0.8 units, under the sea
    osc::map::Heightmap hm(kMapSize, kMapSize, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 5.0f, true));
    sim.build_pathfinding_grid();
}

PlacementRules rules_for(const std::string& bp) {
    PlacementRules r;
    if (bp == "pgen") {
        r.size_x = r.size_z = 2.0f;
    } else if (bp == "factory") {
        r.size_x = r.size_z = 8.0f;
    } else if (bp == "mex") {
        r.size_x = r.size_z = 2.0f;
        r.deposit = PlacementRules::Deposit::Mass;
    } else if (bp == "seafactory") {
        r.size_x = r.size_z = 8.0f;
        r.on_land = false;
        r.on_water = true;
    }
    return r;
}

Unit* spawn(SimState& sim, osc::i32 army, osc::f32 x, osc::f32 z) {
    auto u = std::make_unique<Unit>();
    u->set_army(army);
    u->set_position({x, 0.0f, z});
    u->add_category("ENGINEER");
    auto* raw = u.get();
    sim.entity_registry().register_entity(std::move(u));
    return raw;
}

void order_build(Unit* builder, const std::string& bp, osc::f32 x, osc::f32 z) {
    osc::sim::UnitCommand cmd;
    cmd.type = osc::sim::CommandType::BuildMobile;
    cmd.target_pos = {x, 0.0f, z};
    cmd.blueprint_id = bp;
    builder->push_command(cmd, false);
}

} // namespace

TEST_CASE("placement: terrain layer and map bounds", "[placement]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    StructurePlacement p(sim, 0, rules_for);

    CHECK(p.can_build("pgen", 20.0f, 20.0f));
    CHECK_FALSE(p.can_build("pgen", 100.0f, 20.0f));       // land-only, at sea
    CHECK(p.can_build("seafactory", 100.0f, 20.0f));       // naval, at sea
    CHECK_FALSE(p.can_build("seafactory", 20.0f, 20.0f));  // naval, on land
    CHECK_FALSE(p.can_build("factory", 2.0f, 20.0f));      // hangs off the map
}

TEST_CASE("placement: structures block, edge contact is allowed", "[placement]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    auto* pgen = spawn(sim, 1, 20.0f, 20.0f); // any army's structure blocks
    pgen->add_category("STRUCTURE");
    pgen->set_footprint_size(2.0f, 2.0f);
    pgen->set_is_being_built(true);           // under construction counts
    StructurePlacement p(sim, 0, rules_for);

    CHECK_FALSE(p.can_build("pgen", 20.0f, 20.0f));
    CHECK_FALSE(p.can_build("pgen", 21.0f, 20.0f)); // overlaps by half
    CHECK(p.can_build("pgen", 22.0f, 20.0f));       // shares an edge
    CHECK_FALSE(p.can_build("factory", 24.0f, 20.0f));
}

TEST_CASE("placement: pending build orders reserve their site for the army",
          "[placement]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    auto* engineer = spawn(sim, 0, 10.0f, 10.0f);
    order_build(engineer, "factory", 30.0f, 30.0f);
    order_build(engineer, "pgen", 40.0f, 30.0f);

    StructurePlacement mine(sim, 0, rules_for, true);
    CHECK_FALSE(mine.can_build("pgen", 30.0f, 30.0f)); // inside the queued factory
    CHECK_FALSE(mine.can_build("pgen", 40.0f, 30.0f)); // the queued pgen itself
    CHECK(mine.can_build("pgen", 42.0f, 30.0f));

    StructurePlacement theirs(sim, 1, rules_for, true); // another army's plans
    CHECK(theirs.can_build("pgen", 30.0f, 30.0f));
}

TEST_CASE("placement: a build order being moved doesn't block its own new site", "[placement]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    auto* engineer = spawn(sim, 0, 10.0f, 10.0f);
    osc::sim::UnitCommand cmd;
    cmd.type = osc::sim::CommandType::BuildMobile;
    cmd.target_pos = {30.0f, 0.0f, 30.0f};
    cmd.blueprint_id = "factory";
    cmd.command_id = 6;
    engineer->push_command(cmd, false);
    CHECK_FALSE(StructurePlacement(sim, 0, rules_for, true).can_build("factory", 32.0f, 30.0f));
    CHECK(StructurePlacement(sim, 0, rules_for, true, 6).can_build("factory", 32.0f, 30.0f));
    CHECK_FALSE(StructurePlacement(sim, 0, rules_for, true, 7).can_build("factory", 32.0f, 30.0f));
}

TEST_CASE("placement: extractors need a free deposit", "[placement]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    osc::sim::ResourceDeposit mass;
    mass.x = 30.0f;
    mass.z = 40.0f;
    sim.add_resource_deposit(mass);

    StructurePlacement p(sim, 0, rules_for);
    CHECK(p.can_build("mex", 30.0f, 40.0f));
    CHECK_FALSE(p.can_build("mex", 50.0f, 40.0f)); // no deposit there
    CHECK(p.can_build("pgen", 50.0f, 40.0f));      // non-extractors don't care

    auto* mex = spawn(sim, 0, 30.0f, 40.0f);
    mex->add_category("STRUCTURE");
    mex->set_footprint_size(2.0f, 2.0f);
    StructurePlacement after(sim, 0, rules_for);
    CHECK_FALSE(after.can_build("mex", 30.0f, 40.0f)); // deposit taken
}

TEST_CASE("placement: nothing but an extractor stands on a deposit, as in Moho", "[placement]") {
    // Moho's OCCUPY_Check: a structure without a deposit restriction is
    // refused where its skirt meets a deposit's cells grown by half a cell
    // (mass) or a cell and a half (hydrocarbon). Ryan, 2026-10-17: a light
    // artillery built on a mass point.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    osc::sim::ResourceDeposit mass;
    mass.x = 30.5f; // cell 30..31, grown to 29.5..31.5
    mass.z = 40.5f;
    sim.add_resource_deposit(mass);
    osc::sim::ResourceDeposit hydro;
    hydro.x = 10.5f; // cells 9..12 (size 3), grown to 7.5..13.5
    hydro.z = 10.5f;
    hydro.size = 3.0f;
    hydro.type = osc::sim::ResourceDeposit::Hydrocarbon;
    sim.add_resource_deposit(hydro);

    StructurePlacement p(sim, 0, rules_for);
    CHECK_FALSE(p.can_build("pgen", 30.5f, 40.5f)); // on it
    CHECK_FALSE(p.can_build("pgen", 32.0f, 40.5f)); // skirt 31..33 over 31.5
    CHECK(p.can_build("pgen", 32.5f, 40.5f));       // skirt 31.5..33.5: beside it
    CHECK_FALSE(p.can_build("pgen", 14.0f, 10.5f)); // skirt 13..15 over 13.5
    CHECK(p.can_build("pgen", 14.5f, 10.5f));       // beside the hydrocarbon's margin
}

TEST_CASE("placement: an extractor goes on its deposit's own cell", "[placement]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    osc::sim::ResourceDeposit mass;
    mass.x = 30.5f;
    mass.z = 40.5f;
    sim.add_resource_deposit(mass);
    const auto rules = [](const std::string& bp) {
        PlacementRules r = rules_for(bp);
        if (bp == "mex") {
            r.size_x = r.size_z = 1.0f;
        }
        return r;
    };

    StructurePlacement p(sim, 0, rules);
    CHECK(p.can_build("mex", 30.5f, 40.5f));
    CHECK_FALSE(p.can_build("mex", 31.5f, 40.5f));
    CHECK_FALSE(p.can_build("mex", 29.5f, 39.5f));
}

TEST_CASE("placement: an off-half-cell deposit rounds its refused ring with its extractor",
          "[placement]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    std::vector<osc::u16> heights(1025 * 1025, 1000);
    osc::map::Heightmap hm(1024, 1024, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    sim.build_pathfinding_grid();
    osc::sim::ResourceDeposit mass;
    mass.x = 876.499f; // X1MP_009 Mass 88: corner 875.999 rounds to cell 876.
    mass.z = 281.5f;
    sim.add_resource_deposit(mass);
    StructurePlacement p(sim, 0, rules_for);
    CHECK_FALSE(p.can_build("pgen", 877.5f, 281.5f));
    CHECK(p.can_build("pgen", 874.0f, 281.5f));
    CHECK(p.can_build("pgen", 878.5f, 281.5f));
}

TEST_CASE("placement: a structure's skirt starts from its footprint's corner rounded to a cell, "
          "as Moho's GetSkirtRect",
          "[placement]") {
    const auto pgen_at = [](osc::f32 x) {
        return osc::sim::StructureSite::of(x, 335.5f, 1.0f, 1.0f, 2.0f, 2.0f, -0.5f, -0.5f);
    };
    CHECK(pgen_at(680.0f).x0 == 679.5f);
    CHECK(pgen_at(680.0f).x1 == 681.5f);
    CHECK(pgen_at(680.0f).z0 == 334.5f);
    CHECK(pgen_at(681.0f).x0 == 679.5f);
    CHECK(pgen_at(682.0f).x0 == 681.5f);
    const auto odd = osc::sim::StructureSite::of(30.0f, 40.0f, 4.0f, 4.0f, 1.0f, 1.0f, 0.5f, 0.5f);
    CHECK(odd.x0 == 28.0f);
    CHECK(odd.x1 == 32.0f);

    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    osc::sim::ResourceDeposit mass;
    mass.x = 28.5f;
    mass.z = 40.5f;
    sim.add_resource_deposit(mass);
    const auto rules = [](const std::string& bp) {
        PlacementRules r = rules_for(bp);
        if (bp == "pgen") {
            r.size_x = r.size_z = 1.0f;
            r.skirt_x = r.skirt_z = 2.0f;
            r.skirt_off_x = r.skirt_off_z = -0.5f;
        } else if (bp == "odd") {
            r.size_x = r.size_z = 4.0f;
            r.skirt_x = r.skirt_z = 1.0f;
        }
        return r;
    };
    StructurePlacement p(sim, 0, rules);
    CHECK(p.can_build("pgen", 30.0f, 40.5f));
    CHECK_FALSE(p.can_build("pgen", 29.0f, 40.5f));

    LuaGuard g2;
    SimState bumpy(g2.L, nullptr);
    std::vector<osc::u16> heights((kMapSize + 1) * (kMapSize + 1), 1000);
    heights[20 * (kMapSize + 1) + 21] = 2000;
    osc::map::Heightmap hm(kMapSize, kMapSize, 1.0f / 128.0f, std::move(heights));
    bumpy.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    bumpy.build_pathfinding_grid();
    StructurePlacement q(bumpy, 0, rules);
    CHECK_FALSE(q.can_build("odd", 20.0f, 20.0f));
    CHECK(q.can_build("odd", 30.0f, 20.0f));
}

TEST_CASE("placement: a structure's skirt is its pad", "[placement]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    // An air factory's: footprint 5, skirt 8 from 1.5 outside it
    auto* factory = spawn(sim, 0, 30.5f, 30.5f);
    factory->add_category("STRUCTURE");
    factory->set_footprint_size(5.0f, 5.0f);
    factory->set_skirt(8.0f, 8.0f, -1.5f, -1.5f);
    // A T1 extractor's or power generator's: footprint 1, skirt 2
    const auto rules = [](const std::string& bp) {
        PlacementRules r = rules_for(bp);
        if (bp == "pgen") {
            r.size_x = r.size_z = 1.0f;
            r.skirt_x = r.skirt_z = 2.0f;
            r.skirt_off_x = r.skirt_off_z = -0.5f;
        }
        return r;
    };

    StructurePlacement p(sim, 0, rules);
    CHECK_FALSE(p.can_build("pgen", 30.5f, 34.5f));
    CHECK(p.can_build("pgen", 30.5f, 35.5f));
    auto* engineer = spawn(sim, 0, 10.0f, 10.0f);
    int along = 0;
    for (int i = 0; i < 7; ++i) {
        const osc::f32 x = 27.5f + static_cast<osc::f32>(i);
        if (StructurePlacement(sim, 0, rules, true).can_build("pgen", x, 35.5f)) {
            order_build(engineer, "pgen", x, 35.5f);
            ++along;
        }
    }
    CHECK(along == 4);
}

TEST_CASE("placement: an order not yet in a queue reserves its site", "[placement]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    auto* engineer = spawn(sim, 0, 10.0f, 10.0f);
    osc::sim::ScheduledCommand order;
    order.exec_beat = sim.tick_count() + 1;
    order.unit_ids = {engineer->entity_id()};
    order.command.type = osc::sim::CommandType::BuildMobile;
    order.command.target_pos = {30.0f, 0.0f, 30.0f};
    order.command.blueprint_id = "pgen";
    sim.command_scheduler().submit(order);

    CHECK_FALSE(StructurePlacement(sim, 0, rules_for, true).can_build("pgen", 30.0f, 30.0f));
    CHECK(StructurePlacement(sim, 1, rules_for, true).can_build("pgen", 30.0f, 30.0f));
    CHECK(StructurePlacement(sim, 0, rules_for).can_build("pgen", 30.0f, 30.0f));
}

TEST_CASE("placement: an order not yet run that replaces a queue doesn't free its sites yet",
          "[placement]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    auto* engineer = spawn(sim, 0, 10.0f, 10.0f);
    order_build(engineer, "pgen", 30.0f, 30.0f);
    osc::sim::UnitCommand cmd;
    cmd.type = osc::sim::CommandType::BuildMobile;
    cmd.target_pos = {40.0f, 0.0f, 30.0f};
    cmd.blueprint_id = "pgen";
    sim.schedule_command(0, {engineer->entity_id()}, cmd, true);

    StructurePlacement p(sim, 0, rules_for, true);
    CHECK_FALSE(p.can_build("pgen", 30.0f, 30.0f));
    CHECK_FALSE(p.can_build("pgen", 40.0f, 30.0f));
    CHECK(p.can_build("pgen", 50.0f, 30.0f));
}

TEST_CASE("placement: the interface keeps a skirt more than 2 inside the playable area, the sim "
          "doesn't",
          "[placement][interface]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    const auto rules = [](const std::string& bp) {
        PlacementRules r = rules_for(bp);
        if (bp == "padded") {
            r.size_x = r.size_z = 2.0f;
            r.skirt_x = r.skirt_z = 4.0f;
            r.skirt_off_x = r.skirt_off_z = -1.0f;
        }
        return r;
    };
    const StructurePlacement ui(sim, 0, rules, true);
    const StructurePlacement own(sim, 0, rules);
    struct Case {
        const char* bp;
        osc::f32 x, z;
        bool ui;
    };
    const auto check = [&](std::initializer_list<Case> cases) {
        for (const Case& c : cases) {
            CAPTURE(c.bp, c.x, c.z);
            CHECK(ui.can_build(c.bp, c.x, c.z) == c.ui);
            CHECK(own.can_build(c.bp, c.x, c.z));
        }
    };
    check({{"pgen", 3.0f, 30.0f, false},
           {"pgen", 4.0f, 30.0f, true},
           {"padded", 4.0f, 30.0f, false},
           {"padded", 5.0f, 30.0f, true},
           {"pgen", 30.0f, 125.0f, false},
           {"pgen", 30.0f, 124.0f, true}});
    sim.set_playable_rect(10.0f, 10.0f, 50.0f, 60.0f);
    check({{"pgen", 13.0f, 30.0f, false},
           {"pgen", 14.0f, 30.0f, true},
           {"pgen", 47.0f, 30.0f, false},
           {"pgen", 46.0f, 30.0f, true},
           {"pgen", 30.0f, 13.0f, false},
           {"pgen", 30.0f, 57.0f, false},
           {"pgen", 30.0f, 56.0f, true}});
}

TEST_CASE("placement: a structure out of the army's sight doesn't refuse the interface's site, it "
          "does the sim's",
          "[placement][interface]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");
    auto* theirs = spawn(sim, 1, 30.0f, 30.0f);
    theirs->add_category("STRUCTURE");
    theirs->set_footprint_size(2.0f, 2.0f);
    const auto ui = [&](osc::i32 army) {
        return StructurePlacement(sim, army, rules_for, true).can_build("pgen", 30.0f, 30.0f);
    };
    const auto own = [&] {
        return StructurePlacement(sim, 0, rules_for).can_build("pgen", 30.0f, 30.0f);
    };
    sim.tick();
    sim.tick();
    CHECK(ui(0));
    CHECK_FALSE(ui(1));
    CHECK_FALSE(ui(-1));
    CHECK_FALSE(own());

    auto* eye = spawn(sim, 0, 40.0f, 30.0f);
    eye->add_intel("Radar", 20.0f);
    eye->enable_intel("Radar");
    osc::test::tick_until([&] { sim.tick(); }, "army 0's radar reaches the structure", 10,
                          [&] { return sim.recon_flags(theirs->entity_id(), 0).radar; });
    CHECK(ui(0));
    eye->add_intel("Vision", 20.0f);
    eye->enable_intel("Vision");
    osc::test::tick_until([&] { sim.tick(); }, "army 0 sees the structure", 10,
                          [&] { return sim.recon_flags(theirs->entity_id(), 0).vision; });
    CHECK_FALSE(ui(0));
    CHECK_FALSE(own());
}

TEST_CASE("placement: what is being built refuses the interface's site, a mobile unit once done "
          "doesn't",
          "[placement][interface]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    auto* unit = spawn(sim, 0, 30.0f, 30.0f);
    unit->set_footprint_size(2.0f, 2.0f);
    const auto can = [&](bool interface) {
        return StructurePlacement(sim, 0, rules_for, interface).can_build("pgen", 31.0f, 30.0f);
    };
    unit->set_motion_type("RULEUMT_Land");
    unit->set_is_being_built(true);
    CHECK_FALSE(can(true));
    CHECK(can(false));
    unit->set_is_being_built(false);
    CHECK(can(true));
    CHECK(can(false));
    unit->set_motion_type("RULEUMT_None");
    unit->add_category("STRUCTURE");
    for (const bool being_built : {true, false}) {
        unit->set_is_being_built(being_built);
        CHECK_FALSE(can(true));
        CHECK_FALSE(can(false));
    }
}

TEST_CASE("placement: another army's build orders count for an observer alone, a guard's part in "
          "one for nobody",
          "[placement][interface]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    order_build(spawn(sim, 1, 10.0f, 10.0f), "pgen", 30.0f, 30.0f);
    osc::sim::UnitCommand helped;
    helped.type = osc::sim::CommandType::BuildMobile;
    helped.target_pos = {40.0f, 0.0f, 30.0f};
    helped.blueprint_id = "pgen";
    helped.command_id = 7;
    helped.from_guard = true;
    spawn(sim, 0, 14.0f, 10.0f)->push_command(helped, false);
    const auto ui = [&](osc::i32 army, osc::f32 x) {
        return StructurePlacement(sim, army, rules_for, true).can_build("pgen", x, 30.0f);
    };
    CHECK(ui(0, 30.0f));
    CHECK_FALSE(ui(1, 30.0f));
    CHECK_FALSE(ui(-1, 30.0f));
    CHECK(ui(0, 40.0f));
    CHECK(StructurePlacement(sim, 0, rules_for).can_build("pgen", 30.0f, 30.0f));
}

TEST_CASE("placement: a pathfinding obstacle doesn't refuse a site", "[placement][interface]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    sim.pathfinding_grid()->mark_obstacle(30.0f, 30.0f, 2.0f, 2.0f);
    for (const bool interface : {true, false}) {
        CAPTURE(interface);
        CHECK(StructurePlacement(sim, 0, rules_for, interface).can_build("pgen", 30.0f, 30.0f));
    }
}

TEST_CASE("placement: a seabed structure goes on the ground under the sea", "[placement]") {
    // An extractor's BuildOnLayerCaps give LAYER_Land and LAYER_Seabed: it
    // stands on dry land or on the sea floor, never afloat on its own.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    const auto rules = [](const std::string& bp) {
        PlacementRules r = rules_for(bp);
        if (bp == "seabed") {
            r.size_x = r.size_z = 2.0f;
            r.on_seabed = true;
        }
        return r;
    };
    StructurePlacement p(sim, 0, rules);
    CHECK(p.can_build("seabed", 100.0f, 20.0f)); // under the sea
    CHECK(p.can_build("seabed", 20.0f, 20.0f));  // on land
    CHECK_FALSE(p.can_build("pgen", 100.0f, 20.0f));
}

TEST_CASE("placement: a ghost stands where its structure would", "[placement]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    osc::renderer::InputHandler input;
    osc::renderer::CommandModeHooks hooks;
    hooks.can_place = [&sim](osc::i32, const std::string& bp, osc::f32, osc::f32, osc::u32) {
        sim.placement_rules(bp, [&bp] { return rules_for(bp); });
        return true;
    };
    input.set_command_mode_hooks(std::move(hooks));
    sim.set_build_ghost("seafactory", 8.0f, 8.0f);
    CHECK(input.ghost_at(sim, 100.0f, 20.0f).y == Catch::Approx(5.0f));
    sim.set_build_ghost("pgen", 2.0f, 2.0f);
    CHECK(input.ghost_at(sim, 20.0f, 20.0f).y ==
          Catch::Approx(sim.terrain()->get_terrain_height(20.0f, 20.0f)));
}

TEST_CASE("placement: a build template shows a ghost of each structure, its own blueprint "
          "judged on its own, none off the playable area",
          "[placement][build_template]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim); // land for x < 64, sea beyond
    osc::renderer::InputHandler input;
    osc::renderer::CommandModeHooks hooks;
    hooks.can_place = [&sim](osc::i32 army, const std::string& bp, osc::f32 x, osc::f32 z,
                             osc::u32) {
        sim.placement_rules(bp, [&bp] { return rules_for(bp); });
        return StructurePlacement(sim, army, rules_for).can_build(bp, x, z);
    };
    hooks.footprint = [](const std::string& bp) {
        const PlacementRules r = rules_for(bp);
        return std::array<osc::f32, 2>{r.size_x, r.size_z};
    };
    input.set_command_mode_hooks(std::move(hooks));
    // A generator, a factory 10 east of it, a generator 30 east (in the sea)
    auto& t = input.build_template();
    t.span_x = 40;
    t.span_z = 8;
    t.entries = {{"pgen", 1, 0, 0}, {"factory", 2, 10, 0}, {"pgen", 3, 30, 0}};
    osc::renderer::CommandMode mode;
    mode.mode = "build";
    mode.name = "pgen";
    REQUIRE(input.placing_template(mode));
    // Lead 2x2: corner cell (lrint(39.3), lrint(19.2)) = (39, 19), so the
    // anchor is (39.5, 19.5) and the generator snaps to (39, 19) --
    // nearbyint(38.5) and nearbyint(18.5) round to even, + 1 -- the 8x8
    // factory to (50, 20), the far generator to (69, 19).
    const auto ghost = input.template_ghost(sim, mode, 40.3f, 20.2f, 40.3f, 20.2f);
    REQUIRE(ghost);
    CHECK(ghost->blueprint_id == "pgen");
    CHECK(ghost->x == 39.0f);
    CHECK(ghost->z == 19.0f);
    CHECK(ghost->valid);
    REQUIRE(ghost->line.size() == 2);
    CHECK(ghost->line[0].blueprint_id == "factory");
    CHECK(ghost->line[0].x == 50.0f);
    CHECK(ghost->line[0].z == 20.0f);
    CHECK(ghost->line[0].valid);
    CHECK(ghost->line[1].blueprint_id == "pgen");
    CHECK(ghost->line[1].x == 69.0f);
    CHECK_FALSE(ghost->line[1].valid); // in the sea, the rest still valid

    // The far generator off the playable area: no ghost for it
    sim.set_playable_rect(0, 0, 60, 128);
    const auto inside = input.template_ghost(sim, mode, 40.3f, 20.2f, 40.3f, 20.2f);
    REQUIRE(inside);
    CHECK(inside->line.size() == 1);
    input.build_template() = {};
    CHECK_FALSE(input.placing_template(mode));
}

TEST_CASE("placement: on FAF's data a template led by an extractor snaps to a mass deposit",
          "[placement][build_template]") {
    // FA-Binary-Patches hooks/BuildTemplateSnap.cpp: Moho's template doesn't
    // snap; FAF's exe snaps one whose lead goes on a mass deposit, though
    // still not one whose lead goes on a hydrocarbon
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    sim.add_resource_deposit({30.5f, 0, 40.5f, 1.0f, osc::sim::ResourceDeposit::Mass});
    sim.add_resource_deposit({34.5f, 0, 39.5f, 3.0f, osc::sim::ResourceDeposit::Hydrocarbon});
    osc::renderer::InputHandler input;
    osc::renderer::CommandModeHooks hooks;
    hooks.footprint = [](const std::string&) { return std::array<osc::f32, 2>{1, 1}; };
    input.set_command_mode_hooks(std::move(hooks));
    // An extractor and a storage beside it
    auto& t = input.build_template();
    t.span_x = 3;
    t.span_z = 1;
    t.entries = {{"mex", 1, 0, 0}, {"storage", 2, 2, 0}};
    osc::renderer::CommandMode mode;
    mode.mode = "build";
    mode.name = "mex";
    mode.deposit = PlacementRules::Deposit::Mass;
    const auto lead = [&] {
        auto ghost = input.template_ghost(sim, mode, 31.8f, 39.6f, 31.8f, 39.6f);
        REQUIRE(ghost);
        REQUIRE(ghost->line.size() == 1);
        CHECK(ghost->line[0].x == ghost->x + 2.0f);
        return std::array<osc::f32, 2>{ghost->x, ghost->z};
    };
    CHECK(lead() == std::array<osc::f32, 2>{31.5f, 39.5f}); // where the cursor is
    sim.set_faf_exe(true);
    CHECK(lead() == std::array<osc::f32, 2>{30.5f, 40.5f}); // on the deposit
    mode.deposit = PlacementRules::Deposit::Hydrocarbon;
    CHECK(lead() == std::array<osc::f32, 2>{31.5f, 39.5f});
}

TEST_CASE("Structure placement snaps to the build grid", "[placement]") {
    float x = 10.3f, z = 20.8f;
    osc::sim::snap_structure_center(x, z, 1.0f, 1.0f);
    CHECK(x == 10.5f);
    CHECK(z == 20.5f);

    x = 10.3f; z = 20.8f;
    osc::sim::snap_structure_center(x, z, 2.0f, 4.0f);
    CHECK(x == 10.0f);
    CHECK(z == 21.0f);

    x = 10.9f; z = 20.1f;
    osc::sim::snap_structure_center(x, z, 3.0f, 2.0f);
    CHECK(x == 10.5f);
    CHECK(z == 20.0f);
}

TEST_CASE("A build drag lays its structure along the drag", "[placement]") {
    using osc::sim::structure_line_sites;
    using Sites = std::vector<std::pair<osc::f32, osc::f32>>;
    CHECK(structure_line_sites(10.3f, 20.7f, 10.3f, 20.7f, 1, 1, 1) == Sites{{10.5f, 20.5f}});
    CHECK(structure_line_sites(10.3f, 20.7f, 15.6f, 20.2f, 1, 1, 1) == Sites{{10.5f, 20.5f},
                                                                             {11.5f, 20.5f},
                                                                             {12.5f, 20.5f},
                                                                             {13.5f, 20.5f},
                                                                             {14.5f, 20.5f},
                                                                             {15.5f, 20.5f}});
    CHECK(structure_line_sites(0.5f, 0.5f, 6.5f, 0.5f, 1, 1, 2) ==
          Sites{{0.5f, 0.5f}, {2.5f, 0.5f}, {4.5f, 0.5f}, {6.5f, 0.5f}});
    CHECK(structure_line_sites(1, 1, 11, 1, 2, 2, 4) == Sites{{1, 1}, {5, 1}, {9, 1}});
    CHECK(structure_line_sites(0.5f, 0.5f, 4.5f, 2.5f, 1, 1, 1) ==
          Sites{{0.5f, 0.5f}, {1.5f, 0.5f}, {2.5f, 1.5f}, {3.5f, 2.5f}, {4.5f, 2.5f}});
    CHECK(structure_line_sites(0.5f, 4.5f, 0.5f, 0.5f, 1, 1, 2) ==
          Sites{{0.5f, 4.5f}, {0.5f, 2.5f}, {0.5f, 0.5f}});
}

TEST_CASE("placement: a blueprint's rules are read once per game", "[placement]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    int reads = 0;
    const auto read = [&] {
        ++reads;
        return rules_for("factory");
    };
    CHECK(sim.placement_rules("factory", read).size_x == rules_for("factory").size_x);
    CHECK(sim.placement_rules("factory", read).size_x == rules_for("factory").size_x);
    CHECK(reads == 1);
}

TEST_CASE("placement: pending orders are gathered only for a site the terrain allows",
          "[placement]") {
    // Walking every unit's queue is most of a query's cost; a site off the
    // map or on the wrong layer is refused before it.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_coast_world(sim);
    auto* engineer = spawn(sim, 0, 10.0f, 10.0f);
    order_build(engineer, "factory", 30.0f, 30.0f);

    std::vector<std::string> looked_up;
    StructurePlacement p(
        sim, 0,
        [&](const std::string& bp) {
            looked_up.push_back(bp);
            return rules_for(bp);
        },
        true);
    CHECK(looked_up.empty());
    CHECK_FALSE(p.can_build("pgen", 100.0f, 20.0f)); // at sea: the terrain refuses it
    CHECK(looked_up == std::vector<std::string>{"pgen"});
    CHECK_FALSE(p.can_build("pgen", 30.0f, 30.0f)); // on land, inside the queued factory
    CHECK(looked_up == std::vector<std::string>{"pgen", "factory"});
    CHECK(p.can_build("pgen", 42.0f, 30.0f));
    CHECK(looked_up.size() == 2); // gathered once
}

TEST_CASE("An extractor's cursor snaps to the nearest deposit within reach", "[placement]") {
    using osc::sim::PlacementRules;
    using osc::sim::ResourceDeposit;
    using Deposit = PlacementRules::Deposit;
    std::vector<ResourceDeposit> deposits;
    deposits.push_back({10.5f, 0, 20.5f, 1.0f, ResourceDeposit::Mass});
    deposits.push_back({13.5f, 0, 20.5f, 1.0f, ResourceDeposit::Hydrocarbon});
    deposits.push_back({30.5f, 0, 30.5f, 3.0f, ResourceDeposit::Hydrocarbon});
    deposits.push_back({16.5f, 0, 20.5f, 1.0f, ResourceDeposit::Mass});

    const auto at = osc::sim::deposit_snap(deposits, Deposit::Mass, 12.7f, 19.2f, 1, 1, 4);
    REQUIRE(at);
    CHECK(at->first == Catch::Approx(10.5f));
    CHECK(at->second == Catch::Approx(20.5f));

    const auto nearer = osc::sim::deposit_snap(deposits, Deposit::Mass, 14.6f, 20.5f, 1, 1, 4);
    REQUIRE(nearer);
    CHECK(nearer->first == Catch::Approx(16.5f));

    CHECK_FALSE(osc::sim::deposit_snap(deposits, Deposit::Mass, 10.5f, 26.5f, 1, 1, 4));
    CHECK_FALSE(osc::sim::deposit_snap(deposits, Deposit::None, 10.5f, 20.5f, 1, 1, 4));

    const auto hydro =
        osc::sim::deposit_snap(deposits, Deposit::Hydrocarbon, 32.2f, 29.1f, 3, 3, 4);
    REQUIRE(hydro);
    CHECK(hydro->first == Catch::Approx(30.5f));
    CHECK(hydro->second == Catch::Approx(30.5f));

    CHECK(osc::sim::extract_snap_radius(0.1f) == Catch::Approx(4.0f));
    CHECK(osc::sim::extract_snap_radius(0.01f) == Catch::Approx(0.9f));
    CHECK(osc::sim::extract_snap_radius(1.0f) == Catch::Approx(20.0f));
}

namespace {

/// 128x128 map of dry land at ~7.8, with a plateau ~2.3 higher for
/// 40 <= x < 60, and sea (water 5.0) beyond x = 96 at depth `sea_floor`.
void make_step_world(SimState& sim, osc::u16 sea_floor = 100) {
    std::vector<osc::u16> heights((kMapSize + 1) * (kMapSize + 1), 1000);
    for (osc::u32 z = 0; z <= kMapSize; ++z) {
        for (osc::u32 x = 40; x < 60; ++x) heights[z * (kMapSize + 1) + x] = 1300;
        for (osc::u32 x = 96; x <= kMapSize; ++x) heights[z * (kMapSize + 1) + x] = sea_floor;
    }
    osc::map::Heightmap hm(kMapSize, kMapSize, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 5.0f, true));
    sim.build_pathfinding_grid();
}

} // namespace

TEST_CASE("placement: a structure's skirt must be flat within MaxGroundVariation", "[placement]") {
    // Moho's OCCUPY_CheckAreaFlatness: every height point under the skirt
    // within MaxGroundVariation (default 1.0) of the others.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_step_world(sim);
    const auto rules = [](const std::string& bp) {
        PlacementRules r = rules_for(bp);
        if (bp == "wall") {
            r.size_x = r.size_z = 2.0f;
            r.max_ground_variation = 50.0f; // walls take any slope
        }
        return r;
    };
    StructurePlacement p(sim, 0, rules);
    CHECK(p.can_build("pgen", 20.0f, 20.0f));       // flat
    CHECK(p.can_build("pgen", 50.0f, 20.0f));       // on the plateau, flat
    CHECK_FALSE(p.can_build("pgen", 40.0f, 20.0f)); // across its 2.3 step
    CHECK(p.can_build("wall", 40.0f, 20.0f));
}

TEST_CASE("placement: a FlattenSkirt structure needs only its skirt's edge near its level",
          "[placement]") {
    // OCCUPY_CheckEdgeFlatness: the ring just outside the skirt, against the
    // ceiling of its lowest point, the level the ground is cut to.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    std::vector<osc::u16> heights((kMapSize + 1) * (kMapSize + 1), 1024); // 8.0
    // A 2.3 bump at (20, 20), inside a 4x4 skirt centred there
    heights[20 * (kMapSize + 1) + 20] = 1324;
    osc::map::Heightmap hm(kMapSize, kMapSize, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    sim.build_pathfinding_grid();
    const auto rules = [](const std::string& bp) {
        PlacementRules r;
        r.size_x = r.size_z = 4.0f;
        r.flatten_skirt = bp == "flattened";
        return r;
    };
    const osc::map::Terrain& t = *sim.terrain();
    CHECK(osc::sim::occupy_layers(t, rules("plain"), 20.0f, 20.0f) == 0);
    CHECK(osc::sim::occupy_layers(t, rules("flattened"), 20.0f, 20.0f) ==
          osc::sim::placement_layer::Land);
}

TEST_CASE("placement: a FlattenSkirt structure goes on a gentle slope", "[placement]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    std::vector<osc::u16> heights((kMapSize + 1) * (kMapSize + 1));
    for (osc::u32 z = 0; z <= kMapSize; ++z) {
        for (osc::u32 x = 0; x <= kMapSize; ++x) {
            const float h = 20.25f + 0.06f * (static_cast<float>(x) - 20.0f) -
                            0.06f * (static_cast<float>(z) - 20.0f);
            heights[z * (kMapSize + 1) + x] = static_cast<osc::u16>(std::lround(h * 128.0f));
        }
    }
    osc::map::Heightmap hm(kMapSize, kMapSize, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    PlacementRules r;
    r.size_x = r.size_z = 4.0f;
    r.flatten_skirt = true;
    CHECK(osc::sim::occupy_layers(*sim.terrain(), r, 20.0f, 20.0f) ==
          osc::sim::placement_layer::Land);
}

TEST_CASE("placement: a structure in the water needs MinWaterDepth over its skirt", "[placement]") {
    // Moho drops Water, Sub and Seabed unless the skirt's highest point is
    // MinWaterDepth under the surface; Land needs it all above the water.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_step_world(sim); // sea floor ~0.8: 4.2 deep
    const auto rules = [](const std::string& bp) {
        PlacementRules r = rules_for(bp);
        if (bp == "deepfactory") {
            r = rules_for("seafactory");
            r.min_water_depth = 5.0f;
        } else if (bp == "shallowfactory") {
            r = rules_for("seafactory");
            r.min_water_depth = 1.5f;
        }
        return r;
    };
    StructurePlacement p(sim, 0, rules);
    CHECK(p.can_build("shallowfactory", 110.0f, 20.0f));
    CHECK_FALSE(p.can_build("deepfactory", 110.0f, 20.0f));
    const osc::map::Terrain& t = *sim.terrain();
    // A land structure with a point of its skirt under the water: no land
    CHECK(osc::sim::occupy_layers(t, rules("pgen"), 96.0f, 20.0f) == 0);
}

TEST_CASE("placement: a structure built only under the surface goes in deep water", "[placement]") {
    // The Cybran HARMS: BuildOnLayerCaps LAYER_Sub alone, MinWaterDepth 2.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    make_step_world(sim);
    const auto rules = [](const std::string& bp) {
        PlacementRules r = rules_for(bp);
        if (bp == "harms") {
            r.size_x = r.size_z = 2.0f;
            r.skirt_x = r.skirt_z = 3.0f;
            r.on_land = false;
            r.on_sub = true;
            r.min_water_depth = 2.0f;
            r.flatten_skirt = true;
        }
        return r;
    };
    StructurePlacement p(sim, 0, rules);
    CHECK(p.can_build("harms", 110.0f, 20.0f));
    CHECK_FALSE(p.can_build("harms", 20.0f, 20.0f));

    LuaGuard g2;
    SimState shallow(g2.L, nullptr);
    make_step_world(shallow, 500); // sea floor ~3.9: 1.1 deep
    StructurePlacement q(shallow, 0, rules);
    CHECK_FALSE(q.can_build("harms", 110.0f, 20.0f));
}
