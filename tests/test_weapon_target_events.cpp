// What a weapon's script hears of its target, as Moho's UnitWeapon::SetTarget tells it (faf-re
// UnitWeapon.cpp, 0x006D5F30; Steam 0x6DC9B0): OnGotTarget only for a target after none,
// OnLostTarget only for none after a target, nothing for one target after another. A target that
// dies keeps its slot until the weapon next looks (CAcquireTargetTask::Execute); under hold fire
// that look drops a target the weapon doesn't keep, and finds no other.

#include <catch2/catch_test_macros.hpp>

#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/entity_registry.hpp"
#include "sim/manipulator.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using osc::f32;
using osc::sim::EntityId;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::Weapon;
using osc::test::tick_until;

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

Unit* unit(SimState& sim, int army, f32 x, f32 z) {
    auto u = std::make_unique<Unit>();
    u->set_army(army);
    u->set_motion_type("RULEUMT_None");
    u->set_position({x, 7.8f, z});
    u->set_max_health(100.0f);
    u->set_health(100.0f);
    auto* raw = u.get();
    sim.entity_registry().register_entity(std::move(u));
    return raw;
}

// A tank whose gun (range 30, a look every 5 ticks) has a script that notes what it hears, and two
// enemies: one 10 off, the other at `far_x` (in range at 84, 20 off).
struct Scene {
    LuaGuard g;
    SimState sim{g.L, nullptr};
    Unit* tank = nullptr;
    Unit* near = nullptr;
    Unit* far = nullptr;
    Weapon* gun = nullptr;

    explicit Scene(f32 far_x = 84.0f) {
        std::vector<osc::u16> heights(129 * 129, 1000);
        osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");
        tank = unit(sim, 0, 64.0f, 64.0f);
        near = unit(sim, 1, 74.0f, 64.0f);
        far = unit(sim, 1, far_x, 64.0f);
        REQUIRE(lua_dostring(g.L, "heard = ''"
                                  " gun = {OnGotTarget = function() heard = heard .. 'got ' end,"
                                  " OnLostTarget = function() heard = heard .. 'lost ' end}") == 0);
        auto w = std::make_unique<Weapon>();
        w->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
        w->max_range = 30.0f;
        w->damage = 10.0f;
        w->target_check_period = 5;
        w->always_recheck_target = false;
        lua_pushstring(g.L, "gun");
        lua_gettable(g.L, LUA_GLOBALSINDEX);
        w->lua_table_ref = luaL_ref(g.L, LUA_REGISTRYINDEX);
        w->script_class = true;
        tank->add_weapon(std::move(w));
        gun = tank->weapons().back().get();
    }

    // A tick in which the gun can't fire: only its targeting runs.
    void tick() {
        gun->fire_clock = 1000000;
        sim.tick();
    }

    std::string heard() {
        lua_pushstring(g.L, "heard");
        lua_gettable(g.L, LUA_GLOBALSINDEX);
        std::string text = lua_isstring(g.L, -1) ? lua_tostring(g.L, -1) : "";
        lua_pop(g.L, 1);
        return text;
    }

    double number(const char* global) {
        lua_pushstring(g.L, global);
        lua_gettable(g.L, LUA_GLOBALSINDEX);
        const double v = lua_tonumber(g.L, -1);
        lua_pop(g.L, 1);
        return v;
    }

    // The gun takes the near enemy.
    void engage() {
        tick_until([&] { tick(); }, "the gun takes the near enemy", 10,
                   [&] { return gun->target_entity_id == near->entity_id(); });
        REQUIRE(heard() == "got ");
    }

    // `u` dies (is destroyed: gone from the world), and a tick runs.
    void kill(Unit*& u) {
        sim.entity_registry().destroy(*u);
        u = nullptr;
        tick();
    }
};

} // namespace

TEST_CASE("A gun whose target dies turns to the next without telling its script",
          "[weapon][target-events]") {
    Scene s;
    s.engage();
    const EntityId far_id = s.far->entity_id();
    s.kill(s.near);
    // Its slot holds the dead target until its next look
    CHECK_FALSE(s.gun->target_entity_id);
    CHECK(s.gun->target_held);
    CHECK_FALSE(s.gun->has_target());
    CHECK(s.heard() == "got ");
    const int ticks = tick_until([&] { s.tick(); }, "the gun turns to the other enemy", 10,
                                 [&] { return s.gun->target_entity_id == far_id; });
    CHECK(ticks > 0);
    CHECK_FALSE(s.gun->target_held);
    CHECK(s.heard() == "got ");
}

TEST_CASE("A gun whose target dies with no other in range drops it at its next look, with "
          "OnLostTarget",
          "[weapon][target-events]") {
    Scene s(120.0f);
    s.engage();
    s.kill(s.near);
    CHECK(s.gun->target_held);
    CHECK(s.heard() == "got ");
    tick_until([&] { s.tick(); }, "the gun's next look", 10, [&] { return !s.gun->target_held; });
    CHECK_FALSE(s.gun->has_target());
    CHECK(s.heard() == "got lost ");
}

