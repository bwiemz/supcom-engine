#pragma once

#include "lua/lua_state.hpp"

extern "C" {
#include <lua.h>
}

#include <string>
#include <string_view>

namespace osc::test {

inline std::string error_of(lua::LuaState& state, std::string_view code) {
    auto r = state.do_string(code);
    return r.ok() ? std::string() : r.error().message;
}

inline std::string global_string(lua_State* L, const char* name) {
    lua_getglobal(L, name);
    std::string value = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    return value;
}

inline std::string global_text(lua_State* L, const char* name) {
    lua_getglobal(L, name);
    const char* s = lua_tostring(L, -1);
    std::string value = s ? s : "";
    lua_pop(L, 1);
    return value;
}

inline double global_number(lua_State* L, const char* name, double missing = 0.0) {
    lua_getglobal(L, name);
    const double value = lua_type(L, -1) == LUA_TNUMBER ? lua_tonumber(L, -1) : missing;
    lua_pop(L, 1);
    return value;
}

} // namespace osc::test
