// Fog-of-war option tests: FogOfWar=none reveals the whole map.

#include <catch2/catch_test_macros.hpp>

#include "core/worker_pool.hpp"
#include "map/heightmap.hpp"
#include "map/intel_grid.hpp"
#include "map/terrain.hpp"
#include "sim/manipulator.hpp"
#include "sim/sim_state.hpp"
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
