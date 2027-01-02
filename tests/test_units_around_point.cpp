#include <catch2/catch_test_macros.hpp>

#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/manipulator.hpp"
#include "sim/shield.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <memory>
#include <string>
#include <utility>
#include <vector>

TEST_CASE("GetUnitsAroundPoint and GetNumUnitsAroundPoint find centres strictly within the radius, "
          "as the original game does",
          "[army][lua]") {
    // Retail FA's answers (tools/moho_probes, 2026-10-12) for a 2x2 power
    // generator, asked from points about its centre.
    struct Row {
        osc::f32 dx, dy, dz, r;
        bool found;
    };
    const std::vector<Row> rows = {
        {0.0f, 0.0f, 0.0f, 1.0f, true},  {0.99f, 0.0f, 0.0f, 1.0f, true},
        {1.0f, 0.0f, 0.0f, 1.0f, false}, {1.01f, 0.0f, 0.0f, 1.0f, false},
        {3.0f, 0.0f, 0.0f, 1.0f, false}, {1.99f, 0.0f, 0.0f, 2.0f, true},
        {2.0f, 0.0f, 0.0f, 2.0f, false}, {4.99f, 0.0f, 0.0f, 5.0f, true},
        {5.0f, 0.0f, 0.0f, 5.0f, false}, {0.0f, 0.0f, 0.0f, 0.0f, false},
        {3.0f, 0.0f, 0.0f, 0.0f, false}, {0.6f, 0.9f, 0.0f, 1.0f, true},
        {0.6f, 0.0f, 0.6f, 1.0f, true},  {0.75f, 0.0f, 0.75f, 1.0f, false},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION("offset " << row.dx << "," << row.dy << "," << row.dz << " r " << row.r) {
            osc::lua::LuaState lua;
            osc::sim::SimState sim(lua.raw(), nullptr);
            osc::lua::register_moho_bindings(lua, sim);
            sim.add_army("ARMY_1", "ARMY_1");
            lua_State* L = lua.raw();

            auto unit = std::make_unique<osc::sim::Unit>();
            unit->set_army(0);
            unit->add_category("LAND");
            unit->set_position({10.0f, 0.0f, 10.0f});
            osc::sim::CollisionShape box;
            box.type = osc::sim::CollisionShapeType::BOX;
            box.sx = 1.0f;
            box.sy = 0.5f;
            box.sz = 1.0f;
            unit->set_default_collision_shape(box);
            lua_newtable(L);
            lua_pushstring(L, "_c_object");
            lua_pushlightuserdata(L, unit.get());
            lua_rawset(L, -3);
            unit->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
            sim.entity_registry().register_entity(std::move(unit));

            lua_newtable(L);
            lua_pushstring(L, "_c_object");
            lua_pushlightuserdata(L, sim.get_army(0));
            lua_rawset(L, -3);
            lua_setglobal(L, "brain");
            for (const auto& [name, value] :
                 {std::pair{"r", row.r}, std::pair{"qx", 10.0f + row.dx}, std::pair{"qy", row.dy},
                  std::pair{"qz", 10.0f + row.dz}}) {
                lua_pushnumber(L, value);
                lua_setglobal(L, name);
            }

            const auto result = lua.do_string(R"(
                local land = {__name = 'LAND'}
                listed = table.getn(moho.aibrain_methods.GetUnitsAroundPoint(brain, land, {qx, qy, qz}, r))
                counted = moho.aibrain_methods.GetNumUnitsAroundPoint(brain, land, {qx, qy, qz}, r)
            )");
            INFO((result.ok() ? std::string() : result.error().message));
            REQUIRE(result.ok());
            lua_getglobal(L, "listed");
            CHECK(lua_tonumber(L, -1) == (row.found ? 1.0 : 0.0));
            lua_getglobal(L, "counted");
            CHECK(lua_tonumber(L, -1) == (row.found ? 1.0 : 0.0));
            lua_pop(L, 2);
        }
    }
}

