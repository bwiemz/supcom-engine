// The sim forces a full collection of its Lua state on Moho's schedule
// (Sim::AdvanceBeat: every 70 ticks). Its timing is part of the game --
// weak tables such as trash bags lose what it frees -- so it must fall on
// the same ticks everywhere.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "lua/lua_state.hpp"
#include "sim/sim_state.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

using osc::sim::SimState;

namespace {

// Tick until the sim has run `tick` ticks.
void tick_to(SimState& sim, osc::u32 tick) {
    while (sim.tick_count() < tick) sim.tick();
}

// Leave about 1 MB of garbage, and keep Lua's own collector (which runs
// when the heap doubles) out of the way, so only the sim's collects it.
void make_garbage(lua_State* L) {
    lua_setgcthreshold(L, 1 << 30);
    REQUIRE(lua_dostring(L, "local s = string.rep('x', 1024 * 1024)") == 0);
}

} // namespace

TEST_CASE("The sim collects its Lua garbage every 70 ticks, as Moho does", "[sim][lua]") {
    osc::lua::LuaState lua;
    lua_State* L = lua.raw();
    SimState sim(L, nullptr);
    STATIC_REQUIRE(SimState::LUA_GC_PERIOD_TICKS == 70);

    sim.tick();

    // Track weak-table clearing on exact collection ticks (70 and 140), while
    // lazy sweeping reclaims the 1 MB string's memory over the beats that follow.
    REQUIRE(lua_dostring(L, "w = setmetatable({ t = {} }, { __mode = 'v' })") == 0);
    const auto weak_alive = [L] {
        lua_getglobal(L, "w");
        lua_pushstring(L, "t");
        lua_rawget(L, -2);
        const bool alive = !lua_isnil(L, -1);
        lua_pop(L, 2);
        return alive;
    };

    tick_to(sim, 49);
    make_garbage(L);
    const int with_garbage = lua_getgccount(L);
    sim.tick(); // tick 50: not a collection tick
    CHECK(weak_alive());
    CHECK(lua_getgccount(L) >= with_garbage);

    tick_to(sim, 69);
    CHECK(weak_alive());
    CHECK(lua_getgccount(L) >= with_garbage);
    sim.tick(); // tick 70: marks & clears weak tables synchronously
    CHECK_FALSE(weak_alive());
    tick_to(sim, 91);                              // the lazy sweep has passed everything
    CHECK(lua_getgccount(L) < with_garbage - 900); // the 1 MB string is gone

    REQUIRE(lua_dostring(L, "w.t = {}") == 0);
    tick_to(sim, 139);
    CHECK(weak_alive());
    make_garbage(L);
    const int again = lua_getgccount(L);
    sim.tick(); // tick 140: marks & clears weak tables synchronously
    CHECK_FALSE(weak_alive());
    tick_to(sim, 161);
    CHECK(lua_getgccount(L) < again - 900);
}

TEST_CASE("Weak tables hold the same after the first beat, whenever Lua last collected",
          "[sim][lua]") {
    const bool collected_loading = GENERATE(false, true);
    osc::lua::LuaState lua;
    lua_State* L = lua.raw();
    SimState sim(L, nullptr);
    lua_setgcthreshold(L, 1 << 30);
    REQUIRE(lua_dostring(L, "kept = {} "
                            "w = setmetatable({ dead = {}, kept = kept }, { __mode = 'v' })") == 0);
    if (collected_loading) {
        lua_setgcthreshold(L, 0);
    }
    const auto held = [L](const char* key) {
        lua_getglobal(L, "w");
        lua_pushstring(L, key);
        lua_rawget(L, -2);
        const bool there = !lua_isnil(L, -1);
        lua_pop(L, 2);
        return there;
    };
    REQUIRE(held("dead") == !collected_loading);

    sim.tick();
    CHECK_FALSE(held("dead"));
    CHECK(held("kept"));
    tick_to(sim, SimState::LUA_GC_PERIOD_TICKS - 1);
    CHECK_FALSE(held("dead"));
    CHECK(held("kept"));
}
