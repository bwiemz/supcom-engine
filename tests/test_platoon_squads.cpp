#include <catch2/catch_test_macros.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/platoon.hpp"
#include "sim/saved_game.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/state_io.hpp"
#include "sim/unit.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

using osc::sim::ArmyBrain;
using osc::sim::EntityId;
using osc::sim::Platoon;

TEST_CASE("Platoon squads: Moho's classes read in any case", "[sim][platoon]") {
    CHECK(Platoon::squad_class("Unassigned") == 0);
    CHECK(Platoon::squad_class("") == 0);
    CHECK(Platoon::squad_class("Attack") == 1);
    CHECK(Platoon::squad_class("artillery") == 2);
    CHECK(Platoon::squad_class("GUARD") == 3);
    CHECK(Platoon::squad_class("Support") == 4);
    CHECK(Platoon::squad_class("scout") == 5);
    CHECK(Platoon::squad_class("Scouts") == -1);
    CHECK(Platoon::squad_class("TransportPool") == -1);
}

TEST_CASE("Platoon squads: a unit is in its squad by class, else by name", "[sim][platoon]") {
    const auto eid = [](osc::u32 n) { return osc::sim::EntityId::of(n, 1); };
    Platoon p;
    p.add_unit(eid(1));
    p.set_unit_squad(eid(1), "Scout");
    p.add_unit(eid(2));
    p.set_unit_squad(eid(2), "MySquad");
    p.add_unit(eid(3)); // no squad: Unassigned

    CHECK(p.in_squad(eid(1), "scout"));
    CHECK(p.in_squad(eid(1), "SCOUT"));
    CHECK_FALSE(p.in_squad(eid(1), "Attack"));
    CHECK(p.in_squad(eid(2), "MySquad"));
    CHECK_FALSE(p.in_squad(eid(2), "mysquad"));
    CHECK_FALSE(p.in_squad(eid(2), "Unassigned"));
    CHECK(p.in_squad(eid(3), "unassigned"));
    CHECK_FALSE(p.in_squad(eid(3), "Scout"));
    CHECK(p.unit_squad_class(eid(1)) == 5);
    CHECK(p.unit_squad_class(eid(2)) == -1);
    CHECK(p.unit_squad_class(eid(3)) == 0);
}

TEST_CASE("Platoon FlatUnitSet, batch remove_units, and ArmyBrain O(1) ownership index keep exact "
          "unit order",
          "[sim][platoon]") {
    const auto eid = [](osc::u32 n) { return EntityId::of(n, 1); };
    ArmyBrain brain;
    Platoon* pool = brain.create_platoon("ArmyPool");
    pool->set_unique_name("ArmyPool");
    CHECK(brain.army_pool() == pool);
    CHECK(brain.find_platoon_by_name("armypool") == pool);

    // Populate 200 units (past FlatUnitSet activation threshold) and verify duplicate add is no-op.
    std::vector<EntityId> all_ids;
    all_ids.reserve(200);
    for (osc::u32 i = 1; i <= 200; ++i) {
        const EntityId id = eid(i);
        all_ids.push_back(id);
        pool->add_unit(id);
    }
    pool->add_unit(eid(42));
    REQUIRE(pool->unit_ids() == all_ids);
    for (EntityId id : all_ids) {
        REQUIRE(pool->has_unit(id));
        REQUIRE(brain.find_unit_platoon(id) == pool);
    }

    // FormPlatoon order: add to new platoon FIRST, then batch remove_units from pool.
    Platoon* strike = brain.create_platoon("Strike");
    strike->set_unique_name("StrikeOne");
    CHECK(brain.find_platoon_by_name("strikeone") == strike);
    std::vector<EntityId> batch;
    std::vector<EntityId> remaining;
    batch.reserve(40);
    remaining.reserve(160);
    for (osc::u32 i = 1; i <= 200; ++i) {
        const EntityId id = eid(i);
        if (i % 5 == 0) {
            strike->add_unit(id);
            strike->set_unit_squad(id, "Attack");
            batch.push_back(id);
        } else {
            remaining.push_back(id);
        }
    }
    pool->remove_units(batch);

    CHECK(pool->unit_ids() == remaining);
    CHECK(strike->unit_ids() == batch);
    for (EntityId id : batch) {
        CHECK_FALSE(pool->has_unit(id));
        CHECK(strike->has_unit(id));
        CHECK(strike->unit_squad_class(id) == 1);
        CHECK(brain.find_unit_platoon(id) == strike);
    }
    for (EntityId id : remaining) {
        CHECK(pool->has_unit(id));
        CHECK(brain.find_unit_platoon(id) == pool);
    }

    // Single remove_unit_from_other_platoons + re-add after tombstone + destroy_platoon cleanup.
    Platoon* guard = brain.create_platoon("Guard");
    brain.remove_unit_from_other_platoons(eid(10), guard);
    guard->add_unit(eid(10));
    CHECK_FALSE(strike->has_unit(eid(10)));
    CHECK(brain.find_unit_platoon(eid(10)) == guard);

    // Re-add a previously removed unit back to pool to exercise tombstone reclaim.
    pool->add_unit(eid(5));
    CHECK(pool->has_unit(eid(5)));
    CHECK(brain.find_unit_platoon(eid(5)) == pool);

    brain.destroy_platoon(strike);
    CHECK(brain.find_platoon_by_name("StrikeOne") == nullptr);
    CHECK(brain.find_unit_platoon(eid(5)) == pool);     // moved to pool before destroy -> intact
    CHECK(brain.find_unit_platoon(eid(10)) == guard);   // moved to guard before destroy -> intact
    CHECK(brain.find_unit_platoon(eid(15)) == nullptr); // still in strike -> cleared

    guard->clear_units();
    CHECK(guard->unit_ids().empty());
    CHECK(brain.find_unit_platoon(eid(10)) == nullptr);
    CHECK(brain.live_platoons().size() == 2); // pool and guard
}

