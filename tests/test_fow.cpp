// Fog-of-war option tests: FogOfWar=none reveals the whole map.

#include <catch2/catch_test_macros.hpp>

#include "core/worker_pool.hpp"
#include "map/heightmap.hpp"
#include "map/intel_grid.hpp"
#include "map/terrain.hpp"
#include "sim/bone_data.hpp"
#include "sim/flight_math.hpp"
#include "sim/manipulator.hpp"
#include "sim/prop.hpp"
#include "sim/shield.hpp"
#include "sim/sim_state.hpp"
#include "sim/state_io.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <memory>
#include <string>
#include <tuple>
#include <vector>

using osc::map::IntelGrids;
using osc::map::IntelLayer;
using osc::sim::FogMode;

TEST_CASE("parse_fog_mode maps FA keys", "[fow]") {
    CHECK(osc::sim::parse_fog_mode("explored") == FogMode::Explored);
    CHECK(osc::sim::parse_fog_mode("none") == FogMode::None);
    CHECK(osc::sim::parse_fog_mode("NONE") == FogMode::None);
    CHECK(osc::sim::parse_fog_mode("something") == FogMode::Explored);
}

TEST_CASE("Without fog of war an army keeps no sight grids, as Moho's", "[fow]") {
    const IntelGrids fogged(256, 256, 2, true);
    CHECK(fogged.grid(0, IntelLayer::Vision).width() == 128);
    CHECK(fogged.grid(1, IntelLayer::Water).width() == 64);
    const IntelGrids clear(256, 256, 2, false);
    CHECK(clear.grid(0, IntelLayer::Vision).empty());
    CHECK(clear.grid(1, IntelLayer::Water).empty());
    // Radar, sonar, omni and the counter grids still are
    CHECK(clear.grid(0, IntelLayer::Radar).width() == 64);
    CHECK(clear.grid(1, IntelLayer::VisionCounter).width() == 64);
}

TEST_CASE("SimState defaults to explored fog and honors FogOfWar=none", "[fow]") {
    osc::sim::SimState sim(nullptr, nullptr);
    CHECK(sim.fog_mode() == FogMode::Explored);
    sim.set_fog_of_war("none");
    CHECK(sim.fog_mode() == FogMode::None);
    sim.set_fog_of_war("explored");
    CHECK(sim.fog_mode() == FogMode::Explored);
}

