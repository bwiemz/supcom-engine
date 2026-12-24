#pragma once

#include <catch2/catch_test_macros.hpp>

#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_sync.hpp"
#include "lua/user_bindings.hpp"
#include "renderer/input_handler.hpp"
#include "sim/sim_state.hpp"

extern "C" {
#include <lua.h>
}

#include <ostream>

namespace osc::test {

struct Cost {
    float mass;
    float energy;
    bool operator==(const Cost&) const = default;
    friend std::ostream& operator<<(std::ostream& out, const Cost& c) {
        return out << c.mass << " mass, " << c.energy << " energy";
    }
};

/// A UI state keeps its capture for a whole tick, so each call has its own.
inline Cost requested(sim::SimState& sim, sim::EntityId id) {
    lua::LuaState ui;
    lua::register_moho_bindings(ui, sim);
    lua::register_user_bindings(ui);
    renderer::InputHandler input;
    input.set_selected({id});
    lua_State* L = ui.raw();
    lua_pushstring(L, "__osc_input_handler");
    lua_pushlightuserdata(L, &input);
    lua_rawset(L, LUA_REGISTRYINDEX);
    lua::push_units_for_ui(L, {id});
    lua_setglobal(L, "units");
    auto result = ui.do_string("local d, r = units[1]:GetEconData(), GetRolloverInfo() "
                               "return d.massRequested, d.energyRequested, "
                               "r.massRequested, r.energyRequested");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    const auto at = [L](int i) { return static_cast<float>(lua_tonumber(L, i)); };
    const Cost data{at(-4), at(-3)};
    CHECK(Cost{at(-2), at(-1)} == data);
    return data;
}

} // namespace osc::test