TEST_CASE("FormPlatoon, CanFormPlatoon, clean_up_platoons, and snapshot load preserve exact order "
          "and rebuild indexes",
          "[sim][platoon][snapshot]") {
    const auto make_terrain = [] {
        std::vector<osc::u16> heights(65 * 65, 1280);
        osc::map::Heightmap hm(64, 64, 1.0f / 128.0f, std::move(heights));
        return std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false);
    };
    osc::sim::GameSetup game;
    game.scenario = "/maps/test/test_scenario.lua";
    game.seed = 23;

    const auto init_world = [&](osc::lua::LuaState& state, osc::blueprints::BlueprintStore& store,
                                osc::sim::SimState& sim) {
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        sim.set_terrain(make_terrain());
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_game_setup(game);
        sim.set_victory_condition("sandbox");
        lua_State* L = state.raw();
        REQUIRE(
            state
                .do_string("return {BlueprintId = 'tank', Categories = {'LAND', 'MOBILE'},"
                           " Defense = {MaxHealth = 100}, SizeX = 0.8, SizeY = 0.5, SizeZ = 0.8,"
                           " Footprint = {SizeX = 1, SizeZ = 1},"
                           " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 4}}")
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
        // Bind ARMY_1 brain table with moho.aibrain_methods metatable.
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, sim.get_army(0));
        lua_rawset(L, -3);
        lua_newtable(L);
        lua_pushstring(L, "__index");
        lua_getglobal(L, "moho");
        lua_pushstring(L, "aibrain_methods");
        lua_rawget(L, -2);
        lua_remove(L, -2);
        lua_rawset(L, -3);
        lua_setmetatable(L, -2);
        lua_pushvalue(L, -1);
        sim.get_army(0)->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        lua_setglobal(L, "brain");
        lua_settop(L, 0);
    };

    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};
    init_world(state, store, sim);
    sim.set_recording(true);

    // Create ArmyPool via Lua, spawn 30 tanks into it, test CanFormPlatoon + FormPlatoon.
    const auto ran = state.do_string(R"(
        pool = brain:MakePlatoon('ArmyPool', '')
        pool:UniquelyNamePlatoon('ArmyPool')
        for i = 1, 30 do
            CreateUnit('tank', 1, 10 + (i - 1) * 1.2, 10, 20)
        end
        cat_land = { __name = 'LAND' }
        tmpl = {'Strike', 'PlanA', {cat_land, 5, 10, 'Attack', 'AttackFormation'},
                                    {cat_land, 0, 8, 'Guard', 'None'}}
        can_form = pool:CanFormPlatoon(tmpl, 1)
        zero_only = {'Empty', '', {cat_land, 0, 5, 'Attack', 'None'}}
        can_zero = pool:CanFormPlatoon(zero_only, 1)
        assert(can_form == true)
        assert(can_zero == true)
        p = pool:FormPlatoon(tmpl, 1)
        p:DisbandOnIdle()
    )");
    INFO((ran.ok() ? std::string() : ran.error().message));
    REQUIRE(ran.ok());
    lua_settop(state.raw(), 0);

    ArmyBrain* army = sim.get_army(0);
    REQUIRE(army != nullptr);
    Platoon* pool = army->army_pool();
    REQUIRE(pool != nullptr);
    CHECK(pool->unit_ids().size() == 12); // 30 - 10 - 8
    REQUIRE(army->live_platoons().size() == 2);
    Platoon* formed = army->live_platoons()[1];
    CHECK(formed->unit_ids().size() == 18);
    for (size_t i = 0; i < formed->unit_ids().size(); ++i) {
        const EntityId id = formed->unit_ids()[i];
        CHECK(army->find_unit_platoon(id) == formed);
        CHECK(formed->unit_squad_class(id) == (i < 10 ? 1 : 3)); // 10 Attack, 8 Guard
    }
    for (EntityId id : pool->unit_ids()) {
        CHECK(army->find_unit_platoon(id) == pool);
    }

    // Snapshot save & load BEFORE clean_up_platoons disbands the idle platoon.
    const osc::sim::SavedGame save = osc::sim::save_game(sim, "platoons");
    REQUIRE_FALSE(save.snapshot.empty());

    osc::lua::LuaState state2;
    osc::blueprints::BlueprintStore store2{state2.raw()};
    osc::sim::SimState restored{state2.raw(), &store2};
    init_world(state2, store2, restored);
    const std::string err = osc::sim::load_snapshot(restored, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());

    ArmyBrain* army2 = restored.get_army(0);
    REQUIRE(army2 != nullptr);
    REQUIRE(army2->army_pool() != nullptr);
    CHECK(army2->army_pool()->unit_ids() == pool->unit_ids());
    REQUIRE(army2->live_platoons().size() == 2);
    Platoon* formed2 = army2->live_platoons()[1];
    CHECK(formed2->unit_ids() == formed->unit_ids());
    for (size_t i = 0; i < formed2->unit_ids().size(); ++i) {
        const EntityId id = formed2->unit_ids()[i];
        CHECK(army2->find_unit_platoon(id) == formed2);
        CHECK(formed2->unit_squad_class(id) == (i < 10 ? 1 : 3));
    }

    // Tick both sims: clean_up_platoons disbands the idle platoon and returns units to ArmyPool.
    sim.tick();
    restored.tick();
    CHECK(army->live_platoons().size() == 1);
    CHECK(army2->live_platoons().size() == 1);
    CHECK(army->army_pool()->unit_ids().size() == 30);
    CHECK(army2->army_pool()->unit_ids() == army->army_pool()->unit_ids());
    for (EntityId id : army2->army_pool()->unit_ids()) {
        CHECK(army2->find_unit_platoon(id) == army2->army_pool());
        CHECK(army2->army_pool()->unit_squad_class(id) == 0);
    }
    CHECK(restored.compute_sync_checksum() == sim.compute_sync_checksum());
}

