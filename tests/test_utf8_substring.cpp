#include <catch2/catch_test_macros.hpp>

#include "lua/engine_bindings.hpp"
#include "lua/lua_state.hpp"
#include "lua/sim_bindings.hpp"
#include "sim/sim_state.hpp"

#include <string>

using osc::lua::utf8_substring;

TEST_CASE("STR_Utf8SubString counts characters from 1", "[lua][strings]") {
    CHECK(utf8_substring("Gunship.", 1, 4) == "Guns");
    CHECK(utf8_substring("Gunship.", 5, 4) == "hip.");
    CHECK(utf8_substring("Gunship.", 5, 100) == "hip.");
    const std::string accented = std::string("a\xC3\xA9") + "b";
    CHECK(utf8_substring(accented, 2, 1) == "\xC3\xA9");
    CHECK(utf8_substring(accented, 3, 1) == "b");
    CHECK(utf8_substring("abc", 0, 2) == "ab");
    CHECK(utf8_substring("abc", 4, 1).empty());
    CHECK(utf8_substring("abc", 1, 0).empty());
}

namespace {

std::string error_of(osc::lua::LuaState& state, const char* code) {
    auto r = state.do_string(code);
    return r.ok() ? std::string() : r.error().message;
}

void check_hex(osc::lua::LuaState& state) {
    const auto itox = [&](const char* arg) {
        return error_of(state, ("error(STR_itox(" + std::string(arg) + "), 0)").c_str());
    };
    CHECK(itox("255") == "FF");
    CHECK(itox("0") == "0");
    CHECK(itox("26.9") == "1A");
    CHECK(itox("-1") == "FFFFFFFF");
    CHECK(itox("4294967296") == "80000000");
    CHECK(itox("'255'").ends_with("attempt to use as integer a string value"));
    CHECK(itox("1, 2").ends_with("expected 1 args, but got 2"));
    CHECK(itox("").ends_with("expected 1 args, but got 0"));

    const auto xtoi = [&](const char* arg) {
        return error_of(state, ("error(tostring(STR_xtoi(" + std::string(arg) + ")), 0)").c_str());
    };
    CHECK(xtoi("'1F'") == "31");
    CHECK(xtoi("'1f'") == "31");
    CHECK(xtoi("''") == "0");
    CHECK(xtoi("'FFg'") == "4080");
    CHECK(xtoi("'0x1F'") == "0");
    CHECK(xtoi("' 1F'") == "0");
    CHECK(xtoi("'FFFFFFFF'") == "-1");
    CHECK(xtoi("{}").ends_with("attempt to use as string a table value"));
    CHECK(xtoi("'1', '2'").ends_with("expected 1 args, but got 2"));
}

} // namespace

TEST_CASE("STR_itox and STR_xtoi in the sim's state follow Moho's rules", "[lua][strings]") {
    osc::lua::LuaState state;
    osc::sim::SimState sim{state.raw(), nullptr};
    osc::lua::register_sim_bindings(state, sim);
    check_hex(state);
}

TEST_CASE("STR_itox and STR_xtoi in the other states follow Moho's rules", "[lua][strings]") {
    osc::lua::LuaState state;
    osc::lua::register_blueprint_bindings(state);
    check_hex(state);
}