TEST_CASE("A gun whose target leaves its range for another enemy tells its script nothing",
          "[weapon][target-events]") {
    Scene s;
    s.engage();
    const EntityId far_id = s.far->entity_id();
    s.near->set_position({110.0f, 7.8f, 64.0f});
    tick_until([&] { s.tick(); }, "the gun turns to the other enemy", 10,
               [&] { return s.gun->target_entity_id == far_id; });
    CHECK(s.heard() == "got ");
}

TEST_CASE("A gun turning from a target ReTargetOnMiss gave up to another tells its script nothing",
          "[weapon][target-events]") {
    Scene s;
    s.gun->retarget_on_miss = true;
    s.engage();
    for (int i = 0; i < 11; ++i) {
        s.gun->note_impact(*s.tank, true, s.sim.entity_registry(), &s.sim);
    }
    REQUIRE(s.gun->target_held);
    s.gun->target_check_clock = 0;
    s.tick();
    CHECK(s.gun->target_entity_id == s.far->entity_id());
    CHECK(s.heard() == "got ");
}

TEST_CASE("An order that drops a gun's dead target tells its script OnLostTarget",
          "[weapon][target-events]") {
    // Moho's CAiAttackerImpl::SetDesiredTarget clears each weapon's target through SetTarget, and
    // a slot holding a dead target had one
    Scene s;
    s.engage();
    s.kill(s.near);
    REQUIRE(s.gun->target_held);
    s.gun->drop_target(*s.tank, s.g.L);
    CHECK_FALSE(s.gun->target_held);
    CHECK(s.heard() == "got lost ");
    s.gun->drop_target(*s.tank, s.g.L);
    CHECK(s.heard() == "got lost ");
}

TEST_CASE("Under hold fire a gun keeps a target in range, takes no other, and drops one that "
          "leaves, with OnLostTarget",
          "[weapon][target-events]") {
    Scene s;
    s.engage();
    s.tank->set_fire_state(1);
    for (int i = 0; i < 12; ++i) {
        s.tick();
    }
    CHECK(s.gun->target_entity_id == s.near->entity_id());
    CHECK(s.heard() == "got ");

    s.near->set_position({110.0f, 7.8f, 64.0f});
    tick_until([&] { s.tick(); }, "the gun drops the target", 10,
               [&] { return !s.gun->has_target(); });
    CHECK(s.heard() == "got lost ");
    for (int i = 0; i < 12; ++i) {
        s.tick();
    }
    CHECK_FALSE(s.gun->has_target());
    CHECK(s.heard() == "got lost ");
}

TEST_CASE("Under hold fire a gun drops a dead target at its next look, with OnLostTarget",
          "[weapon][target-events]") {
    Scene s;
    s.engage();
    s.tank->set_fire_state(1);
    s.kill(s.near);
    CHECK(s.gun->target_held);
    tick_until([&] { s.tick(); }, "the gun's next look", 10, [&] { return !s.gun->target_held; });
    CHECK_FALSE(s.gun->has_target());
    CHECK(s.heard() == "got lost ");
}

TEST_CASE("Under hold fire an AlwaysRecheckTarget gun drops its target at its next look",
          "[weapon][target-events]") {
    // Moho's acquire task keeps a target only for a weapon without AlwaysRecheckTarget
    Scene s;
    s.gun->always_recheck_target = true;
    s.engage();
    s.tank->set_fire_state(1);
    tick_until([&] { s.tick(); }, "the gun drops the target", 10,
               [&] { return !s.gun->has_target(); });
    CHECK(s.heard() == "got lost ");
}

TEST_CASE("A gun holds its fire at a target that is dying", "[weapon][target-events]") {
    for (const bool dying : {false, true}) {
        CAPTURE(dying);
        Scene s;
        s.engage();
        REQUIRE(lua_dostring(s.g.L, "gun.OnFire = function() heard = heard .. 'fire ' end") == 0);
        if (dying) {
            s.near->begin_dying();
        }
        s.gun->fire_clock = 0;
        s.sim.tick();
        CHECK(s.gun->target_entity_id == s.near->entity_id());
        CHECK(s.heard() == (dying ? "got " : "got fire "));
    }
}

namespace {

double fire_clock_pct(Scene& s) {
    osc::lua::LuaState lua;
    osc::lua::register_moho_bindings(lua, s.sim);
    lua_State* L = lua.raw();
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, s.gun);
    lua_rawset(L, -3);
    lua_setglobal(L, "gun");
    REQUIRE(lua.do_string("pct = moho.weapon_methods.GetFireClockPct(gun)").ok());
    lua_getglobal(L, "pct");
    REQUIRE(lua_type(L, -1) == LUA_TNUMBER);
    return lua_tonumber(L, -1);
}

} // namespace