TEST_CASE("ArmyBrain::UnitPlatoonIndex handles multi-platoon ownership identically to linear scan",
          "[sim][platoon][snapshot]") {
    const auto eid = [](osc::u32 n) { return EntityId::of(n, 1); };
    ArmyBrain brain;
    Platoon* pool = brain.create_platoon("ArmyPool");
    pool->set_unique_name("ArmyPool");
    Platoon* p1 = brain.create_platoon("Strike1");
    Platoon* p2 = brain.create_platoon("Strike2");
    Platoon* p3 = brain.create_platoon("Strike3");

    // Simulate Unit::finish_build adding unit 42 to ArmyPool after OnStopBeingBuilt
    // already assigned it to p1 (and also test 3-platoon membership with p2).
    p1->add_unit(eid(42));
    pool->add_unit(eid(42));
    CHECK(pool->has_unit(eid(42)));
    CHECK(p1->has_unit(eid(42)));
    // Creation-order scan finds lowest platoon_id() first (pool < p1).
    CHECK(brain.find_unit_platoon(eid(42)) == pool);

    p2->add_unit(eid(42));
    CHECK(brain.find_unit_platoon(eid(42)) == pool);

    // Removing p1 keeps pool as earliest live owner while p2 remains.
    p1->remove_unit(eid(42));
    CHECK(brain.find_unit_platoon(eid(42)) == pool);
    CHECK_FALSE(p1->has_unit(eid(42)));
    CHECK(p2->has_unit(eid(42)));

    // Re-add to p1, then destroy p2; demotes from 3 -> 2 -> 1 cleanly.
    p1->add_unit(eid(42));
    brain.destroy_platoon(p2);
    CHECK(brain.find_unit_platoon(eid(42)) == pool);
    p1->clear_units();
    CHECK(brain.find_unit_platoon(eid(42)) == pool);

    // Re-create multi-membership {pool, p1} and verify remove_unit_from_other_platoons
    // removes from BOTH pool and p1 while keeping p3 intact.
    p1->add_unit(eid(42));
    p3->add_unit(eid(42));
    brain.remove_unit_from_other_platoons(eid(42), p3);
    CHECK_FALSE(pool->has_unit(eid(42)));
    CHECK_FALSE(p1->has_unit(eid(42)));
    CHECK(p3->has_unit(eid(42)));
    CHECK(brain.find_unit_platoon(eid(42)) == p3);

    // Verify rebuild_platoon_indices() preserves multi-platoon ownership and ascending order.
    pool->add_unit(eid(77));
    p1->add_unit(eid(77));
    p3->add_unit(eid(77));
    brain.rebuild_platoon_indices();
    CHECK(brain.find_unit_platoon(eid(77)) == pool);
    brain.remove_unit_from_other_platoons(eid(77), nullptr);
    CHECK_FALSE(pool->has_unit(eid(77)));
    CHECK_FALSE(p1->has_unit(eid(77)));
    CHECK_FALSE(p3->has_unit(eid(77)));
    CHECK(brain.find_unit_platoon(eid(77)) == nullptr);
}