TEST_CASE("GetUnitsAroundPoint and GetNumUnitsAroundPoint honor alliance masks, category "
          "filters, and ascending EntityId order on an initialized spatial grid",
          "[army][lua]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_sim_bindings(lua, sim);

    std::vector<osc::u16> heights(129 * 129, 1000);
    osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    sim.entity_registry().init_spatial_grid(128, 128);
    sim.add_army("ARMY_1", "ARMY_1"); // 0: self
    sim.add_army("ARMY_2", "ARMY_2"); // 1: ally
    sim.add_army("ARMY_3", "ARMY_3"); // 2: enemy
    sim.add_army("ARMY_4", "ARMY_4"); // 3: neutral
    sim.set_alliance(0, 1, osc::sim::Alliance::Ally);
    sim.set_alliance(0, 2, osc::sim::Alliance::Enemy);
    sim.set_alliance(0, 3, osc::sim::Alliance::Neutral);
    sim.set_fog_of_war("explored");
    sim.set_victory_condition("sandbox");

    lua_State* L = lua.raw();
    auto spawn = [&](osc::i32 army, osc::f32 x, osc::f32 z, const char* cat, bool vision = false) {
        auto u = std::make_unique<osc::sim::Unit>();
        u->set_army(army);
        u->add_category(cat);
        u->add_category("VISIBLETORECON");
        u->set_position({x, 0.0f, z});
        if (vision) {
            u->init_intel("Vision", 30.0f);
            u->enable_intel("Vision");
        }
        auto* raw = u.get();
        const osc::sim::EntityId id = sim.entity_registry().register_entity(std::move(u));
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, raw);
        lua_rawset(L, -3);
        lua_pushstring(L, "_tag_id");
        lua_pushnumber(L, static_cast<double>(id.moho()));
        lua_rawset(L, -3);
        raw->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        return id;
    };

    // Spawn in reverse army order so EntityId ordering must be canonicalized after spatial gather.
    const auto neutral_in = spawn(3, 52.0f, 50.0f, "LAND");
    const auto enemy_in = spawn(2, 51.0f, 50.0f, "LAND");
    const auto ally_in = spawn(1, 53.0f, 50.0f, "LAND");
    const auto self_in = spawn(0, 50.5f, 50.0f, "LAND", true);
    (void)spawn(2, 55.0f, 50.0f, "LAND"); // exact boundary dx=5.0 -> excluded (< r)
    (void)spawn(2, 51.0f, 50.0f, "AIR");  // wrong category
    // Populate intel and recon blips for all armies.
    for (int t = 0; t < 15; ++t) sim.tick();

    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, sim.get_army(0));
    lua_rawset(L, -3);
    lua_setglobal(L, "brain");

    const auto res = lua.do_string(R"(
        local pos = {50, 0, 50}
        local land = categories.LAND
        all_u = moho.aibrain_methods.GetUnitsAroundPoint(brain, land, pos, 5)
        all_n = moho.aibrain_methods.GetNumUnitsAroundPoint(brain, land, pos, 5)
        ally_u = moho.aibrain_methods.GetUnitsAroundPoint(brain, land, pos, 5, 'Ally')
        ally_n = moho.aibrain_methods.GetNumUnitsAroundPoint(brain, land, pos, 5, 'Ally')
        enemy_u = moho.aibrain_methods.GetUnitsAroundPoint(brain, land, pos, 5, 'Enemy')
        enemy_n = moho.aibrain_methods.GetNumUnitsAroundPoint(brain, land, pos, 5, 'Enemy')
        neutral_u = moho.aibrain_methods.GetUnitsAroundPoint(brain, land, pos, 5, 'Neutral')
        neutral_n = moho.aibrain_methods.GetNumUnitsAroundPoint(brain, land, pos, 5, 'Neutral')

        -- Also verify AssignUnitsToPlatoon with hoisted check_brain
        local p = moho.aibrain_methods.MakePlatoon(brain, 'test_p', '')
        moho.aibrain_methods.AssignUnitsToPlatoon(brain, p, ally_u, 'Attack', 'NoFormation')
        platoon_n = table.getn(moho.platoon_methods.GetPlatoonUnits(p))
    )");
    INFO((res.ok() ? std::string() : res.error().message));
    REQUIRE(res.ok());

    auto check_count = [&](const char* tbl, const char* num, int expected) {
        lua_getglobal(L, tbl);
        REQUIRE(luaL_getn(L, -1) == expected);
        lua_getglobal(L, num);
        CHECK(static_cast<int>(lua_tonumber(L, -1)) == expected);
        lua_pop(L, 2);
    };
    check_count("all_u", "all_n", 4);
    check_count("ally_u", "ally_n", 2);
    check_count("enemy_u", "enemy_n", 1);
    check_count("neutral_u", "neutral_n", 1);

    // Check ascending Moho EntityId order: self (army 0) < ally (army 1) < enemy (2) < neutral (3).
    std::vector<osc::u32> got_ids;
    lua_getglobal(L, "all_u");
    for (int i = 1; i <= 4; ++i) {
        lua_rawgeti(L, -1, i);
        lua_pushstring(L, "_tag_id");
        lua_rawget(L, -2);
        got_ids.push_back(static_cast<osc::u32>(lua_tonumber(L, -1)));
        lua_pop(L, 2);
    }
    lua_pop(L, 1);
    CHECK(got_ids == std::vector<osc::u32>{self_in.moho(), ally_in.moho(), enemy_in.moho(),
                                           neutral_in.moho()});

    lua_getglobal(L, "platoon_n");
    CHECK(static_cast<int>(lua_tonumber(L, -1)) == 2);
    lua_pop(L, 1);
}