TEST_CASE("A gun's rate of fire becomes whole ticks between shots as Moho rounds 10 / rate",
          "[weapon][target-events][fire-clock]") {
    struct Case {
        f32 rate;
        osc::u32 clock;
        osc::u32 shots;
    };
    // 10 / 4 is a half, to even; 10 / (4 / 3) is 7.5 as a float, less as a double
    for (const Case& c :
         {Case{0.0f, 0x80000000u, 1}, Case{1.0f, 10, 5}, Case{4.0f, 2, 25}, Case{5.0f, 2, 25},
          Case{4.0f / 3.0f, 8, 7}, Case{1.25f, 8, 7}, Case{20.0f, 1, 50}, Case{25.0f, 1, 50}}) {
        CAPTURE(c.rate);
        Scene s;
        s.engage();
        REQUIRE(lua_dostring(s.g.L, "fires = 0 gun.OnFire = function() fires = fires + 1 end") ==
                0);
        s.gun->rate_of_fire = c.rate;
        s.gun->fire_clock = 0;
        s.sim.tick();
        CHECK(s.gun->fire_clock == c.clock);
        CHECK(fire_clock_pct(s) == 0.0);
        s.sim.tick();
        const double pct = fire_clock_pct(s);
        CHECK(std::isfinite(pct));
        CHECK(pct >= 0.0);
        CHECK(pct <= 1.0);
        for (int i = 2; i < 50; ++i) {
            s.sim.tick();
        }
        CHECK(s.number("fires") == c.shots);
        CHECK(s.gun->shots_at_target == c.shots);
    }
}

TEST_CASE("A gun's automatic fire doesn't ask its script's CanWeaponFire",
          "[weapon][target-events][fire-clock]") {
    for (const char* answer : {"false", "true"}) {
        CAPTURE(answer);
        Scene s;
        s.engage();
        const std::string script = std::string("gun.OnFire = function() heard = heard .. 'fire ' "
                                               "end gun.CanWeaponFire = function() heard = heard "
                                               ".. 'asked ' return ") +
                                   answer + " end";
        REQUIRE(lua_dostring(s.g.L, script.c_str()) == 0);
        s.gun->fire_clock = 0;
        s.sim.tick();
        CHECK(s.heard() == "got fire ");
        CHECK(s.gun->fire_clock == 10);
        CHECK(s.gun->shots_at_target == 1);
        for (int i = 0; i < 10; ++i) {
            s.sim.tick();
        }
        CHECK(s.heard() == "got fire fire ");
        CHECK(s.gun->fire_clock == 10);
        CHECK(s.gun->shots_at_target == 2);
    }
}

TEST_CASE("A gun fired by an order asks its script's CanWeaponFire",
          "[weapon][target-events][fire-clock]") {
    for (const bool allowed : {false, true}) {
        CAPTURE(allowed);
        Scene s;
        const std::string script = std::string("gun.OnFire = function() heard = heard .. 'fire ' "
                                               "end gun.CanWeaponFire = function() heard = heard "
                                               ".. 'asked ' return ") +
                                   (allowed ? "true" : "false") + " end";
        REQUIRE(lua_dostring(s.g.L, script.c_str()) == 0);
        s.gun->manual_fire = true;
        s.gun->overcharge = true;
        s.tank->add_command_cap("RULEUCC_Overcharge");
        osc::sim::UnitCommand order;
        order.type = osc::sim::CommandType::Overcharge;
        order.target_id = s.near->entity_id();
        order.target_pos = s.near->position();
        s.tank->push_command(order, true);
        tick_until([&] { s.sim.tick(); }, "the gun asks its script", 20,
                   [&] { return s.heard().find("asked ") != std::string::npos; });
        CHECK(s.heard() == (allowed ? "got asked fire " : "got asked "));
        CHECK(s.gun->fire_clock == (allowed ? 10u : 0u));
    }
}

TEST_CASE("A gun whose OnFire ends its unit stops there", "[weapon][target-events][fire-clock]") {
    for (const bool ends : {false, true}) {
        CAPTURE(ends);
        Scene s;
        s.engage();
        lua_pushlightuserdata(s.g.L, &s);
        lua_pushcclosure(
            s.g.L,
            [](lua_State* L) {
                auto* scene = static_cast<Scene*>(lua_touserdata(L, lua_upvalueindex(1)));
                scene->sim.entity_registry().destroy(*scene->tank);
                return 0;
            },
            1);
        lua_setglobal(s.g.L, "end_unit");
        REQUIRE(lua_dostring(s.g.L,
                             ends ? "gun.OnFire = function() heard = heard .. 'fire ' "
                                    "end_unit() end"
                                  : "gun.OnFire = function() heard = heard .. 'fire ' end") == 0);
        const EntityId tank_id = s.tank->entity_id();
        s.gun->fire_clock = 0;
        for (int i = 0; i < 12; ++i) {
            s.sim.tick();
        }
        CHECK(s.heard() == (ends ? "got fire " : "got fire fire "));
        CHECK((s.sim.entity_registry().find(tank_id) == nullptr) == ends);
    }
}