TEST_CASE("Platoon category queries and template formation accept EntityCategory userdata",
          "[sim][platoon][category]") {
    std::vector<osc::u16> heights(65 * 65, 1280);
    osc::map::Heightmap hm(64, 64, 1.0f / 128.0f, std::move(heights));
    auto terrain = std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false);

    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};
    osc::lua::register_moho_bindings(state, sim);
    osc::lua::register_sim_bindings(state, sim);
    sim.set_terrain(std::move(terrain));
    sim.add_army("ARMY_1", "ARMY_1");

    lua_State* L = state.raw();
    const char* bps[] = {
        "return {BlueprintId = 'mex1', Categories = {'STRUCTURE', 'MASSEXTRACTION', 'TECH1'},"
        " Defense = {MaxHealth = 100}, SizeX = 1, SizeY = 1, SizeZ = 1,"
        " Footprint = {SizeX = 1, SizeZ = 1}, Physics = {MotionType = 'RULEUMT_None'}}",
        "return {BlueprintId = 'fac1', Categories = {'STRUCTURE', 'FACTORY', 'LAND', 'TECH1'},"
        " Defense = {MaxHealth = 500}, SizeX = 2, SizeY = 1, SizeZ = 2,"
        " Footprint = {SizeX = 2, SizeZ = 2}, Physics = {MotionType = 'RULEUMT_None'}}",
    };
    for (const char* bp : bps) {
        REQUIRE(state.do_string(bp).ok());
        store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
        lua_pop(L, 1);
    }
    store.expose_to_lua(L);
    REQUIRE(state
                .do_string("Plain = setmetatable({}, {__index = moho.unit_methods})"
                           " Plain.__index = Plain")
                .ok());
    lua_pushstring(L, "__osc_unit_script_classes");
    lua_newtable(L);
    for (const char* id : {"mex1", "fac1"}) {
        lua_pushstring(L, id);
        lua_getglobal(L, "Plain");
        lua_rawset(L, -3);
    }
    lua_rawset(L, LUA_REGISTRYINDEX);

    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, sim.get_army(0));
    lua_rawset(L, -3);
    lua_newtable(L);
    lua_pushstring(L, "__index");
    lua_getglobal(L, "moho");
    lua_pushstring(L, "aibrain_methods");
    lua_rawget(L, -2);
    lua_remove(L, -2);
    lua_rawset(L, -3);
    lua_setmetatable(L, -2);
    lua_pushvalue(L, -1);
    sim.get_army(0)->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    lua_setglobal(L, "brain");
    lua_settop(L, 0);

    const auto ran = state.do_string(R"(
        pool = brain:MakePlatoon('ArmyPool', '')
        pool:UniquelyNamePlatoon('ArmyPool')
        CreateUnit('mex1', 1, 10, 10, 10)
        CreateUnit('mex1', 1, 50, 10, 50)
        CreateUnit('fac1', 1, 12, 10, 12)

        local mex_t1 = categories.MASSEXTRACTION * categories.TECH1
        local fac_t1 = categories.FACTORY * categories.LAND * categories.TECH1
        assert(type(mex_t1) == 'userdata', 'expected EntityCategory userdata')
        assert(pool:PlatoonCategoryCount(mex_t1) == 2)
        assert(pool:PlatoonCategoryCount(fac_t1) == 1)
        assert(pool:PlatoonCategoryCountAroundPosition(mex_t1, {10, 10, 10}, 10) == 1)
        assert(pool:PlatoonCategoryCountAroundPosition(mex_t1, {10, 10, 10}, 100) == 2)

        local mex_tmpl = {'T1MexUpgrade', 'UnitUpgradeAI', {mex_t1, 1, 1, 'support', 'none'}}
        local fac_tmpl = {'T1FacUpgrade', 'UnitUpgradeAI', {fac_t1, 1, 1, 'support', 'none'}}
        assert(pool:CanFormPlatoon(mex_tmpl, 1, {10, 10, 10}, 100) == true)
        assert(pool:CanFormPlatoon(fac_tmpl, 1, {10, 10, 10}, 100) == true)

        local p_mex = pool:FormPlatoon(mex_tmpl, 1, {10, 10, 10}, 100)
        assert(p_mex ~= nil and table.getn(p_mex:GetPlatoonUnits()) == 1)
        assert(pool:PlatoonCategoryCount(mex_t1) == 1)

        local p_fac = pool:FormPlatoon(fac_tmpl, 1, {10, 10, 10}, 100)
        assert(p_fac ~= nil and table.getn(p_fac:GetPlatoonUnits()) == 1)
        assert(pool:PlatoonCategoryCount(fac_t1) == 0)
        assert(pool:CanFormPlatoon(fac_tmpl, 1, {10, 10, 10}, 100) == false)
    )");
    INFO((ran.ok() ? std::string() : ran.error().message));
    REQUIRE(ran.ok());
}