TEST_CASE("Parallel recon_detect in recon_tick matches serial bit-for-bit including callback "
          "mutation fallback",
          "[fow][pool]") {
    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;

    struct LuaGuard {
        lua_State* L = lua_open();
        ~LuaGuard() { lua_close(L); }
    };

    struct CallbackState {
        osc::sim::Unit* cloak_target = nullptr;
        osc::sim::Unit* warp_target = nullptr;
        int calls = 0;
    };

    const auto run_sim = [](bool parallel) {
        osc::WorkerPool::instance().set_enabled(parallel);
        LuaGuard g;
        osc::sim::SimState sim(g.L, nullptr);
        std::vector<osc::u16> heights(257 * 257, 1000);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("explored");
        sim.set_victory_condition("sandbox");
        sim.build_intel_grids();

        // Army 0 scouts covering part of the map with vision, radar, and omni.
        std::vector<osc::sim::Unit*> all_units;
        for (int i = 0; i < 40; ++i) {
            const int row = i / 8;
            auto u = std::make_unique<osc::sim::Unit>();
            u->set_army(0);
            u->set_position({24.0f + static_cast<osc::f32>(i % 8) * 24.0f, 8.3f,
                             24.0f + static_cast<osc::f32>(row) * 32.0f});
            u->set_intel_radius("Vision", 20.0f);
            u->enable_intel("Vision");
            if (i % 4 == 0) {
                u->set_intel_radius("Radar", 45.0f);
                u->enable_intel("Radar");
            }
            if (i == 0) {
                u->set_intel_radius("Omni", 30.0f);
                u->enable_intel("Omni");
            }
            all_units.push_back(u.get());
            sim.entity_registry().register_entity(std::move(u));
        }

        // 300 army 1 units (> kReconParallelThreshold = 256) with mixed stealth/cloak/layers.
        std::vector<osc::sim::Unit*> enemies;
        for (int i = 0; i < 300; ++i) {
            const int row = i / 20;
            auto u = std::make_unique<osc::sim::Unit>();
            u->set_army(1);
            u->set_position({16.0f + static_cast<osc::f32>(i % 20) * 11.0f, 8.3f,
                             16.0f + static_cast<osc::f32>(row) * 14.0f});
            if (i % 7 == 0) u->set_cloaked(true);
            if (i % 5 == 0) u->set_radar_stealth(true);
            if (i % 9 == 0) u->set_layer("Water");
            enemies.push_back(u.get());
            all_units.push_back(u.get());
            sim.entity_registry().register_entity(std::move(u));
        }

        // Attach an OnIntelChange Lua callback on army 0's brain that mutates later enemies'
        // cloak and position mid-recon_tick once a blip flips.
        CallbackState cb{enemies[200], enemies[205], 0};
        lua_pushlightuserdata(g.L, &cb);
        lua_pushcclosure(
            g.L,
            [](lua_State* L) -> int {
                auto* s = static_cast<CallbackState*>(lua_touserdata(L, lua_upvalueindex(1)));
                ++s->calls;
                if (s->calls == 1) {
                    if (s->cloak_target) s->cloak_target->set_cloaked(true);
                    if (s->warp_target) s->warp_target->set_position({250.0f, 8.3f, 250.0f});
                }
                return 0;
            },
            1);
        lua_newtable(g.L);
        lua_pushstring(g.L, "OnIntelChange");
        lua_pushvalue(g.L, -3);
        lua_rawset(g.L, -3);
        const int brain_ref = luaL_ref(g.L, LUA_REGISTRYINDEX);
        lua_pop(g.L, 1);
        sim.get_army(0)->set_lua_table_ref(brain_ref);

        sim.entity_registry().advance_coords();
        std::vector<osc::u32> checksums;
        for (int t = 0; t < 8; ++t) {
            // Move one enemy out of vision on tick 3 so held-blip OnIntelChange fires mid-loop.
            if (t == 3) {
                enemies[0]->set_position({250.0f, 8.3f, 250.0f});
                sim.entity_registry().advance_coords();
            }
            sim.tick();
            checksums.push_back(sim.beat_checksum().total());
        }

        std::vector<osc::u8> vis_bits;
        vis_bits.reserve(all_units.size());
        for (const osc::sim::Unit* u : all_units) {
            const auto f = sim.recon_flags(u->entity_id(), 0);
            const osc::u8 bits = static_cast<osc::u8>((f.vision ? 1 : 0) | (f.radar ? 2 : 0) |
                                                      (f.sonar ? 4 : 0) | (f.omni ? 8 : 0));
            vis_bits.push_back(bits);
        }
        return std::tuple{cb.calls, std::move(checksums), std::move(vis_bits)};
    };

    const auto [serial_calls, serial_csums, serial_vis] = run_sim(false);
    const auto [par_calls, par_csums, par_vis] = run_sim(true);
    CHECK(serial_calls > 0);
    CHECK(par_calls == serial_calls);
    CHECK(par_csums == serial_csums);
    CHECK(par_vis == serial_vis);
}

