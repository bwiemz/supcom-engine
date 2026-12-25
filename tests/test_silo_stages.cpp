#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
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
#include <vector>

using Catch::Approx;
using osc::sim::SimState;
using osc::sim::Unit;

namespace {

struct Launcher {
    osc::lua::LuaState state;
    SimState sim{state.raw(), nullptr};
    Unit* silo = nullptr;
    std::string events;

    explicit Launcher(int storage) {
        osc::lua::register_moho_bindings(state, sim);
        REQUIRE(state
                    .do_string("__blueprints = {missile = {Economy = {BuildTime = 3,"
                               " BuildCostEnergy = 30, BuildCostMass = 3}}} heard = ''")
                    .ok());
        std::vector<osc::u16> heights(129 * 129, 1000);
        osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.set_victory_condition("sandbox");
        sim.add_army("ARMY_1", "ARMY_1");
        sim.get_army(0)->set_extra_storage(1000.0, 1000.0);
        sim.get_army(0)->set_stored_resources(1000.0, 1000.0);
        auto u = std::make_unique<Unit>();
        u->set_army(0);
        u->set_position({64.0f, 0.0f, 64.0f});
        u->set_max_health(100.0f);
        u->set_health(100.0f);
        u->set_build_rate(1.0f);
        auto launcher = std::make_unique<osc::sim::Weapon>();
        launcher->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
        launcher->counted_projectile = true;
        launcher->nuke_weapon = true;
        launcher->max_projectile_storage = storage;
        launcher->projectile_bp_id = "missile";
        u->add_weapon(std::move(launcher));
        silo = u.get();
        sim.entity_registry().register_entity(std::move(u));
        lua_State* L = state.raw();
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, silo);
        lua_rawset(L, -3);
        lua_setglobal(L, "silo");
        REQUIRE(state
                    .do_string("setmetatable(silo, {__index = moho.unit_methods})\n"
                               "function silo:GetEconomyBuildRate() return 1 end\n"
                               "function silo:GetEnergyBuildAdjMod() return 1 end\n"
                               "function silo:GetMassBuildAdjMod() return 1 end\n"
                               "function silo:OnSiloBuildStart(w) heard = heard .. ' start' end\n"
                               "function silo:OnSiloBuildEnd(w) heard = heard .. ' end' end\n"
                               "function silo:OnNukeArmed(w) heard = heard .. ' armed' end")
                    .ok());
        lua_getglobal(L, "silo");
        silo->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    }

    void run_to(osc::u32 tick) {
        lua_State* L = state.raw();
        while (sim.tick_count() < tick) {
            sim.tick();
            lua_getglobal(L, "heard");
            const std::string heard = lua_tostring(L, -1);
            lua_pop(L, 1);
            if (!heard.empty()) {
                events += std::to_string(sim.tick_count()) + ":" + heard + ";";
                REQUIRE(state.do_string("heard = ''").ok());
            }
        }
    }

    double mass() { return sim.get_army(0)->get_economy_stored("MASS"); }
};

} // namespace

TEST_CASE("A silo takes a stage a tick: its missile starts the tick after its order, is laid "
          "from the tick after that, and is stored the tick after its last segment",
          "[silo][silo-stages]") {
    Launcher s(5);
    s.silo->order_silo_build(true);
    s.silo->order_silo_build(true);
    s.run_to(1);
    CHECK(s.events.empty());
    CHECK_FALSE(s.silo->silo_building());
    s.run_to(2);
    CHECK(s.events == "2: start;");
    CHECK(s.silo->silo_building());
    s.run_to(3);
    CHECK(s.silo->work_progress() == 0.0f);
    s.run_to(4);
    CHECK(s.silo->work_progress() == Approx(1.0 / 30.0));
    s.run_to(32);
    CHECK(s.silo->nuke_silo_ammo() == 0);
    CHECK(s.silo->work_progress() == Approx(29.0 / 30.0));
    s.run_to(40);
    CHECK(s.events == "2: start;33: end armed;35: start;");
    CHECK(s.silo->nuke_silo_ammo() == 1);
}

TEST_CASE("A missile's request stays after its last segment: the army grants it a segment "
          "more, which the next missile's start drops",
          "[silo][silo-stages]") {
    Launcher s(5);
    s.silo->order_silo_build(true);
    s.run_to(33);
    REQUIRE(s.events == "2: start;33: end armed;");
    CHECK(s.mass() == Approx(1000.0 - 31 * 0.1).margin(1e-3));
    s.run_to(40);
    CHECK(s.mass() == Approx(1000.0 - 31 * 0.1).margin(1e-3));
    s.silo->order_silo_build(true);
    s.run_to(42);
    REQUIRE(s.events == "2: start;33: end armed;42: start;");
    CHECK(s.mass() == Approx(1000.0 - 31 * 0.1).margin(1e-3));
    s.run_to(43);
    CHECK(s.mass() == Approx(1000.0 - 32 * 0.1).margin(1e-3));
}