TEST_CASE("Platoon prioritized targets, wrong-object handle checks, MATH_IRound, and STR_GetTokens",
          "[sim][platoon][lua]") {
    auto terrain = std::make_unique<osc::map::Terrain>(
        osc::map::Heightmap(128, 128, 1.0f, std::vector<osc::u16>(129 * 129, 0)), 0.0f, false);
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};
    osc::lua::register_moho_bindings(state, sim);
    osc::lua::register_sim_bindings(state, sim);
    sim.set_terrain(std::move(terrain));
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");
    sim.set_alliance(0, 1, osc::sim::Alliance::Enemy);
    sim.set_alliance(1, 0, osc::sim::Alliance::Enemy);
    sim.build_spatial_grid();

    lua_State* L = state.raw();
    const char* bps[] = {
        "return {BlueprintId = 'mex1', Categories = {'STRUCTURE', 'MASSEXTRACTION', 'TECH1'},"
        " Defense = {MaxHealth = 100}, SizeX = 1, SizeY = 1, SizeZ = 1,"
        " Footprint = {SizeX = 1, SizeZ = 1}, Physics = {MotionType = 'RULEUMT_None'}}",
        "return {BlueprintId = 'fac1', Categories = {'STRUCTURE', 'FACTORY', 'LAND', 'TECH1'},"
        " Defense = {MaxHealth = 500}, SizeX = 2, SizeY = 1, SizeZ = 2,"
        " Footprint = {SizeX = 2, SizeZ = 2}, Physics = {MotionType = 'RULEUMT_None'}}",
    };
    for (const char* bp : bps) {
        REQUIRE(state.do_string(bp).ok());
        store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
        lua_pop(L, 1);
    }
    store.expose_to_lua(L);
    REQUIRE(state
                .do_string("Plain = setmetatable({}, {__index = moho.unit_methods})"
                           " Plain.__index = Plain")
                .ok());
    lua_pushstring(L, "__osc_unit_script_classes");
    lua_newtable(L);
    for (const char* id : {"mex1", "fac1"}) {
        lua_pushstring(L, id);
        lua_getglobal(L, "Plain");
        lua_rawset(L, -3);
    }
    lua_rawset(L, LUA_REGISTRYINDEX);

    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, sim.get_army(0));
    lua_rawset(L, -3);
    lua_newtable(L);
    lua_pushstring(L, "__index");
    lua_getglobal(L, "moho");
    lua_pushstring(L, "aibrain_methods");
    lua_rawget(L, -2);
    lua_remove(L, -2);
    lua_rawset(L, -3);
    lua_setmetatable(L, -2);
    lua_pushvalue(L, -1);
    sim.get_army(0)->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    lua_setglobal(L, "brain");
    lua_settop(L, 0);

    const auto ran = state.do_string(R"(
        -- Banker's rounding parity in sim state
        assert(MATH_IRound(2.5) == 2, 'MATH_IRound(2.5) should be 2')
        assert(MATH_IRound(3.5) == 4, 'MATH_IRound(3.5) should be 4')
        -- Empty delimiter in STR_GetTokens terminates immediately
        local toks = STR_GetTokens('abc', '')
        assert(table.getn(toks) == 1 and toks[1] == 'abc')
        local empty_toks = STR_GetTokens('', '')
        assert(table.getn(empty_toks) == 0)

        -- SetPrioritizedTargetList + FindPrioritizedUnit prefers priority order over distance
        local p = brain:MakePlatoon('Strike', '')
        local close_mex = CreateUnit('mex1', 2, 15, 0, 10)
        local far_fac = CreateUnit('fac1', 2, 40, 0, 10)
        p:SetPrioritizedTargetList('Attack', {categories.FACTORY, categories.MASSEXTRACTION})
        local picked = p:FindPrioritizedUnit('Attack', 'Enemy', true, {10, 0, 10}, 100)
        assert(picked == far_fac, 'higher-priority FACTORY should beat closer MASSEXTRACTION')

        -- A priority list with no matches in range returns nil
        p:SetPrioritizedTargetList('Attack', {categories.AIR})
        assert(p:FindPrioritizedUnit('Attack', 'Enemy', true, {10, 0, 10}, 100) == nil)

        -- Wrong-object handles passed to weapon_methods / platoon_methods fail safely
        assert(moho.platoon_methods.GetPlatoonUnits(close_mex) ~= nil)
        assert(table.getn(moho.platoon_methods.GetPlatoonUnits(close_mex)) == 0)
        assert(moho.platoon_methods.GetBrain(close_mex) == nil)
        assert(moho.weapon_methods.GetBlueprint(close_mex) == nil)
        assert(moho.weapon_methods.GetBlueprint(p) == nil)
    )");
    INFO((ran.ok() ? std::string() : ran.error().message));
    REQUIRE(ran.ok());
    lua_settop(state.raw(), 0);

    // Verify v162 snapshot round-trips cleanly and older v161 state bytes are rejected explicitly.
    std::vector<osc::u8> old_state = osc::sim::save_sim_state(sim);
    REQUIRE(old_state.size() >= 12);
    const osc::u32 old_ver = 161;
    std::memcpy(old_state.data() + 8, &old_ver, sizeof(old_ver));

    const osc::sim::SavedGame save = osc::sim::save_game(sim, "v162");
    REQUIRE(save.snapshot.size() >= 16);

    osc::lua::LuaState state2;
    osc::blueprints::BlueprintStore store2{state2.raw()};
    osc::sim::SimState restored{state2.raw(), &store2};
    osc::lua::register_moho_bindings(state2, restored);
    osc::lua::register_sim_bindings(state2, restored);
    restored.set_terrain(std::make_unique<osc::map::Terrain>(
        osc::map::Heightmap(128, 128, 1.0f, std::vector<osc::u16>(129 * 129, 0)), 0.0f, false));
    restored.add_army("ARMY_1", "ARMY_1");
    restored.add_army("ARMY_2", "ARMY_2");
    for (const char* bp : bps) {
        REQUIRE(state2.do_string(bp).ok());
        store2.register_blueprint(state2.raw(), osc::blueprints::BlueprintType::Unit,
                                  lua_gettop(state2.raw()));
        lua_pop(state2.raw(), 1);
    }
    store2.expose_to_lua(state2.raw());
    lua_settop(state2.raw(), 0);
    CHECK_FALSE(osc::sim::load_sim_state(restored, old_state).empty());
    const std::string ok_err = osc::sim::load_snapshot(restored, save.snapshot);
    INFO(ok_err);
    CHECK(ok_err.empty());
}

