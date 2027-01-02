#pragma once

extern "C" {
#include <lua.h>
}

namespace osc::test {

struct LuaGuard {
    lua_State* L = lua_open();
    LuaGuard() = default;
    ~LuaGuard() { lua_close(L); }
    LuaGuard(const LuaGuard&) = delete;
    LuaGuard& operator=(const LuaGuard&) = delete;
};

} // namespace osc::test