TEST_CASE("S5 inline recon_vis, blip_slot, painted_enabled_mask, and StateIO round-trip parity",
          "[fow][pool][wave6]") {
    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;
    osc::WorkerPool::instance().set_enabled(true);

    struct LuaGuard {
        lua_State* L = lua_open();
        ~LuaGuard() { lua_close(L); }
    };

    const auto setup_sim = [](osc::sim::SimState& sim, bool force_serial) {
        sim.set_force_serial_recon(force_serial);
        std::vector<osc::u16> heights(257 * 257, 1000);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("explored");
        sim.set_victory_condition("sandbox");
        sim.build_intel_grids();
    };

    const auto run_sim = [&](bool force_serial) {
        LuaGuard g;
        osc::sim::SimState sim(g.L, nullptr);
        setup_sim(sim, force_serial);

        std::vector<osc::sim::EntityId> scouts;
        for (int i = 0; i < 24; ++i) {
            const int row = i / 6;
            auto u = std::make_unique<osc::sim::Unit>();
            u->set_army(0);
            u->set_position({30.0f + static_cast<osc::f32>(i % 6) * 30.0f, 8.3f,
                             30.0f + static_cast<osc::f32>(row) * 40.0f});
            u->set_intel_radius("Vision", 24.0f);
            u->enable_intel("Vision");
            if (i % 3 == 0) {
                u->set_intel_radius("Radar", 50.0f);
                u->enable_intel("Radar");
            }
            scouts.push_back(sim.entity_registry().register_entity(std::move(u)));
        }
        std::vector<osc::sim::EntityId> enemies;
        for (int i = 0; i < 280; ++i) {
            const int row = i / 20;
            auto u = std::make_unique<osc::sim::Unit>();
            u->set_army(1);
            u->set_position({20.0f + static_cast<osc::f32>(i % 20) * 10.0f, 8.3f,
                             20.0f + static_cast<osc::f32>(row) * 14.0f});
            enemies.push_back(sim.entity_registry().register_entity(std::move(u)));
        }

        sim.entity_registry().advance_coords();
        for (int t = 0; t < 4; ++t) {
            // Move scouts so sync_intel exercises the moving-unit painted_enabled_mask fast path.
            for (const auto id : scouts) {
                if (auto* e = sim.entity_registry().find(id)) {
                    auto p = e->pending_position();
                    p.x += 1.5f;
                    e->set_position(p);
                }
            }
            sim.entity_registry().advance_coords();
            sim.tick();
        }

        // Verify inline recon_vis_bits and blip_slot match canonical SimState queries.
        int with_blip_slot = 0;
        for (const auto id : enemies) {
            auto* e = sim.entity_registry().find(id);
            REQUIRE(e != nullptr);
            const auto& u = static_cast<const osc::sim::Unit&>(*e);
            const auto flags = sim.recon_flags(id, 0);
            const osc::u8 expected =
                static_cast<osc::u8>((flags.vision ? 1 : 0) | (flags.radar ? 2 : 0) |
                                     (flags.sonar ? 4 : 0) | (flags.omni ? 8 : 0));
            CHECK(u.recon_vis_bits(0) == expected);
            if (const auto* snap = sim.get_blip_snapshot(id, 0)) {
                REQUIRE(e->blip_slot() != nullptr);
                CHECK(e->blip_slot()[0].entity_army == snap->entity_army);
                ++with_blip_slot;
            }
        }
        CHECK(with_blip_slot > 0);

        // Save/load round-trip via StateIO: verify transient recon_vis_ and blip_slot_ restore.
        const auto bytes = osc::sim::save_sim_state(sim);
        LuaGuard g2;
        osc::sim::SimState loaded(g2.L, nullptr);
        setup_sim(loaded, force_serial);
        REQUIRE(osc::sim::load_sim_state(loaded, bytes).empty());

        for (int t = 0; t < 4; ++t) {
            sim.tick();
            loaded.tick();
        }
        CHECK(loaded.beat_checksum().total() == sim.beat_checksum().total());
        return sim.beat_checksum().total();
    };

    const osc::u32 serial_csum = run_sim(true);
    const osc::u32 par_csum = run_sim(false);
    CHECK(par_csum == serial_csum);
}