TEST_CASE("Wave E: disbanded AI platoons are freed at end of tick and omitted from saves",
          "[platoon][sim]") {
    osc::lua::LuaState state;
    osc::sim::SimState sim{state.raw(), nullptr};
    osc::lua::register_moho_bindings(state, sim);
    osc::lua::register_sim_bindings(state, sim);
    auto& brain = sim.add_army("ARMY_1", "ARMY_1");

    lua_State* L = state.raw();
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, &brain);
    lua_rawset(L, -3);
    lua_newtable(L);
    lua_pushstring(L, "__index");
    lua_getglobal(L, "moho");
    lua_pushstring(L, "aibrain_methods");
    lua_rawget(L, -2);
    lua_remove(L, -2);
    lua_rawset(L, -3);
    lua_setmetatable(L, -2);
    lua_pushvalue(L, -1);
    brain.set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    lua_setglobal(L, "brain");
    lua_settop(L, 0);

    REQUIRE(state
                .do_string(R"(
                    pool = brain:MakePlatoon('ArmyPool', '')
                    pool:UniquelyNamePlatoon('ArmyPool')
                    disbanded = {}
                    for i = 1, 50 do
                        local p = brain:MakePlatoon('Temp_' .. i, '')
                        table.insert(disbanded, p)
                        brain:DisbandPlatoon(p)
                    end
                )")
                .ok());
    CHECK(brain.live_platoons().size() == 1);

    // End-of-tick GC frees all 50 disbanded platoons and clears their Lua handles.
    sim.tick();
    CHECK(brain.platoon_count() == 1);
    CHECK(brain.live_platoons().size() == 1);
    REQUIRE(state
                .do_string(R"(
                    for i = 1, 50 do
                        assert(not brain:PlatoonExists(disbanded[i]))
                    end
                    assert(brain:PlatoonExists(pool))
                )")
                .ok());
}