TEST_CASE("In auto mode a silo queues a missile, starts it two ticks on, and queues the next "
          "the tick one of its stored missiles is taken",
          "[silo][silo-stages]") {
    Launcher s(2);
    s.silo->give_nuke_silo_ammo(1);
    s.silo->set_auto_mode(true);
    s.run_to(1);
    CHECK(s.silo->silo_build_count(true) == 1);
    CHECK_FALSE(s.silo->silo_building());
    s.run_to(40);
    CHECK(s.events == "3: start;34: end armed;");
    CHECK(s.silo->nuke_silo_ammo() == 2);
    CHECK(s.silo->silo_build_count(true) == 0);
    s.silo->remove_nuke_silo_ammo(1);
    s.run_to(41);
    CHECK(s.silo->silo_build_count(true) == 1);
    s.run_to(45);
    CHECK(s.events == "3: start;34: end armed;43: start;");
}

TEST_CASE("A silo whose stored missiles and builds fill its storage refuses a build order",
          "[silo][silo-stages]") {
    Launcher s(2);
    s.silo->give_nuke_silo_ammo(1);
    s.silo->order_silo_build(true);
    s.silo->order_silo_build(true);
    s.run_to(1);
    CHECK(s.silo->silo_build_count(true) == 1);
    s.run_to(40);
    CHECK(s.events == "2: start;33: end armed;");
    CHECK(s.silo->nuke_silo_ammo() == 2);
    s.silo->remove_nuke_silo_ammo(2);
    s.run_to(50);
    CHECK(s.events == "2: start;33: end armed;");
}

TEST_CASE("A paused silo holds its stage: the economy grants its request once, and a missile "
          "all laid is stored only once it resumes",
          "[silo][silo-stages]") {
    Launcher s(5);
    s.silo->order_silo_build(true);
    s.run_to(10);
    const float progress = s.silo->work_progress();
    const double mass = s.mass();
    s.silo->set_paused(true);
    s.run_to(15);
    CHECK(s.silo->work_progress() == progress);
    CHECK(s.mass() == Approx(mass - 0.1).margin(1e-3));
    s.silo->set_paused(false);
    s.run_to(16);
    CHECK(s.silo->work_progress() == Approx(progress + 1.0 / 30.0));
    CHECK(s.mass() == Approx(mass - 0.1).margin(1e-3));
    s.run_to(37);
    REQUIRE(s.events == "2: start;");
    s.silo->set_paused(true);
    s.run_to(45);
    CHECK(s.events == "2: start;");
    CHECK(s.silo->silo_building());
    CHECK(s.silo->nuke_silo_ammo() == 0);
    s.silo->set_paused(false);
    s.run_to(46);
    CHECK(s.events == "2: start;46: end armed;");
    CHECK(s.silo->nuke_silo_ammo() == 1);
}

TEST_CASE("A silo builds for its kind's last counted weapon with a projectile, on or off, and "
          "holds as many as that one stores",
          "[silo][silo-stages]") {
    const bool off = GENERATE(false, true);
    CAPTURE(off);
    Launcher s(5);
    const auto add = [&](bool nuke, int storage, const char* projectile) {
        auto w = std::make_unique<osc::sim::Weapon>();
        w->counted_projectile = true;
        w->nuke_weapon = nuke;
        w->max_projectile_storage = storage;
        w->projectile_bp_id = projectile;
        w->weapon_index = static_cast<int>(s.silo->weapons().size());
        s.silo->add_weapon(std::move(w));
    };
    add(true, 2, "missile");
    add(false, 7, "missile");
    add(true, 9, "");
    s.silo->weapons()[1]->enabled = !off;
    CHECK(s.silo->silo_max_storage(true) == 2);
    CHECK(s.silo->silo_max_storage(false) == 7);
    CHECK(s.silo->order_silo_build(true) == !off);
    CHECK(s.silo->order_silo_build(true) == !off);
    CHECK_FALSE(s.silo->order_silo_build(true));
    s.run_to(2);
    CHECK(s.silo->silo_building() == !off);
    if (!off) {
        CHECK(s.silo->silo_build().weapon == 1);
    }
}

TEST_CASE("A missile ordered before its weapon was switched off is built; one ordered while it is "
          "off is refused",
          "[silo][silo-stages]") {
    const osc::u32 off_at = GENERATE(0u, 1u, 10u);
    CAPTURE(off_at);
    Launcher s(5);
    s.silo->order_silo_build(true);
    s.run_to(off_at);
    s.silo->weapons().front()->enabled = false;
    CHECK(s.silo->silo_max_storage(true) == 5);
    REQUIRE(s.state
                .do_string("assert(silo:GetMissileInfo().nukeSiloMaxStorageCount == 5,"
                           " 'its storage reads 0')")
                .ok());
    CHECK_FALSE(s.silo->order_silo_build(true));
    CHECK(s.silo->silo_build_count(true) == 1);
    s.run_to(40);
    CHECK(s.events == "2: start;33: end armed;");
    CHECK(s.silo->nuke_silo_ammo() == 1);
    s.silo->weapons().front()->enabled = true;
    CHECK(s.silo->order_silo_build(true));
}