TEST_CASE("S2a lazy update_pose and S7 shield_entities and Prop fall_settled parity",
          "[fow][pose][wave6]") {
    // S2a: Weaponless unit with a RotateManipulator on a non-target bone defers update_pose()
    // during tick_manipulators(), leaves unaffected target bones read-only without materializing,
    // and materializes identically on ensure_pose() / has_animated_pose() / bone_world_position().
    osc::sim::BoneData bd;
    bd.bones.resize(3);
    bd.bones[0].name = "root";
    bd.bones[0].parent_index = -1;
    bd.bones[1].name = "target_hull";
    bd.bones[1].parent_index = 0;
    bd.bones[1].local_position = {1.0f, 2.0f, 0.0f};
    bd.bones[1].world_position = {1.0f, 2.0f, 0.0f};
    bd.bones[2].name = "spinner";
    bd.bones[2].parent_index = 0;
    bd.bones[2].local_position = {0.0f, 3.0f, 0.0f};
    bd.bones[2].world_position = {0.0f, 3.0f, 0.0f};
    bd.target_bones = {1};

    osc::sim::Unit u;
    u.set_position({10.0f, 0.0f, 20.0f});
    u.advance_coords();
    u.set_bone_data(&bd);
    auto rot = std::make_unique<osc::sim::RotateManipulator>();
    rot->set_bone_index(2);
    rot->set_axis('y');
    rot->set_speed(90.0f);
    rot->set_target_speed(90.0f);
    u.add_manipulator(std::move(rot));
    u.tick_manipulators(0.1f, nullptr);
    // Unaffected target bone reads directly without materializing pose_.
    const auto tp = u.bone_world_position(1);
    CHECK(tp.x == 11.0f);
    CHECK(tp.y == 2.0f);
    CHECK(tp.z == 20.0f);
    // Asking has_animated_pose() / ensure_pose() materializes the deferred spinner rotation.
    CHECK(u.has_animated_pose());
    const auto sp_pose = u.bone_pose(2);
    CHECK(sp_pose.rotation.y != 0.0f);

    // S7a: SimState::shield_entities() stays sorted in ascending EntityId order across lifecycle.
    osc::sim::SimState sim(nullptr, nullptr);
    auto s1 = std::make_unique<osc::sim::Shield>();
    auto s2 = std::make_unique<osc::sim::Shield>();
    auto s3 = std::make_unique<osc::sim::Shield>();
    const auto id1 = sim.entity_registry().register_entity(std::move(s1));
    const auto id2 = sim.entity_registry().register_entity(std::move(s2));
    const auto id3 = sim.entity_registry().register_entity(std::move(s3));
    REQUIRE(sim.shield_entities().size() == 3);
    CHECK(sim.shield_entities()[0]->entity_id() == id1);
    CHECK(sim.shield_entities()[1]->entity_id() == id2);
    CHECK(sim.shield_entities()[2]->entity_id() == id3);
    sim.entity_registry().destroy(*sim.entity_registry().find(id2));
    REQUIRE(sim.shield_entities().size() == 2);
    CHECK(sim.shield_entities()[0]->entity_id() == id1);
    CHECK(sim.shield_entities()[1]->entity_id() == id3);

    // S7b: Prop::fall_settled_ fixed-point matches quat_normalized_moho bit-for-bit and resets on
    // whack.
    osc::sim::Prop prop;
    prop.set_position({10.0f, 0.0f, 10.0f});
    prop.advance_coords();
    prop.fall_down(1.0f);
    for (int t = 0; t < 200; ++t) {
        prop.step_fall(nullptr);
        prop.advance_coords();
    }
    const auto settled_q = prop.orientation();
    const auto expected_q = osc::sim::quat_normalized_moho(settled_q);
    CHECK(settled_q.x == expected_q.x);
    CHECK(settled_q.y == expected_q.y);
    CHECK(settled_q.z == expected_q.z);
    CHECK(settled_q.w == expected_q.w);
    prop.whack(0.0f, 1.0f, 5.0f, false);
    prop.step_fall(nullptr);
    CHECK(prop.has_motor());
}