TEST_CASE("A platoon's target priorities are freed with it", "[platoon][sim]") {
    osc::lua::LuaState state;
    osc::sim::SimState sim{state.raw(), nullptr};
    osc::lua::register_moho_bindings(state, sim);
    osc::lua::register_sim_bindings(state, sim);
    auto& brain = sim.add_army("ARMY_1", "ARMY_1");

    lua_State* L = state.raw();
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, &brain);
    lua_rawset(L, -3);
    lua_newtable(L);
    lua_pushstring(L, "__index");
    lua_getglobal(L, "moho");
    lua_pushstring(L, "aibrain_methods");
    lua_rawget(L, -2);
    lua_remove(L, -2);
    lua_rawset(L, -3);
    lua_setmetatable(L, -2);
    lua_pushvalue(L, -1);
    brain.set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    lua_setglobal(L, "brain");
    lua_settop(L, 0);

    // One platoon disbands, one destroys itself; both had lists for two squads.
    // Weak keys: a list is counted only while something else holds it.
    REQUIRE(state
                .do_string(R"(
                    lists = setmetatable({}, {__mode = 'k'})
                    local function prioritise(p)
                        for _, squad in {'Attack', 'Artillery'} do
                            local list = {'ALLUNITS'}
                            lists[list] = true
                            p:SetPrioritizedTargetList(squad, list)
                        end
                    end
                    kept = brain:MakePlatoon('Kept', '')
                    kept:UniquelyNamePlatoon('Kept')
                    prioritise(kept)
                    local disbanded = brain:MakePlatoon('Disbanded', '')
                    prioritise(disbanded)
                    brain:DisbandPlatoon(disbanded)
                    local destroyed = brain:MakePlatoon('Destroyed', '')
                    prioritise(destroyed)
                    destroyed:Destroy()
                    function held()
                        collectgarbage()
                        local n = 0
                        for _ in lists do n = n + 1 end
                        return n
                    end
                    assert(held() == 6, 'before the tick: ' .. held())
                )")
                .ok());
    sim.tick();
    const auto after = state.do_string("assert(held() == 2, 'after the tick: ' .. held())");
    INFO((after.ok() ? std::string() : after.error().message));
    CHECK(after.ok());
}

