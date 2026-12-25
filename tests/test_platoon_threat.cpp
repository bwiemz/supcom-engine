#include <catch2/catch_test_macros.hpp>

#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "sim/army_brain.hpp"
#include "sim/entity_registry.hpp"
#include "sim/manipulator.hpp"
#include "sim/platoon.hpp"
#include "sim/shield.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <memory>
#include <string>

using osc::f32;
using osc::sim::Unit;

namespace {

struct World {
    osc::lua::LuaState state;
    osc::sim::SimState sim{state.raw(), nullptr};
    osc::sim::ArmyBrain* brain = nullptr;

    World() {
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        brain = &sim.add_army("ARMY_1", "ARMY_1");
        lua_State* L = state.raw();
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, brain);
        lua_rawset(L, -3);
        lua_pushvalue(L, -1);
        brain->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        lua_setglobal(L, "brain");
        run("setmetatable(brain, {__index = moho.aibrain_methods}) "
            "platoon = brain:MakePlatoon('Strike', '') "
            "ALL = {__name = 'ALLUNITS'}");
    }

    void run(const std::string& code) {
        const auto r = state.do_string(code);
        INFO((r.ok() ? std::string() : r.error().message));
        REQUIRE(r.ok());
    }
    Unit* unit(f32 air, f32 surface, f32 sub, f32 economy, f32 x = 10, f32 z = 10) {
        auto u = std::make_unique<Unit>();
        u->set_army(0);
        u->set_position({x, 5, z});
        u->set_air_threat(air);
        u->set_surface_threat(surface);
        u->set_sub_threat(sub);
        u->set_economy_threat(economy);
        Unit* const raw = u.get();
        brain->platoon_at(0)->add_unit(sim.entity_registry().register_entity(std::move(u)));
        return raw;
    }
    f32 value(const std::string& expr) {
        run("result = " + expr);
        lua_State* L = state.raw();
        lua_pushstring(L, "result");
        lua_rawget(L, LUA_GLOBALSINDEX);
        REQUIRE(lua_type(L, -1) == LUA_TNUMBER);
        const auto v = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        return v;
    }
    f32 threat(const std::string& type) {
        return value("platoon:CalculatePlatoonThreat('" + type + "', ALL)");
    }
    f32 around(const std::string& position, const std::string& radius) {
        return value("platoon:CalculatePlatoonThreatAroundPosition('Surface', ALL, " + position +
                     ", " + radius + ")");
    }
};

} // namespace

TEST_CASE("A platoon's threat leaves out its dead units", "[platoon][threat]") {
    World w;
    w.unit(0, 4, 0, 0);
    Unit* const other = w.unit(0, 7, 0, 0);
    CHECK(w.threat("Surface") == 11);
    CHECK(w.around("{10, 5, 10}", "20") == 11);
    other->begin_dying();
    CHECK(w.threat("Surface") == 4);
    CHECK(w.around("{10, 5, 10}", "20") == 4);
}

TEST_CASE("A platoon's threat about a position takes the units within the radius, 0 too",
          "[platoon][threat]") {
    World w;
    w.unit(0, 4, 0, 0, 10, 10);
    w.unit(0, 7, 0, 0, 13, 14); // 5 away
    CHECK(w.around("{10, 5, 10}", "0") == 4);
    CHECK(w.around("{11, 5, 10}", "0") == 0);
    CHECK(w.around("{10, 5, 10}", "4.9") == 4);
    CHECK(w.around("{10, 5, 10}", "5") == 11);
    CHECK(w.around("{10, 5, 10}", "-4.9") == 4); // squared
}
