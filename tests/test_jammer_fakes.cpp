// A jammer's fake blips: when an army knows one fake (Moho's
// CAiReconDBImpl::UpdateBlip for a fake). Sight and omni are the intel
// tests' (jammer_blip_test); this is the playable area's edge.

#include <catch2/catch_test_macros.hpp>

#include "blueprints/footprint.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/manipulator.hpp"
#include "sim/saved_game.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

extern "C" {
#include <lua.h>
}

#include <memory>
#include <vector>

using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::Vector3;

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

} // namespace

TEST_CASE("A jammer's fake is known fake outside the playable area inset by the jammer's larger "
          "footprint side",
          "[jammer]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    constexpr osc::u32 kMap = 128;
    std::vector<osc::u16> heights(static_cast<size_t>(kMap + 1) * (kMap + 1), 1000);
    osc::map::Heightmap hm(kMap, kMap, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");
    sim.set_playable_rect(10, 10, 100, 100);
    Unit jammer;
    jammer.set_army(1);
    osc::blueprints::UnitFootprints f;
    f.main.size_x = 2;
    f.main.size_z = 1;
    jammer.set_footprints(f);
    // Inset 2 (its larger side) from each edge of (10, 10)-(100, 100)
    CHECK(sim.fake_known_now(jammer, Vector3{11.5f, 0, 50}, 0));
    CHECK_FALSE(sim.fake_known_now(jammer, Vector3{12.0f, 0, 50}, 0));
    CHECK_FALSE(sim.fake_known_now(jammer, Vector3{98.0f, 0, 97.5f}, 0));
    CHECK(sim.fake_known_now(jammer, Vector3{98.5f, 0, 50}, 0));
    CHECK(sim.fake_known_now(jammer, Vector3{50, 0, 9}, 0)); // off it
    // An army that may use the whole map: the map's own edges, inset alike
    sim.get_army(0)->set_use_whole_map(true);
    CHECK_FALSE(sim.fake_known_now(jammer, Vector3{11.5f, 0, 50}, 0));
    CHECK_FALSE(sim.fake_known_now(jammer, Vector3{126.0f, 0, 50}, 0));
    CHECK(sim.fake_known_now(jammer, Vector3{127.0f, 0, 50}, 0));
}

TEST_CASE("Jammer index, dirty blip refresh, gone recon cleanup, and inline PaintedIntel "
          "preserve parity across ticks and StateIO",
          "[jammer][intel]") {
    constexpr osc::u32 kMap = 128;
    auto init_sim = [](SimState& sim) {
        std::vector<osc::u16> heights(static_cast<size_t>(kMap + 1) * (kMap + 1), 1000);
        osc::map::Heightmap hm(kMap, kMap, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.entity_registry().init_spatial_grid(kMap, kMap);
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.add_army("ARMY_3", "ARMY_3");
        sim.set_fog_of_war("explored");
        sim.set_victory_condition("sandbox");
    };

    LuaGuard g;
    SimState sim(g.L, nullptr);
    init_sim(sim);

    // Army 0 radar tower covering the center of the map.
    auto radar = std::make_unique<Unit>();
    radar->set_army(0);
    radar->set_position({64.0f, 8.0f, 64.0f});
    radar->init_intel("Radar", 60.0f);
    radar->enable_intel("Radar");
    sim.entity_registry().register_entity(std::move(radar));

    // Create two jammers in scrambled army order (army 2 before army 1) to verify deterministic
    // (army, entity_id) draw ordering and jammer_units_ tracking.
    auto make_jammer = [&](osc::i32 army, Vector3 pos) {
        auto u = std::make_unique<Unit>();
        u->set_army(army);
        u->set_motion_type("RULEUMT_Land");
        u->set_blueprint_id("jammer_bp");
        u->set_position(pos);
        u->set_jammer(3, 5.0f, 15.0f);
        u->init_intel("Jammer", 20.0f);
        u->enable_intel("Jammer");
        const osc::sim::EntityId id = sim.entity_registry().register_entity(std::move(u));
        return static_cast<Unit*>(sim.entity_registry().find(id));
    };
    Unit* j2 = make_jammer(2, {70.0f, 8.0f, 64.0f});
    Unit* j1 = make_jammer(1, {58.0f, 8.0f, 64.0f});
    REQUIRE(sim.entity_registry().jammer_units().size() == 2);

    // Tick enough beats for army 0's recon pass to detect both jammers and spawn fake blips.
    for (int i = 0; i < 6; ++i) sim.tick();
    REQUIRE(sim.held_fakes(0).size() == 6);
    const osc::sim::BlipSnapshot* snap1 = sim.get_blip_snapshot(j1->entity_id(), 0);
    REQUIRE(snap1 != nullptr);
    CHECK(snap1->last_known_position.x == 58.0f);

    // Moving j1 marks it dirty for refresh_blips() and updates its blip position on the next tick.
    j1->set_position({59.5f, 8.0f, 64.0f});
    sim.tick();
    snap1 = sim.get_blip_snapshot(j1->entity_id(), 0);
    REQUIRE(snap1 != nullptr);
    CHECK(snap1->last_known_position.x == 59.5f);

    // StateIO round-trip preserves inline PaintedIntel, recon masks, blips, and jammer offsets.
    const osc::sim::SavedGame save = osc::sim::save_game(sim, "jammer-intel");
    REQUIRE_FALSE(save.snapshot.empty());
    LuaGuard g2;
    SimState restored(g2.L, nullptr);
    init_sim(restored);
    const std::string err = osc::sim::load_snapshot(restored, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    CHECK(restored.compute_sync_checksum() == sim.compute_sync_checksum());
    CHECK(restored.held_fakes(0).size() == 6);
    CHECK(restored.entity_registry().jammer_units().size() == 2);

    // Destroying both jammers cleans up gone recon entries and prunes stale jam_offsets_ even
    // when jammer_units() is empty.
    const osc::sim::EntityId id1 = j1->entity_id();
    const osc::sim::EntityId id2 = j2->entity_id();
    sim.entity_registry().destroy(*j1);
    sim.entity_registry().destroy(*j2);
    restored.entity_registry().destroy(*restored.entity_registry().find(id1));
    restored.entity_registry().destroy(*restored.entity_registry().find(id2));
    for (int i = 0; i < 6; ++i) {
        sim.tick();
        restored.tick();
    }
    CHECK(sim.entity_registry().jammer_units().empty());
    CHECK(sim.held_fakes(0).empty());
    CHECK(sim.get_blip_snapshot(id1, 0) == nullptr);
    CHECK(sim.get_blip_snapshot(id2, 0) == nullptr);
    CHECK(restored.held_fakes(0).empty());
    CHECK(restored.compute_sync_checksum() == sim.compute_sync_checksum());
}