namespace {

struct TankWorld {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    TankWorld() {
        lua_State* L = state.raw();
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        std::vector<osc::u16> heights(65 * 65, 1280);
        osc::map::Heightmap hm(64, 64, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_victory_condition("sandbox");
        REQUIRE(state
                    .do_string("return {BlueprintId = 'tank', Categories = {'LAND', 'MOBILE'},"
                               " Defense = {MaxHealth = 100}, SizeX = 0.8, SizeY = 0.5,"
                               " SizeZ = 0.8, Footprint = {SizeX = 1, SizeZ = 1},"
                               " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 4}}")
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
        for (int army = 0; army < 2; ++army) {
            lua_newtable(L);
            lua_pushstring(L, "_c_object");
            lua_pushlightuserdata(L, sim.get_army(army));
            lua_rawset(L, -3);
            lua_newtable(L);
            lua_pushstring(L, "__index");
            lua_getglobal(L, "moho");
            lua_pushstring(L, "aibrain_methods");
            lua_rawget(L, -2);
            lua_remove(L, -2);
            lua_rawset(L, -3);
            lua_setmetatable(L, -2);
            lua_pushvalue(L, -1);
            sim.get_army(army)->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
            lua_setglobal(L, army == 0 ? "brain" : "brain2");
        }
    }

    void run(const char* code) {
        const auto ran = state.do_string(code);
        INFO((ran.ok() ? std::string() : ran.error().message));
        REQUIRE(ran.ok());
    }
};

} // namespace

TEST_CASE("A freed unit leaves every platoon that holds it", "[sim][platoon]") {
    TankWorld w;
    w.run(R"(
        pool = brain:MakePlatoon('ArmyPool', '')
        pool:UniquelyNamePlatoon('ArmyPool')
        units = {}
        for i = 1, 40 do units[i] = CreateUnit('tank', 1, 4 + i, 10, 20) end
        borrowed = brain2:MakePlatoon('', '')
        borrowed:UniquelyNamePlatoon('Borrowed')
        brain2:AssignUnitsToPlatoon(borrowed, {units[2], units[3]}, 'Attack', 'AttackFormation')
        function listed(p)
            local ids = {}
            for _, u in ipairs(p:GetPlatoonUnits()) do table.insert(ids, moho.entity_methods.GetEntityId(u)) end
            return table.concat(ids, ',')
        end
    )");
    ArmyBrain& army = *w.sim.get_army(0);
    ArmyBrain& army2 = *w.sim.get_army(1);
    Platoon* pool = army.army_pool();
    Platoon* borrowed = army2.find_platoon_by_name("Borrowed");
    REQUIRE(pool != nullptr);
    REQUIRE(borrowed != nullptr);
    const std::vector<EntityId> made = pool->unit_ids();
    REQUIRE(made.size() == 40);
    for (const EntityId id : made) {
        pool->set_unit_squad(id, "Guard");
        pool->set_unit_formation(id, "GrowthFormation");
    }
    REQUIRE(borrowed->unit_ids() == std::vector<EntityId>{made[1], made[2]});

    const std::vector<std::vector<size_t>> deaths = {
        {0}, {1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 21, 23, 25, 27, 29, 31, 33, 35, 37, 39}};
    std::vector<EntityId> alive = made;
    for (const auto& batch : deaths) {
        std::vector<EntityId> dead;
        for (const size_t i : batch) {
            dead.push_back(made[i]);
            std::erase(alive, made[i]);
            const std::string destroy =
                "moho.entity_methods.Destroy(units[" + std::to_string(i + 1) + "])";
            w.run(destroy.c_str());
        }
        w.run("before, borrowed_before = listed(pool), listed(borrowed)");
        w.sim.tick();
        w.run("assert(listed(pool) == before, listed(pool))"
              "assert(listed(borrowed) == borrowed_before, listed(borrowed))");
        CHECK(pool->unit_ids() == alive);
        for (const EntityId id : dead) {
            CHECK_FALSE(pool->has_unit(id));
            CHECK_FALSE(borrowed->has_unit(id));
            CHECK(pool->get_unit_squad(id).empty());
            CHECK(pool->unit_formation(id).empty());
            CHECK(army.find_unit_platoon(id) == nullptr);
            CHECK(army2.find_unit_platoon(id) == nullptr);
        }
        for (const EntityId id : alive) {
            CHECK(pool->get_unit_squad(id) == "Guard");
            CHECK(army.find_unit_platoon(id) == pool);
        }
    }
    CHECK(borrowed->unit_ids() == std::vector<EntityId>{made[2]});
    CHECK(borrowed->get_unit_squad(made[2]) == "Attack");
}
