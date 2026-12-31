#include <catch2/catch_test_macros.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "lua/sim_sync.hpp"
#include "lua/user_bindings.hpp"
#include "renderer/input_handler.hpp"
#include "renderer/recon_view.hpp"
#include "sim/manipulator.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/world_snapshot.hpp"

extern "C" {
#include <lua.h>
}

#include <memory>
#include <string>
#include <utility>

namespace {

struct KillWorld {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    KillWorld() {
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        lua_State* L = state.raw();
        for (const char* bp : {
                 "{BlueprintId = 'tank', Categories = {'LAND'}, Defense = {MaxHealth = 100},"
                 " Economy = {BuildCostMass = 56},"
                 " Veteran = {Level1 = 3, Level2 = 6, Level3 = 9, Level4 = 12, Level5 = 15}}",
                 "{BlueprintId = 'scripted', Categories = {'LAND'}, Defense = {MaxHealth = 100},"
                 " Economy = {BuildCostMass = 56}}",
                 "{BlueprintId = 'wall', Categories = {'BENIGN'}, Defense = {MaxHealth = 100},"
                 " Economy = {BuildCostMass = 56}}",
                 "{BlueprintId = 'plane', Categories = {'AIR'}, Defense = {MaxHealth = 100},"
                 " Physics = {FuelUseTime = 100}}",
             }) {
            REQUIRE(state.do_string(std::string("return ") + bp).ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        }
        store.expose_to_lua(L);
        REQUIRE(state
                    .do_string(R"(
            Plain = setmetatable({}, {__index = moho.unit_methods})
            Plain.__index = Plain
            Scripted = setmetatable({
                OnKilled = function(self, instigator)
                    seen_kills = instigator:GetStat('KILLS', 0).Value
                    moho.entity_methods.Destroy(self)
                end,
            }, {__index = moho.unit_methods})
            Scripted.__index = Scripted
        )")
                    .ok());
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        for (const auto& [id, cls] :
             {std::pair{"tank", "Plain"}, std::pair{"wall", "Plain"}, std::pair{"plane", "Plain"},
              std::pair{"scripted", "Scripted"}}) {
            lua_pushstring(L, id);
            lua_getglobal(L, cls);
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
    }

    bool check(const char* code) {
        auto r = state.do_string(code);
        UNSCOPED_INFO((r.ok() ? std::string() : r.error().message));
        return r.ok();
    }

    osc::sim::Unit* unit(const char* global) {
        lua_State* L = state.raw();
        lua_getglobal(L, global);
        lua_pushstring(L, "_c_object");
        lua_rawget(L, -2);
        auto* u = static_cast<osc::sim::Unit*>(lua_touserdata(L, -1));
        lua_pop(L, 2);
        return u;
    }
};

} // namespace

TEST_CASE("Kill counts an enemy in the instigator's KILLS after its OnKilled", "[veterancy]") {
    KillWorld w;
    CHECK(w.check(R"(
        killer = CreateUnit('tank', 1, 0, 0, 0)
        local victim = CreateUnit('scripted', 2, 5, 0, 0)
        Damage(killer, victim, 10, 'Normal')
        victim:Kill(killer, 'Normal', 0)
        assert(killer:GetVeterancyLevel() == 0, 'level ' .. killer:GetVeterancyLevel())
        assert(seen_kills == 0, 'OnKilled saw ' .. tostring(seen_kills))
        assert(killer:GetStat('KILLS', 0).Value == 1, 'kills ' .. killer:GetStat('KILLS', 0).Value)
        CreateUnit('tank', 2, 5, 0, 0):Kill(killer)
        assert(killer:GetStat('KILLS', 0).Value == 2, 'kills ' .. killer:GetStat('KILLS', 0).Value)
    )"));
}

TEST_CASE("Kill does not count a BENIGN, friendly or unfinished unit, or no instigator",
          "[veterancy]") {
    KillWorld w;
    REQUIRE(w.check(R"(
        killer = CreateUnit('tank', 1, 0, 0, 0)
        unfinished = CreateUnit('tank', 2, 5, 0, 0)
    )"));
    w.unit("unfinished")->set_is_being_built(true);
    CHECK(w.check(R"(
        unfinished:Kill(killer)
        local wall = CreateUnit('wall', 2, 5, 0, 0)
        Damage(killer, wall, 10, 'Normal')
        wall:Kill(killer)
        CreateUnit('tank', 1, 5, 0, 0):Kill(killer)
        CreateUnit('tank', 2, 5, 0, 0):Kill()
        assert(killer:GetStat('KILLS', 0).Value == 0, 'kills ' .. killer:GetStat('KILLS', 0).Value)
        assert(killer:GetVeterancyLevel() == 0, 'level ' .. killer:GetVeterancyLevel())
    )"));
}

TEST_CASE("GetRolloverInfo reports the unit's KILLS", "[veterancy][ui]") {
    KillWorld w;
    osc::lua::register_user_bindings(w.state);
    osc::renderer::InputHandler input;
    lua_State* L = w.state.raw();
    lua_pushstring(L, "__osc_input_handler");
    lua_pushlightuserdata(L, &input);
    lua_rawset(L, LUA_REGISTRYINDEX);
    REQUIRE(w.check("killer = CreateUnit('tank', 1, 0, 0, 0) killer:SetStat('KILLS', 4)"));
    input.set_selected({w.unit("killer")->entity_id()});
    CHECK(w.check("assert(GetRolloverInfo().kills == 4, 'kills ' .. GetRolloverInfo().kills)"));
}

TEST_CASE("GetRolloverInfo reports the unit's fuel ratio, and -1 for a unit without fuel", "[ui]") {
    KillWorld w;
    w.state.set_blueprint_store(&w.store);
    osc::lua::register_user_bindings(w.state);
    osc::renderer::InputHandler input;
    lua_State* L = w.state.raw();
    lua_pushstring(L, "__osc_input_handler");
    lua_pushlightuserdata(L, &input);
    lua_rawset(L, LUA_REGISTRYINDEX);
    REQUIRE(w.check(R"(
        plane = CreateUnit('plane', 1, 0, 0, 0)
        plane:SetFuelRatio(0.25)
        tank = CreateUnit('tank', 1, 5, 0, 0)
    )"));
    input.set_selected({w.unit("plane")->entity_id()});
    CHECK(w.check("assert(GetRolloverInfo().fuelRatio == 0.25, GetRolloverInfo().fuelRatio)"));
    input.set_selected({w.unit("tank")->entity_id()});
    CHECK(w.check("assert(GetRolloverInfo().fuelRatio == -1, GetRolloverInfo().fuelRatio)"));
}

TEST_CASE("GetRolloverInfo of another army's unit tells only its army unseen, else its blueprint, "
          "its health only in sight and no stats; an observer's tells them all",
          "[veterancy][ui]") {
    KillWorld w;
    osc::lua::register_user_bindings(w.state);
    osc::renderer::InputHandler input;
    lua_State* L = w.state.raw();
    lua_pushstring(L, "__osc_input_handler");
    lua_pushlightuserdata(L, &input);
    lua_rawset(L, LUA_REGISTRYINDEX);
    REQUIRE(w.check("enemy = CreateUnit('tank', 2, 0, 0, 0) enemy:SetStat('KILLS', 4)"));
    const osc::sim::EntityId id = w.unit("enemy")->entity_id();

    osc::sim::WorldSnapshot snap;
    snap.armies.resize(2);
    snap.sight.army = 0;
    osc::sim::EntityRecord& record = snap.entities.emplace_back();
    record.id = id;
    record.army = 1;
    record.is_unit = true;
    record.is_mobile = true;
    osc::renderer::ReconView recon;
    recon.set_focus_army(0);
    const auto tick = [&](osc::u32 los, osc::u32 detected) {
        ++snap.tick;
        snap.entities.front().los_now = los;
        snap.entities.front().detected = detected;
        recon.update(osc::sim::FrameView(&snap, &snap, 1.0f));
    };
    input.set_frame_view(osc::sim::FrameView(&snap, &snap, 1.0f));
    input.set_recon(&recon);
    input.set_selected({id});

    tick(0, 1);
    CHECK(w.check(R"(
        local info = GetRolloverInfo()
        assert(info.blueprintId == 'unknown', info.blueprintId)
        assert(info.armyIndex == 1 and info.kills == nil and info.health == nil)
    )"));
    tick(1, 1);
    CHECK(w.check(R"(
        local info = GetRolloverInfo()
        assert(info.blueprintId == 'tank' and info.health == 100 and info.maxHealth == 100)
        assert(info.kills == 0 and info.userUnit == nil and info.entityId == nil)
        assert(info.massProduced == -1 and info.shieldRatio == -1 and info.fuelRatio == -1)
    )"));
    tick(0, 1);
    CHECK(w.check(R"(
        local info = GetRolloverInfo()
        assert(info.blueprintId == 'tank', info.blueprintId)
        assert(info.kills == 0, 'kills ' .. tostring(info.kills))
        assert(info.health == nil and info.userUnit == nil and info.entityId == nil)
        assert(info.massProduced == -1 and info.shieldRatio == -1 and info.fuelRatio == -1)
    )"));
    tick(1, 1);
    osc::lua::set_focus_army(nullptr, L, -1);
    CHECK(w.check(R"(
        local info = GetRolloverInfo()
        assert(info.kills == 4 and info.health == 100 and info.userUnit and info.entityId)
    )"));
}

TEST_CASE("GetRolloverInfo reports banked production without reclaim after a stall",
          "[ui][economy][banked]") {
    KillWorld w;
    osc::lua::register_user_bindings(w.state);
    osc::renderer::InputHandler input;
    lua_State* L = w.state.raw();
    lua_pushstring(L, "__osc_input_handler");
    lua_pushlightuserdata(L, &input);
    lua_rawset(L, LUA_REGISTRYINDEX);
    REQUIRE(w.check("producer = CreateUnit('tank', 1, 0, 0, 0)"));
    auto* producer = w.unit("producer");
    REQUIRE(producer);
    auto& economy = producer->economy();
    economy.production_mass = 4.0;
    economy.production_energy = 20.0;
    economy.production_active = true;
    economy.consumption_active = true;
    economy.consumption_energy = 10.0;
    economy.consumption_request.granted.energy = 0.25f;
    economy.reclaim_mass = 0.2f;
    economy.reclaim_energy = 0.6f;
    producer->award_reclaim(w.sim.get_army(0), 1.0f, 1.0f);
    producer->manage_resources(w.sim.get_army(0));
    // Late script changes apply to the next banking step.
    economy.production_mass = 100.0;
    economy.production_energy = 200.0;
    input.set_selected({producer->entity_id()});
    CHECK(w.check("local e = GetRolloverInfo() assert(e.massProduced == 1, e.massProduced)"
                  " assert(e.energyProduced == 5, e.energyProduced)"));
}

TEST_CASE("GetRolloverInfo leaves a unit's economy as it was", "[ui][economy]") {
    KillWorld w;
    osc::lua::register_user_bindings(w.state);
    osc::renderer::InputHandler input;
    lua_State* L = w.state.raw();
    lua_pushstring(L, "__osc_input_handler");
    lua_pushlightuserdata(L, &input);
    lua_rawset(L, LUA_REGISTRYINDEX);
    auto bare = std::make_unique<osc::sim::Unit>();
    bare->set_army(0);
    auto* plain = bare.get();
    w.sim.entity_registry().register_entity(std::move(bare));
    REQUIRE(w.check("tank = CreateUnit('tank', 1, 5, 0, 0)"));
    auto* tank = w.unit("tank");
    REQUIRE(tank);
    REQUIRE_FALSE(plain->has_economy());
    tank->manage_resources(w.sim.get_army(0));
    REQUIRE(tank->economy_quiet());
    for (const auto* u : {plain, tank}) {
        input.set_selected({u->entity_id()});
        CHECK(w.check("assert(GetRolloverInfo().massRequested == 0)"));
    }
    CHECK_FALSE(plain->has_economy());
    CHECK(tank->economy_quiet());
}

TEST_CASE("GetRolloverInfo reports whole units a second, as Moho's does", "[ui][economy]") {
    KillWorld w;
    osc::lua::register_user_bindings(w.state);
    osc::renderer::InputHandler input;
    lua_State* L = w.state.raw();
    lua_pushstring(L, "__osc_input_handler");
    lua_pushlightuserdata(L, &input);
    lua_rawset(L, LUA_REGISTRYINDEX);
    REQUIRE(w.check("worker = CreateUnit('tank', 1, 0, 0, 0)"));
    auto* worker = w.unit("worker");
    REQUIRE(worker);
    auto& economy = worker->economy();
    economy.spent_mass = 1.44;
    economy.spent_energy = 14.4;
    economy.produced_mass = 0.96;
    economy.produced_energy = 9.6;
    REQUIRE(w.check("moho.unit_methods.SetConsumptionPerSecondMass(worker, 2.5) "
                    "moho.unit_methods.SetConsumptionPerSecondEnergy(worker, 30.75) "
                    "moho.unit_methods.SetConsumptionActive(worker, true)"));
    input.set_selected({worker->entity_id()});
    CHECK(w.check("local e = GetRolloverInfo()"
                  " assert(e.massConsumed == 1 and e.energyConsumed == 14, e.energyConsumed)"
                  " assert(e.massProduced == 0 and e.energyProduced == 9, e.energyProduced)"
                  " assert(e.massRequested == 2 and e.energyRequested == 30, e.energyRequested)"));
}

TEST_CASE("On FAF's data GetRolloverInfo reports the float, as FAF's exe does", "[ui][economy]") {
    KillWorld w;
    osc::lua::register_user_bindings(w.state);
    osc::renderer::InputHandler input;
    lua_State* L = w.state.raw();
    lua_pushstring(L, "__osc_input_handler");
    lua_pushlightuserdata(L, &input);
    lua_rawset(L, LUA_REGISTRYINDEX);
    w.sim.set_faf_exe(true);
    REQUIRE(w.check("worker = CreateUnit('tank', 1, 0, 0, 0)"));
    auto* worker = w.unit("worker");
    REQUIRE(worker);
    // A T2 extractor's 6 beside storage, and a fraction of a unit
    worker->economy().produced_mass = 6.75;
    worker->economy().spent_energy = 14.4;
    input.set_selected({worker->entity_id()});
    CHECK(w.check("local e = GetRolloverInfo()"
                  " assert(e.massProduced == 6.75, e.massProduced)"
                  " assert(math.abs(e.energyConsumed - 14.4) < 1e-5, e.energyConsumed)"));
}
