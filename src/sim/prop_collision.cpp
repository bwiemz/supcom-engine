#include "sim/prop_collision.hpp"
#include "core/test_status.hpp"
#include "sim/prop.hpp"
#include "sim/unit.hpp"

extern "C" {
#include <lua.h>
}

#include <spdlog/spdlog.h>

#include <string>

namespace osc::sim {

void call_prop_on_collision(lua_State* L, Prop& prop, const Unit& unit, const Vector3& normal,
                            f32 depth) {
    if (prop.lua_table_ref() < 0) {
        return;
    }
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, prop.lua_table_ref());
    const int self = lua_gettop(L);
    lua_pushstring(L, "OnCollision");
    lua_gettable(L, self);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, self);
        if (unit.lua_table_ref() >= 0) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, unit.lua_table_ref());
        } else {
            lua_pushnil(L);
        }
        lua_pushnumber(L, normal.x);
        lua_pushnumber(L, normal.y);
        lua_pushnumber(L, normal.z);
        lua_pushnumber(L, depth);
        if (lua_pcall(L, 6, 0, 0) != 0) {
            const char* err = lua_tostring(L, -1);
            const std::string message =
                std::string("OnCollision error: ") + (err ? err : "(unknown)");
            spdlog::warn("{}", message);
            if (test_status::count_lua_failures()) {
                test_status::record_failure(message);
            }
        }
    }
    lua_settop(L, top);
}

} // namespace osc::sim
