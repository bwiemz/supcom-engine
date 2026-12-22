#include "lua/lobby_wire.hpp"

#include <spdlog/spdlog.h>

#include <cstddef>
#include <cstdint>
#include <vector>

extern "C" {
#include <lua.h>
}

namespace {

struct LuaFuzzState {
    lua_State* L = lua_open();
    ~LuaFuzzState() {
        if (L) lua_close(L);
    }
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static const bool silenced = []() {
        spdlog::set_level(spdlog::level::off);
        return true;
    }();
    (void)silenced;

    static LuaFuzzState state;
    lua_State* L = state.L;
    lua_settop(L, 0);

    std::vector<osc::u8> bytes(data, data + size);
    if (osc::lua::push_lobby_value(L, bytes)) {
        (void)osc::lua::encode_lobby_value(L, -1);
    }
    lua_settop(L, 0);
    return 0;
}
