#pragma once

#include <catch2/catch_test_macros.hpp>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include <string>

namespace osc::test::raw_lua {

struct Lua {
    lua_State* L = lua_open();
    Lua() {
        luaopen_base(L);
        luaopen_table(L);
        luaopen_string(L);
        lua_settop(L, 0);
    }
    ~Lua() { lua_close(L); }
    Lua(const Lua&) = delete;
    Lua& operator=(const Lua&) = delete;
    Lua(Lua&&) = delete;
    Lua& operator=(Lua&&) = delete;

    std::string run(const std::string& code) const {
        if (luaL_loadbuffer(L, code.c_str(), code.size(), "test") != 0 ||
            lua_pcall(L, 0, 0, 0) != 0) {
            std::string err = lua_tostring(L, -1);
            lua_pop(L, 1);
            return err;
        }
        return "";
    }

    void collect() const { lua_setgcthreshold(L, 0); }
    [[nodiscard]] int kb() const { return lua_getgccount(L); }

    int sweep_all(int work) const {
        int slices = 0;
        while (lua_sweepstep(L, work) == 0) {
            ++slices;
        }
        return slices;
    }

    void freeze(const char* name) const {
        lua_pushstring(L, name);
        lua_rawget(L, LUA_GLOBALSINDEX);
        REQUIRE(lua_istable(L, -1));
        lua_freeze(L, -1);
        lua_pop(L, 1);
    }
};

inline const char* kGarbage = R"(
    for i = 1, 20000 do local t = { i, i + 1, name = 'g' .. i, sub = { i } } end
)";

} // namespace osc::test::raw_lua
