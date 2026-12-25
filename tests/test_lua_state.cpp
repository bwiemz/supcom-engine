#include <catch2/catch_test_macros.hpp>
#include "blueprints/blueprint_store.hpp"
#include "core/front_end_data.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/net_lobby.hpp"
#include "lua/sim_bindings.hpp"
#include "sim/lua_sim.hpp"
#include "sim/manipulator.hpp"
#include "sim/projectile.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"
#include "ui/ui_control.hpp"
#include "vfs/mount_point.hpp"
#include "vfs/virtual_file_system.hpp"
#include "support/memory_mount.hpp"

#include <cmath>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include <stdexcept>

using namespace osc::lua;

namespace {

using osc::test::MemoryMount;

bool global_bool(lua_State* L, const char* name) {
    lua_getglobal(L, name);
    const bool value = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return value;
}

std::string global_string(lua_State* L, const char* name) {
    lua_getglobal(L, name);
    std::string value = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    return value;
}

double global_number(lua_State* L, const char* name) {
    lua_getglobal(L, name);
    double value = lua_type(L, -1) == LUA_TNUMBER ? lua_tonumber(L, -1) : 0.0;
    lua_pop(L, 1);
    return value;
}

constexpr std::string_view kNoError;

/// Run `code`: its error, or "" if none.
std::string error_of(LuaState& state, const std::string& code) {
    const auto result = state.do_string(code);
    return result.ok() ? std::string() : result.error().message;
}

bool has(const std::string& text, std::string_view part) {
    return text.find(part) != std::string::npos;
}

} // namespace

TEST_CASE("LuaState creation and basic execution", "[lua]") {
    LuaState state;
    REQUIRE(state.raw() != nullptr);

    auto result = state.do_string("x = 1 + 2");
    REQUIRE(result.ok());
}

TEST_CASE("Concatenating nothing gives the empty string", "[lua]") {
    // lua_concat(L, 0) once memcpy()d from a null pointer: undefined, and
    // fatal under the sanitizer build. table.concat of an empty table and
    // FA's string building reach it.
    lua_State* L = lua_open();
    lua_concat(L, 0);
    REQUIRE(lua_type(L, -1) == LUA_TSTRING);
    CHECK(std::string(lua_tostring(L, -1)).empty());
    lua_close(L);
}

TEST_CASE("LuaState register and call C function", "[lua]") {
    LuaState state;

    static int called = 0;
    state.register_function("test_fn", [](lua_State* L) -> int {
        called++;
        lua_pushnumber(L, 42);
        return 1;
    });

    called = 0;
    auto result = state.do_string("result = test_fn()");
    REQUIRE(result.ok());
    CHECK(called == 1);
}

namespace {
int g_probes_destroyed = 0;
struct Probe {
    std::string payload = "heap allocated so a skipped destructor leaks";
    ~Probe() { ++g_probes_destroyed; }
};
} // namespace

TEST_CASE("lua_error runs destructors of C++ objects it unwinds", "[lua]") {
    // Bindings routinely hold std::string / RAII locks when they raise a Lua
    // error. With longjmp (GCC/Clang, Lua built as C) those destructors are
    // skipped; Lua built as C++ throws an exception instead.
    LuaState state;
    state.register_function("raise_with_probe", [](lua_State* L) -> int {
        Probe probe;
        return luaL_error(L, "boom from %s", "binding");
    });
    g_probes_destroyed = 0;
    auto result = state.do_string(R"(
        ok, msg = pcall(raise_with_probe)
    )");
    REQUIRE(result.ok());
    CHECK(g_probes_destroyed == 1);
    lua_getglobal(state.raw(), "ok");
    CHECK(lua_toboolean(state.raw(), -1) == 0);
    lua_pop(state.raw(), 1);
    lua_getglobal(state.raw(), "msg");
    CHECK(std::string(lua_tostring(state.raw(), -1)).find("boom from binding") !=
          std::string::npos);
    lua_pop(state.raw(), 1);
}

TEST_CASE("C++ exceptions escaping a binding become Lua errors", "[lua]") {
    LuaState state;
    state.register_function("throw_std", [](lua_State*) -> int {
        throw std::runtime_error("binding blew up");
    });
    auto result = state.do_string(R"(
        ok, msg = pcall(throw_std)
        after = 1  -- the state is still usable
    )");
    REQUIRE(result.ok());
    lua_getglobal(state.raw(), "ok");
    CHECK(lua_toboolean(state.raw(), -1) == 0);
    lua_pop(state.raw(), 1);
    lua_getglobal(state.raw(), "msg");
    CHECK(std::string(lua_tostring(state.raw(), -1)) == "binding blew up");
    lua_pop(state.raw(), 1);
    lua_getglobal(state.raw(), "after");
    CHECK(lua_tonumber(state.raw(), -1) == 1);
    lua_pop(state.raw(), 1);
}

TEST_CASE("errors after a caught C++ exception reach the right pcall", "[lua]") {
    // The foreign-exception path must restore the error-handler chain: a
    // later error in the outer function has to land in the OUTER pcall.
    LuaState state;
    state.register_function("throw_std2", [](lua_State*) -> int {
        throw std::runtime_error("inner");
    });
    auto result = state.do_string(R"(
        outer_ok, outer_msg = pcall(function()
            local inner_ok, inner_msg = pcall(throw_std2)
            assert(not inner_ok and inner_msg == 'inner')
            error('outer', 0)
        end)
    )");
    REQUIRE(result.ok());
    lua_getglobal(state.raw(), "outer_ok");
    CHECK(lua_toboolean(state.raw(), -1) == 0);
    lua_pop(state.raw(), 1);
    lua_getglobal(state.raw(), "outer_msg");
    CHECK(std::string(lua_tostring(state.raw(), -1)) == "outer");
    lua_pop(state.raw(), 1);
}

TEST_CASE("LuaState != operator (LuaPlus patch)", "[lua]") {
    LuaState state;

    auto result = state.do_string(R"(
        x = 5
        if x != 3 then
            result = true
        else
            result = false
        end
    )");
    REQUIRE(result.ok());

    lua_getglobal(state.raw(), "result");
    CHECK(lua_toboolean(state.raw(), -1) == 1);
    lua_pop(state.raw(), 1);
}

TEST_CASE("LuaState # line comments (LuaPlus patch)", "[lua]") {
    LuaState state;

    // Retail FA's Lua uses '#' comments both on their own line and trailing
    // code; '#' inside strings must stay literal.
    auto result = state.do_string(R"(
        # full-line comment
            # indented comment
        x = 1 # trailing comment
        s = "a#b" # comment after a string containing '#'
        y = x + 1#no space before the comment
    )");
    REQUIRE(result.ok());

    lua_getglobal(state.raw(), "y");
    CHECK(lua_tonumber(state.raw(), -1) == 2);
    lua_pop(state.raw(), 1);
    lua_getglobal(state.raw(), "s");
    CHECK(std::string(lua_tostring(state.raw(), -1)) == "a#b");
    lua_pop(state.raw(), 1);
}

TEST_CASE("LuaState continue statement (LuaPlus patch)", "[lua]") {
    LuaState state;

    auto result = state.do_string(R"(
        sum = 0
        for i = 1, 10 do
            if i == 5 then continue end
            sum = sum + i
        end
    )");
    REQUIRE(result.ok());

    lua_getglobal(state.raw(), "sum");
    // Sum of 1..10 minus 5 = 55 - 5 = 50
    CHECK(lua_tonumber(state.raw(), -1) == 50);
    lua_pop(state.raw(), 1);
}

TEST_CASE("LuaState table size hints (LuaPlus patch)", "[lua]") {
    LuaState state;

    // Retail MultiEvent.lua: `{&1&1 n=0}`. Hints are discarded; the items that
    // follow must still be parsed, with or without a separator.
    auto result = state.do_string(R"(
        a = {&1&1 n=0}
        b = {&1&4 10, 20; x = 3}
        c = {&2&0}
        d = {&1&1, 7}
        total = a.n + b[1] + b[2] + b.x + table.getn(c) + d[1]
    )");
    REQUIRE(result.ok());

    lua_getglobal(state.raw(), "total");
    CHECK(lua_tonumber(state.raw(), -1) == 40);
    lua_pop(state.raw(), 1);
}

TEST_CASE("debug.allocatedsize answers each argument's bytes as LuaPlus counts them", "[lua]") {
    // FA's exe 0x0097DBC0/0x0097DAB0: each argument becomes its object's
    // size with LuaPlus's struct sizes, rounded up to 8; a value that isn't
    // an object takes 0. FAF's InternalSaveGame cuts a name over 260 bytes.
    LuaState state;
    auto result = state.do_string(R"(
        local size = debug.allocatedsize
        empty, abc, long, name240 = size('', 'abc', string.rep('x', 260), string.rep('x', 240))
        nothing, yes, number = size(nil, true, 3.5)
        count = table.getn({size(1, 2, 3)})
        no_args = table.getn({size()})
        table0, table4 = size({}, {1, 2, 3, 4})
        local a, b = 1, 2
        lua0, lua2, c0 = size(function() end, function() return a + b end, tostring)
        local co = coroutine.create(function() end)
        thread = size(co)
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    lua_State* L = state.raw();
    const auto number = [L](const char* name) {
        lua_getglobal(L, name);
        const double v = lua_tonumber(L, -1);
        lua_pop(L, 1);
        return v;
    };
    CHECK(number("empty") == 24);    // 0 + 21, rounded up
    CHECK(number("abc") == 24);      // 3 + 21
    CHECK(number("long") == 288);    // 260 + 21
    CHECK(number("name240") == 264); // over FAF's 260: a 240-character name is cut
    CHECK(number("nothing") == 0);
    CHECK(number("yes") == 0);
    CHECK(number("number") == 0);
    CHECK(number("count") == 3);
    CHECK(number("no_args") == 0);
    CHECK(number("table0") == 40); // 36, no array, the shared empty node
    CHECK(number("table4") == 72); // 36 + 8 * 4
    CHECK(number("lua0") == 32);   // 28
    CHECK(number("lua2") == 40);   // 28 + 4 * 2
    CHECK(number("c0") == 64);     // a C function: 64
    const double thread = number("thread");
    CHECK(thread > 72);
    CHECK(static_cast<long>(thread) % 8 == 0);
}

TEST_CASE("Bitwise operators bind as Moho's: one level, above * and /, left to right", "[lua]") {
    LuaState state;
    auto result = state.do_string(R"(
        a = 1 / 2 & 3 + 4
        b = 4 | 1 & 2
        c = 1 | 1 << 2
        d = 1 << 1 + 1
        e = "a" .. 1 | 2
    )");
    REQUIRE(result.ok());
    auto global = [&](const char* name) {
        lua_getglobal(state.raw(), name);
        std::string v = lua_tostring(state.raw(), -1);
        lua_pop(state.raw(), 1);
        return v;
    };
    CHECK(global("a") == "4.5");
    CHECK(global("b") == "0");
    CHECK(global("c") == "4");
    CHECK(global("d") == "3");
    CHECK(global("e") == "a3");
}

TEST_CASE("LuaState bitwise operators (LuaPlus patch)", "[lua]") {
    LuaState state;

    // Retail uses `|` (footprints.lua Caps, worldview SetRenderPass) and
    // `<<` (commandmode.lua RULEUCC_* flags); & and >> complete the set.
    auto result = state.do_string(R"(
        LAND, SEABED = 1, 4
        caps = LAND|SEABED
        flags = { Move = (1 << 0), Attack = (1 << 2), Big = 1 << 30 }
        masked = 13 & 6
        shifted = 256 >> 4
        cmp = (1 | 2) == 3
        wide = 1 << 32             -- the count wraps at 32, as x86's shift
        neg = -1 & 255             -- two's complement low byte
    )");
    REQUIRE(result.ok());

    auto num = [&](const char* name) {
        lua_getglobal(state.raw(), name);
        double v = lua_tonumber(state.raw(), -1);
        lua_pop(state.raw(), 1);
        return v;
    };
    CHECK(num("caps") == 5);
    CHECK(num("masked") == 4);
    CHECK(num("shifted") == 16);
    CHECK(num("wide") == 1);
    CHECK(num("neg") == 255);

    lua_getglobal(state.raw(), "cmp");
    CHECK(lua_toboolean(state.raw(), -1));
    lua_pop(state.raw(), 1);

    lua_getglobal(state.raw(), "flags");
    lua_pushstring(state.raw(), "Attack");
    lua_gettable(state.raw(), -2);
    CHECK(lua_tonumber(state.raw(), -1) == 4);
    lua_pop(state.raw(), 1);
    lua_pushstring(state.raw(), "Big");
    lua_gettable(state.raw(), -2);
    CHECK(lua_tonumber(state.raw(), -1) == 1073741824.0);
    lua_pop(state.raw(), 2);

    // A non-number operand is a runtime error, like arithmetic.
    CHECK_FALSE(state.do_string("x = {} | 1").ok());
    CHECK_FALSE(state.do_string("x = '5' | 2").ok());
    // Table size hints still parse after '{'.
    CHECK(state.do_string("t = {&1&1 n = 1 | 2}").ok());
}

TEST_CASE("LuaState hex literals (LuaPlus patch)", "[lua]") {
    LuaState state;

    auto result = state.do_string("x = 0xFF");
    REQUIRE(result.ok());

    lua_getglobal(state.raw(), "x");
    CHECK(lua_tonumber(state.raw(), -1) == 255);
    lua_pop(state.raw(), 1);
}

TEST_CASE("Lua arithmetic rounds each result to a float, as Moho's LuaPlus", "[lua]") {
    LuaState state;
    const auto result = state.do_string(R"(
        local tenth, fifth, nine, one, three = 0.1, 0.2, 0.9, 1, 3
        sum = tenth + fifth
        difference = one - nine
        product = tenth * three
        quotient = one / three
        past = 16777216 + one
    )");
    REQUIRE(result.ok());

    CHECK(global_number(state.raw(), "sum") == 0.30000001192092896);
    CHECK(global_number(state.raw(), "difference") == 0.10000002384185791);
    CHECK(global_number(state.raw(), "product") == 0.30000001192092896);
    CHECK(global_number(state.raw(), "quotient") == 0.3333333432674408);
    CHECK(global_number(state.raw(), "past") == 16777216);
}

TEST_CASE("A numeric for loop steps its index as a float, as Moho's", "[lua]") {
    LuaState state;
    const auto result = state.do_string(R"(
        steps, last = 0, nil
        for i = 0.1, 1, 0.1 do
            steps = steps + 1
            last = i
        end
        big_steps, big_last = 0, nil
        for i = 16777215, 16777220 do
            big_steps = big_steps + 1
            big_last = i
            if big_steps > 10 then
                break
            end
        end
    )");
    REQUIRE(result.ok());

    CHECK(global_number(state.raw(), "steps") == 9);
    CHECK(global_number(state.raw(), "last") == 0.90000009536743164);
    CHECK(global_number(state.raw(), "big_steps") == 11);
    CHECK(global_number(state.raw(), "big_last") == 16777216);
}

TEST_CASE("A number literal is the float nearest its text, as Moho's", "[lua]") {
    LuaState state;
    const auto result = state.do_string(R"(
        tenth = 0.1
        odd = 16777217
        tiny = 4e-45
        huge = 1e39
        huge_doubles = huge == huge * 2
    )");
    REQUIRE(result.ok());

    CHECK(global_number(state.raw(), "tenth") == static_cast<double>(0.1f));
    CHECK(global_number(state.raw(), "odd") == 16777216);
    CHECK(global_number(state.raw(), "tiny") == 4.2038953929744512e-45);
    CHECK(global_bool(state.raw(), "huge_doubles"));
}

TEST_CASE("A hex literal is a lower-case 0x and up to eight digits, an int32, as Moho's", "[lua]") {
    LuaState state;
    const auto result = state.do_string(R"(
        all = 0xffffffff
        top = 0x7fffffff
        sign = 0x80000000
        mixed = 0xaB
    )");
    REQUIRE(result.ok());

    CHECK(global_number(state.raw(), "all") == -1);
    CHECK(global_number(state.raw(), "top") == 2147483648.0);
    CHECK(global_number(state.raw(), "sign") == -2147483648.0);
    CHECK(global_number(state.raw(), "mixed") == 171);
    CHECK_FALSE(state.do_string("x = 0X10").ok());
    CHECK_FALSE(state.do_string("x = 0x123456789").ok());
}

TEST_CASE("A numeric string reads as MSVC8's strtod into a float, as Moho's", "[lua]") {
    LuaState state;
    const auto result = state.do_string(R"(
        tenth = tonumber("0.1")
        odd = tonumber("16777217")
        unread = tonumber("0x10") == nil and tonumber("inf") == nil and tonumber("nan") == nil
        fortran = tonumber("1d2") + tonumber("1D2")
        word = tonumber("ffffffff", 16)
        negated = -"0.1"
    )");
    REQUIRE(result.ok());

    CHECK(global_number(state.raw(), "tenth") == static_cast<double>(0.1f));
    CHECK(global_number(state.raw(), "odd") == 16777216);
    CHECK(global_bool(state.raw(), "unread"));
    CHECK(global_number(state.raw(), "fortran") == 200);
    CHECK(global_number(state.raw(), "word") == 4294967296.0);
    CHECK(global_number(state.raw(), "negated") == -static_cast<double>(0.1f));

    lua_pushstring(state.raw(), "0.1");
    CHECK(lua_tonumber(state.raw(), -1) == static_cast<double>(0.1f));
    lua_pop(state.raw(), 1);
}

TEST_CASE("lua_pushnumber hands Lua the float nearest a value, as Moho's; lua_pushdouble keeps it",
          "[lua]") {
    LuaState state;
    lua_State* L = state.raw();
    lua_pushnumber(L, 0.1);
    CHECK(lua_tonumber(L, -1) == static_cast<double>(0.1f));
    lua_pushnumber(L, 16777217.0);
    CHECK(lua_tonumber(L, -1) == 16777216);
    lua_pushdouble(L, 16777217.0);
    CHECK(lua_tonumber(L, -1) == 16777217);
    lua_pop(L, 3);
}

TEST_CASE("Bit operators wrap their shift count and give a float, as Moho's", "[lua]") {
    LuaState state;
    const auto result = state.do_string(R"(
        all = 0xffffffff & 0xffffffff
        low = 4294967040 | 0
        wrapped = 1 << 32
        wrapped_more = 1 << 33
        right = 256 >> 33
    )");
    REQUIRE(result.ok());

    CHECK(global_number(state.raw(), "all") == 4294967296.0);
    CHECK(global_number(state.raw(), "low") == 4294967040.0);
    CHECK(global_number(state.raw(), "wrapped") == 1);
    CHECK(global_number(state.raw(), "wrapped_more") == 2);
    CHECK(global_number(state.raw(), "right") == 128);
}

TEST_CASE("Values of different types order by their type, as Moho's", "[lua]") {
    LuaState state;
    lua_State* L = state.raw();
    int object = 0;
    lua_pushlightuserdata(L, &object);
    lua_setglobal(L, "light");
    lua_newuserdata(L, 4);
    lua_setglobal(L, "full");

    // Moho's tags, in order: values[1] is nil
    CHECK(error_of(state, R"(
        local values = {
            [2] = true, [3] = light, [4] = 100, [5] = '1', [6] = {}, [7] = print,
            [8] = function() end, [9] = full, [10] = coroutine.create(function() end),
        }
        local wrong = ''
        for i = 1, 10 do
            for j = 1, 10 do
                if i ~= j then
                    local a, b = values[i], values[j]
                    if (a < b) ~= (i < j) then wrong = wrong .. i .. '<' .. j .. ' ' end
                    if (a <= b) ~= (i < j) then wrong = wrong .. i .. '<=' .. j .. ' ' end
                    if (a > b) ~= (i > j) then wrong = wrong .. i .. '>' .. j .. ' ' end
                    if (a >= b) ~= (i > j) then wrong = wrong .. i .. '>=' .. j .. ' ' end
                end
            end
        end
        assert(wrong == '', wrong)
    )") == kNoError);
    CHECK(error_of(state, R"(
        local function fails() error('called') end
        local t = setmetatable({}, { __lt = fails, __le = fails })
        assert(5 < t and 5 <= t and not (t < 5) and not (t <= 5))
    )") == kNoError);
}

TEST_CASE("Values of one type compare as before", "[lua]") {
    LuaState state;
    CHECK(error_of(state, R"(
        assert(1 < 2 and not (2 < 1) and not (2 < 2) and 2 <= 2)
        assert('a' < 'b' and '10' < '9' and 'a' <= 'a' and not ('b' <= 'a'))
        local meta = { __lt = function(a, b) return a.n < b.n end }
        local one, two = setmetatable({ n = 1 }, meta), setmetatable({ n = 2 }, meta)
        assert(one < two and not (two < one) and one <= two and one <= one)
    )") == kNoError);
    CHECK(has(error_of(state, "return {} < {}"), "attempt to compare two table values"));
    CHECK(has(error_of(state, "return true <= false"), "attempt to compare two boolean values"));
    CHECK(has(error_of(state, "return nil < nil"), "attempt to compare two nil values"));
    CHECK(has(error_of(state, "return print < type"), "attempt to compare two function values"));
    CHECK(has(error_of(state, "return (function() end) <= (function() end)"),
              "attempt to compare two function values"));
}

TEST_CASE("table.sort puts nil fields first, and mixed values by type, as Moho's", "[lua]") {
    LuaState state;
    CHECK(error_of(state, R"(
        local list = { { 'c', 3 }, { 'none' }, { 'a', 1 }, { 'b', 2 } }
        table.sort(list, function(l, r) return l[2] < r[2] end)
        local order = list[1][1] .. ' ' .. list[2][1] .. ' ' .. list[3][1] .. ' ' .. list[4][1]
        assert(order == 'none a b c', order)

        local mixed = { 'b', 2, true, 'a', 1 }
        table.sort(mixed)
        assert(mixed[1] == true and mixed[2] == 1 and mixed[3] == 2)
        assert(mixed[4] == 'a' and mixed[5] == 'b')
    )") == kNoError);
}

TEST_CASE("Arithmetic and bit operators convert no string, as Moho's", "[lua]") {
    LuaState state;
    for (const char* op : {"+", "-", "*", "/", "&", "|", "<<", ">>"}) {
        INFO(op);
        const std::string define = std::string("function op(a, b) return a ") + op + " b end";
        CHECK(error_of(state, define) == kNoError);
        CHECK(error_of(state, "assert(type(op(10, 5)) == 'number')") == kNoError);
        CHECK(has(error_of(state, "op('10', 5)"),
                  "attempt to perform arithmetic on local `a' (a string value)"));
        CHECK(has(error_of(state, "op(10, '5')"),
                  "attempt to perform arithmetic on local `b' (a string value)"));
        CHECK(has(error_of(state, "op('10', {})"),
                  "attempt to perform arithmetic on local `a' (a string value)"));
        CHECK(has(error_of(state, "op({}, '5')"),
                  "attempt to perform arithmetic on local `a' (a table value)"));
    }
    CHECK(
        has(error_of(state, "return '10' + 5"), "attempt to perform arithmetic on a string value"));
}

TEST_CASE("Arithmetic and bit operators on a string try its operands' metamethods, as Moho's",
          "[lua]") {
    LuaState state;
    CHECK(error_of(state, R"(
        local function told(name)
            return function(a, b) return name .. type(a) .. type(b) end
        end
        local events = {}
        for _, name in {'__add', '__sub', '__mul', '__div', '__band', '__bor', '__bshl', '__bshr'} do
            events[name] = told(name)
        end
        local t = setmetatable({}, events)
        local function check(got, want) assert(got == want, tostring(got) .. ', not ' .. want) end
        check(t + '5', '__addtablestring')
        check(t - '5', '__subtablestring')
        check(t * '5', '__multablestring')
        check(t / '5', '__divtablestring')
        check(t & '5', '__bandtablestring')
        check(t | '5', '__bortablestring')
        check(t << 5, '__bshltablenumber')
        check(t >> '5', '__bshrtablestring')
    )") == kNoError);
}

TEST_CASE("A bit operator's metamethod may grow the stack", "[lua]") {
    LuaState state;
    CHECK(error_of(state, R"(
        local function deep(n) if n == 0 then return 0 end return 1 + deep(n - 1) end
        local t = setmetatable({}, { __bor = function(_, n) return deep(n) end })
        local before, got, after = 'before', nil, 'after'
        got = t | 1000
        assert(before == 'before' and got == 1000 and after == 'after')
    )") == kNoError);
}

TEST_CASE("Unary minus and a for limit convert a numeric string; a for's start and step do not",
          "[lua]") {
    LuaState state;
    CHECK(error_of(state, R"(
        assert(-'3' == -3)
        local steps = 0
        for i = 1, '3' do steps = steps + 1 end
        assert(steps == 3)
        steps = 0
        for i = 1, 3, 1 do steps = steps + 1 end
        assert(steps == 3)
    )") == kNoError);
    const char* error = "attempt to perform arithmetic on";
    CHECK(has(error_of(state, "for i = '1', 3 do end"), error));
    CHECK(has(error_of(state, "for i = 1, 3, '1' do end"), error));
}

TEST_CASE("^ is exclusive or, as Moho's", "[lua]") {
    LuaState state;
    CHECK(error_of(state, R"(
        local function check(got, want) assert(got == want, tostring(got) .. ', not ' .. want) end
        check(2 ^ 3, 1)
        check(5 ^ 1, 4)
        check(2.5 ^ 2, 0)
        check(2 ^ 3 ^ 2, 3)
        check(7.9 ^ 0, 7)
        check((0.5 * 9) ^ 0, 4)
        check(4294967296 ^ 5, 5)
        local less, fraction = -1, -2.5
        check(less ^ 0, 4294967296)
        check(fraction ^ 1, 4294967296)
        check(less ^ 1 ^ 1, 4294967296)
        check(-2 ^ 3, -1)
        check(2 * 5 ^ 1, 8)
    )") == kNoError);
}

TEST_CASE("^ gives what is no number to its operands' __pow, and never calls the global one",
          "[lua]") {
    LuaState state;
    CHECK(error_of(state, R"(
        local function named(name)
            local meta = {}
            meta.__pow = function(a, b)
                local function text(v) return type(v) == 'table' and v.name or tostring(v) end
                return setmetatable({ name = '(' .. text(a) .. '^' .. text(b) .. ')' }, meta)
            end
            return setmetatable({ name = name }, meta)
        end
        local a, b, c = named('a'), named('b'), named('c')
        assert((a ^ 2).name == '(a^2)' and (a ^ '2').name == '(a^2)')
        assert((a ^ b ^ c).name == '(a^(b^c))')

        local pow, calls = __pow, 0
        __pow = function() calls = calls + 1 return 0 end
        local got = 2 ^ 3
        __pow = pow
        assert(got == 1 and calls == 0)
        assert(__pow(2, 3) == 8 and math.pow(2, 3) == 8)
    )") == kNoError);
    CHECK(has(error_of(state, "return {} ^ 2"), "attempt to perform arithmetic on a table value"));
    CHECK(
        has(error_of(state, "return 2 ^ '3'"), "attempt to perform arithmetic on a string value"));
}

TEST_CASE("The base library has Moho's functions, and no xpcall", "[lua]") {
    lua_State* L = lua_open();
    luaopen_base(L);
    lua_settop(L, 0);
    const auto type_of = [L](const char* name) {
        lua_getglobal(L, name);
        const int type = lua_type(L, -1);
        lua_pop(L, 1);
        return type;
    };
    CHECK(type_of("xpcall") == LUA_TNIL);
    for (const char* name :
         {"error",  "getmetatable", "setmetatable", "getfenv",        "setfenv",    "next",
          "ipairs", "pairs",        "print",        "tonumber",       "tostring",   "type",
          "assert", "unpack",       "rawequal",     "rawget",         "rawset",     "pcall",
          "gcinfo", "loadfile",     "dofile",       "collectgarbage", "loadstring", "require"}) {
        INFO(name);
        CHECK(type_of(name) == LUA_TFUNCTION);
    }
    lua_close(L);
}

TEST_CASE("table.concat refuses a number, as Moho's", "[lua]") {
    LuaState state;
    CHECK(error_of(state, R"(
        assert(table.concat({'a', 'b', '3'}, ', ') == 'a, b, 3')
        assert(table.concat({'a', tostring(1)}) == 'a1')
        assert(table.concat({'a', 'b', 3}, '', 1, 2) == 'ab')
        assert('a' .. 1 == 'a1')
    )") == kNoError);
    CHECK(
        has(error_of(state, "return table.concat({'a', 1}, ', ')"), "table contains non-strings"));
    CHECK(has(error_of(state, "return table.concat({'a', {}})"), "table contains non-strings"));
}

TEST_CASE("math.deg, math.rad and math.pi give Moho's floats", "[lua]") {
    LuaState state;
    const auto result = state.do_string(R"(
        deg = math.deg(1)
        rad = math.rad(1)
        pi = math.pi
    )");
    REQUIRE(result.ok());

    CHECK(global_number(state.raw(), "deg") == 57.295780181884766);
    CHECK(global_number(state.raw(), "rad") == 0.01745329238474369);
    CHECK(global_number(state.raw(), "pi") == 3.1415927410125732);
}

TEST_CASE("GetSystemTimeSeconds counts from the program's start, as Moho's system timer", "[lua]") {
    LuaState state;
    osc::sim::SimState sim(state.raw(), nullptr);
    osc::ui::UIControlRegistry ui_registry;
    register_moho_bindings(state, sim);
    register_ui_bindings(state, ui_registry);

    REQUIRE(state.do_string("t = GetSystemTimeSeconds()").ok());
    const double t = global_number(state.raw(), "t");
    CHECK(t >= 0.0);
    CHECK(t < 86400.0);
}

TEST_CASE("LuaState per-type metatables (LuaPlus patch)", "[lua]") {
    LuaState state;

    // getmetatable(nil) should return a table
    auto result = state.do_string(R"(
        local mt = getmetatable(nil)
        mt_type = type(mt)
    )");
    REQUIRE(result.ok());

    lua_getglobal(state.raw(), "mt_type");
    CHECK(std::string(lua_tostring(state.raw(), -1)) == "table");
    lua_pop(state.raw(), 1);

    // Full metacleanup pattern from config.lua
    result = state.do_string(R"(
        local function metacleanup(obj)
            local name = type(obj)
            local mmt = {
                __newindex = function(_, key, _)
                    error(("Attempt to set attribute '%s' on %s"):format(tostring(key), name), 2)
                end,
            }
            setmetatable(getmetatable(obj), mmt)
        end
        metacleanup(nil)
        metacleanup(false)
        metacleanup(0)
        metacleanup('')
        cleanup_ok = true
    )");
    REQUIRE(result.ok());

    lua_getglobal(state.raw(), "cleanup_ok");
    CHECK(lua_toboolean(state.raw(), -1) == 1);
    lua_pop(state.raw(), 1);
}

TEST_CASE("LuaState table iteration without pairs()", "[lua]") {
    LuaState state;

    auto result = state.do_string(R"(
        t = {a = 1, b = 2, c = 3}
        sum = 0
        for k, v in t do
            sum = sum + v
        end
    )");
    REQUIRE(result.ok());

    lua_getglobal(state.raw(), "sum");
    CHECK(lua_tonumber(state.raw(), -1) == 6);
    lua_pop(state.raw(), 1);
}

TEST_CASE("table.getsize and table.empty are the engine's, as FAF's exe has them", "[lua]") {
    // FA-Binary-Patches section/Lua/TableFuncs.cxx: FAF's utils.lua defines
    // its own only when rawget(table, 'getsize') finds none
    LuaState state;
    auto result = state.do_string(R"(
        assert(type(rawget(table, 'getsize')) == 'function', 'no getsize')
        assert(type(rawget(table, 'empty')) == 'function', 'no empty')
        local t = {1, 2, 3, a = 1, b = false}
        t[2] = nil
        assert(table.getsize(t) == 4, 'size ' .. table.getsize(t))
        assert(table.getsize({}) == 0 and table.getsize(nil) == 0 and table.getsize(7) == 0)
        assert(table.empty({}) and table.empty(nil) and table.empty('x'))
        assert(not table.empty({false}) and not table.empty({a = 0}))
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    CHECK(result.ok());
}

TEST_CASE("MapPreview constructor returns controls for lobby preview swaps", "[lua][ui]") {
    LuaState state;
    osc::sim::SimState sim(state.raw(), nullptr);
    osc::ui::UIControlRegistry ui_registry;

    register_moho_bindings(state, sim);
    register_ui_bindings(state, ui_registry);

    auto result = state.do_string(R"(
        parent = {}
        InternalCreateGroup(parent)

        first_preview = MapPreview(parent)
        first_is_table = type(first_preview) == 'table'
        first_has_control = first_preview and first_preview._c_object != nil
        first_can_clear = first_preview and type(first_preview.ClearTexture) == 'function'
        if first_preview then
            first_preview:ClearTexture()
        end

        active_preview = MapPreview(parent)
        swapped_without_nil = active_preview != nil
        swapped_to_new_control = active_preview != first_preview
        second_has_control = active_preview and active_preview._c_object != nil
        second_can_clear = active_preview and type(active_preview.ClearTexture) == 'function'
    )");
    if (!result.ok()) {
        UNSCOPED_INFO(result.error().message);
    }
    REQUIRE(result.ok());

    lua_State* L = state.raw();
    CHECK(global_bool(L, "first_is_table"));
    CHECK(global_bool(L, "first_has_control"));
    CHECK(global_bool(L, "first_can_clear"));
    CHECK(global_bool(L, "swapped_without_nil"));
    CHECK(global_bool(L, "swapped_to_new_control"));
    CHECK(global_bool(L, "second_has_control"));
    CHECK(global_bool(L, "second_can_clear"));
    CHECK(ui_registry.count() == 4);
}

TEST_CASE("MapPreview texture state survives lobby clear and replacement", "[lua][ui]") {
    LuaState state;
    osc::sim::SimState sim(state.raw(), nullptr);
    osc::ui::UIControlRegistry ui_registry;
    osc::vfs::VirtualFileSystem vfs;
    auto mount = std::make_unique<MemoryMount>();
    mount->add("/maps/alpha/lobby/preview.dds", {'D', 'D', 'S', ' ', 'a'});
    mount->add("/maps/bravo/lobby/preview.dds", {'D', 'D', 'S', ' ', 'b'});
    vfs.mount("/", std::move(mount));
    state.set_vfs(&vfs);

    register_moho_bindings(state, sim);
    register_ui_bindings(state, ui_registry);

    auto result = state.do_string(R"(
        parent = {}
        InternalCreateGroup(parent)

        first = MapPreview(parent)
        alpha_loaded = first:SetTexture('/maps/alpha/lobby/preview.dds')
        first:ClearTexture()

        second = MapPreview(parent)
        bravo_loaded = second:SetTexture('/maps/bravo/lobby/preview.dds')
    )");
    if (!result.ok()) {
        UNSCOPED_INFO(result.error().message);
    }
    REQUIRE(result.ok());

    lua_State* L = state.raw();
    CHECK(global_bool(L, "alpha_loaded"));
    CHECK(global_bool(L, "bravo_loaded"));
    REQUIRE(ui_registry.count() == 4);
    CHECK(ui_registry.all()[2]->texture_path().empty());
    CHECK(ui_registry.all()[3]->texture_path() == "/maps/bravo/lobby/preview.dds");
}

TEST_CASE("Lobby peer methods maintain single-process peer state", "[lua][ui]") {
    LuaState state;
    osc::sim::SimState sim(state.raw(), nullptr);
    osc::ui::UIControlRegistry ui_registry;

    register_moho_bindings(state, sim);
    register_ui_bindings(state, ui_registry);

    auto result = state.do_string(R"(
        LobbyClass = {}
        for k, v in moho.lobby_methods do LobbyClass[k] = v end
        LobbyClass.__index = LobbyClass
        -- The single-player lobby's loopback ("None"; a "UDP" one is
        -- networked, M218a: test_net_lobby.cpp)
        lobby = InternalCreateLobby(LobbyClass, 'None', 6112, 16, 'Host')

        connected = lobby:ConnectToPeer('2', 'RemotePlayer', 6113)
        peers_after_connect = lobby:GetPeers()
        peer_after_connect = lobby:GetPeer('2')
        peer_name_after_connect = peer_after_connect and peer_after_connect.Name
        peer_quiet_after_connect = peer_after_connect and peer_after_connect.quiet

        disconnected = lobby:DisconnectFromPeer('2')
        peer_after_disconnect = lobby:GetPeer('2')

        lobby:ConnectToPeer('3', 'EjectedPlayer', 6114)
        ejected = lobby:EjectPeer('3')
        peer_after_eject = lobby:GetPeer('3')
    )");
    if (!result.ok()) {
        UNSCOPED_INFO(result.error().message);
    }
    REQUIRE(result.ok());

    lua_State* L = state.raw();
    CHECK(global_bool(L, "connected"));
    CHECK(global_string(L, "peer_name_after_connect") == "RemotePlayer");
    CHECK(global_number(L, "peer_quiet_after_connect") == 0.0);
    CHECK(global_bool(L, "disconnected"));
    CHECK(global_bool(L, "ejected"));

    lua_getglobal(L, "peer_after_disconnect");
    CHECK(lua_isnil(L, -1));
    lua_pop(L, 1);
    lua_getglobal(L, "peer_after_eject");
    CHECK(lua_isnil(L, -1));
    lua_pop(L, 1);
}

TEST_CASE("Lobby LaunchGame preserves lobby config for skirmish launch", "[lua][ui]") {
    LuaState state;
    osc::sim::SimState sim(state.raw(), nullptr);
    osc::ui::UIControlRegistry ui_registry;
    osc::FrontEndData front_end_data;

    register_moho_bindings(state, sim);
    register_ui_bindings(state, ui_registry);

    lua_State* L = state.raw();
    lua_pushstring(L, "__osc_front_end_data");
    lua_pushlightuserdata(L, &front_end_data);
    lua_rawset(L, LUA_REGISTRYINDEX);

    auto result = state.do_string(R"(
        LobbyClass = {}
        for k, v in moho.lobby_methods do LobbyClass[k] = v end
        LobbyClass.__index = LobbyClass
        -- The single-player lobby ("None"): a skirmish's launch
        lobby = InternalCreateLobby(LobbyClass, 'None', 6112, 16, 'Host')

        lobby:LaunchGame({
            GameOptions = {
                ScenarioFile = '/maps/SCMP_009/SCMP_009_scenario.lua',
                Victory = 'sandbox',
                UnitCap = 750,
            },
            PlayerOptions = {
                [1] = {
                    Human = true,
                    PlayerName = 'Player',
                    Faction = 1,
                    Team = 1,
                    StartSpot = 1,
                },
                [2] = {
                    Human = false,
                    PlayerName = 'AI: Turtle',
                    AIPersonality = 'turtle',
                    Faction = 2,
                    Team = 2,
                    StartSpot = 2,
                },
            },
        })

        launch_requested = false
        saved_scenario = nil
        normalized_scenario = nil
        saved_ai_personality = nil

        saved_config = GetFrontEndData('sessionConfig')
        if saved_config then
            normalized_scenario = saved_config.ScenarioFile
            if saved_config.PlayerOptions and saved_config.PlayerOptions[2] then
                saved_ai_personality = saved_config.PlayerOptions[2].AIPersonality
            end
        end
    )");
    if (!result.ok()) {
        UNSCOPED_INFO(result.error().message);
    }
    REQUIRE(result.ok());

    lua_pushstring(L, "__osc_launch_requested");
    lua_rawget(L, LUA_REGISTRYINDEX);
    CHECK(lua_toboolean(L, -1) != 0);
    lua_pop(L, 1);

    lua_pushstring(L, "__osc_launch_scenario");
    lua_rawget(L, LUA_REGISTRYINDEX);
    std::string launch_scenario = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);

    CHECK(launch_scenario == "/maps/SCMP_009/SCMP_009_scenario.lua");
    CHECK(global_string(L, "normalized_scenario") == "/maps/SCMP_009/SCMP_009_scenario.lua");
    CHECK(global_string(L, "saved_ai_personality") == "turtle");

    front_end_data.clear();
}

TEST_CASE("A discovery service starts with no games (M218b)", "[lua][ui]") {
    // Moho's methods (GetGameCount, Reset, Destroy); what it finds on a
    // network: test_net_lobby.cpp
    LuaState state;
    osc::sim::SimState sim(state.raw(), nullptr);
    osc::ui::UIControlRegistry ui_registry;

    register_moho_bindings(state, sim);
    register_ui_bindings(state, ui_registry);

    auto result = state.do_string(R"(
        DiscoveryClass = {}
        for k, v in moho.discovery_service_methods do DiscoveryClass[k] = v end
        discovery = InternalCreateDiscoveryService(DiscoveryClass)
        game_count = discovery:GetGameCount()
        discovery:Reset()
        game_count_after_reset = discovery:GetGameCount()
        discovery:Destroy()
    )");
    if (!result.ok()) {
        UNSCOPED_INFO(result.error().message);
    }
    REQUIRE(result.ok());

    lua_State* L = state.raw();
    lua_getglobal(L, "game_count");
    CHECK(lua_tonumber(L, -1) == 0);
    lua_pop(L, 1);
    lua_getglobal(L, "game_count_after_reset");
    CHECK(lua_tonumber(L, -1) == 0);
    lua_pop(L, 1);
    osc::lua::close_net_lobbies(L);
}

TEST_CASE("Front-end options persist skin layout and key binding overrides", "[lua][ui]") {
    LuaState state;
    osc::sim::SimState sim(state.raw(), nullptr);
    osc::ui::UIControlRegistry ui_registry;

    register_moho_bindings(state, sim);
    register_ui_bindings(state, ui_registry);

    auto result = state.do_string(R"(
        UIUtil.SetCurrentSkin('cybran')
        UIUtil.SetLayoutPreference('right')
        SetKeyBinding('attack', 'Q')

        selected_skin = UIUtil.GetCurrentSkin()
        selected_layout = UIUtil.GetLayoutPreference()
        key_bindings = GetKeyBindings()
        attack_binding = key_bindings.attack
    )");
    if (!result.ok()) {
        UNSCOPED_INFO(result.error().message);
    }
    REQUIRE(result.ok());

    lua_State* L = state.raw();
    CHECK(global_string(L, "selected_skin") == "cybran");
    CHECK(global_string(L, "selected_layout") == "right");
    CHECK(global_string(L, "attack_binding") == "Q");
}

TEST_CASE("Chat handlers receive lobby messages and history", "[lua][ui]") {
    LuaState state;
    osc::sim::SimState sim(state.raw(), nullptr);
    osc::ui::UIControlRegistry ui_registry;

    register_moho_bindings(state, sim);
    register_ui_bindings(state, ui_registry);

    auto result = state.do_string(R"(
        received_count = 0
        last_text = nil
        RegisterChatFunc(function(msg)
            received_count = received_count + 1
            last_text = msg.text
        end, 'test')

        SessionSendChatMessage({'1'}, {text = 'hello lobby', from = 'Player'})
        SendSystemMessage('system ready')

        history = GetChatHistory()
        history_count = table.getn(history)
        first_history_text = history[1] and history[1].text
        second_history_text = history[2] and history[2].text
    )");
    if (!result.ok()) {
        UNSCOPED_INFO(result.error().message);
    }
    REQUIRE(result.ok());

    lua_State* L = state.raw();
    lua_getglobal(L, "received_count");
    CHECK(lua_tonumber(L, -1) == 2);
    lua_pop(L, 1);
    CHECK(global_string(L, "last_text") == "system ready");
    lua_getglobal(L, "history_count");
    CHECK(lua_tonumber(L, -1) == 2);
    lua_pop(L, 1);
    CHECK(global_string(L, "first_history_text") == "hello lobby");
    CHECK(global_string(L, "second_history_text") == "system ready");
}

TEST_CASE("ReturnToLobby clears chat history before the next lobby", "[lua][ui]") {
    LuaState state;
    osc::sim::SimState sim(state.raw(), nullptr);
    osc::ui::UIControlRegistry ui_registry;

    register_moho_bindings(state, sim);
    register_ui_bindings(state, ui_registry);

    auto result = state.do_string(R"(
        SessionSendChatMessage({'1'}, {text = 'previous lobby', from = 'Player'})
        SendSystemMessage('previous system')

        ReturnToLobby()
        after_return_count = table.getn(GetChatHistory())

        SessionSendChatMessage({'1'}, {text = 'next lobby', from = 'Player'})
        next_history = GetChatHistory()
        next_count = table.getn(next_history)
        next_first_text = next_history[1] and next_history[1].text
        next_second_text = next_history[2] and next_history[2].text
    )");
    if (!result.ok()) {
        UNSCOPED_INFO(result.error().message);
    }
    REQUIRE(result.ok());

    lua_State* L = state.raw();
    lua_getglobal(L, "after_return_count");
    CHECK(lua_tonumber(L, -1) == 0);
    lua_pop(L, 1);
    lua_getglobal(L, "next_count");
    CHECK(lua_tonumber(L, -1) == 1);
    lua_pop(L, 1);
    CHECK(global_string(L, "next_first_text") == "next lobby");
    CHECK(global_string(L, "next_second_text").empty());
}

TEST_CASE("Fresh front-end boot clears stale chat history", "[lua][ui]") {
    LuaState state;
    osc::sim::SimState sim(state.raw(), nullptr);
    osc::ui::UIControlRegistry ui_registry;

    register_moho_bindings(state, sim);
    register_ui_bindings(state, ui_registry);

    auto seed_result = state.do_string(R"(
        SessionSendChatMessage({'1'}, {text = 'old boot message', from = 'Player'})
        SendSystemMessage('old boot system')
    )");
    if (!seed_result.ok()) {
        UNSCOPED_INFO(seed_result.error().message);
    }
    REQUIRE(seed_result.ok());

    register_ui_bindings(state, ui_registry);

    auto result = state.do_string(R"(
        boot_history = GetChatHistory()
        boot_history_count = table.getn(boot_history)
        boot_first_text = boot_history[1] and boot_history[1].text
    )");
    if (!result.ok()) {
        UNSCOPED_INFO(result.error().message);
    }
    REQUIRE(result.ok());

    lua_State* L = state.raw();
    lua_getglobal(L, "boot_history_count");
    CHECK(lua_tonumber(L, -1) == 0);
    lua_pop(L, 1);
    CHECK(global_string(L, "boot_first_text").empty());
}

TEST_CASE("Moho Lua: a value that is no table reads and takes fields through its type's "
          "metatable",
          "[lua][luaplus]") {
    // faf-re's luaT_gettmbyobj hands back the per-type metatable itself for
    // any value that is no table or userdata, and luaV_getnotable/settable
    // index it: reading a field of nil, a boolean, a number or a function
    // reads that metatable (nil unless a script put the field there), and
    // setting one stores it there unless config.lua's lock forbids it.
    LuaState state;
    // Retail's and FAF's Unit.lua mark a dead unit's UnitData entry false;
    // SimSync's NoteFocusArmyChanged then reads data.OwnerArmy of it.
    auto ok = state.do_string(R"(
        local dead = false
        local none = nil
        if dead.OwnerArmy ~= nil then error('boolean index') end
        if none.OwnerArmy ~= nil then error('nil index') end
        local UnitData = { [7] = false, [8] = { OwnerArmy = 2 } }
        local owners = 0
        for id, data in UnitData do
            if data.OwnerArmy == 2 then owners = owners + 1 end
        end
        if owners ~= 1 then error('owners ' .. owners) end
    )");
    INFO((ok ? std::string() : ok.error().message));
    CHECK(ok);
    // A number's field is nil: FAF's LazyVar.Destroy reads `val.Destroy` of
    // the value it held, a number for most of a control's layout.
    auto number_field = state.do_string(R"(
        local val = 5
        if val.Destroy ~= nil then error('number index') end
    )");
    INFO((number_field ? std::string() : number_field.error().message));
    CHECK(number_field);
    // A function's field is nil too: retail's ScenarioFramework.PlayDialogue
    // reads v.vid of every field of a dialogue's table, its Callback among
    // them, before it forks that callback.
    auto function_field = state.do_string(R"(
        local dialogue = { { text = 'x', vid = 'y.sfd' }, Callback = function() end }
        for k, v in dialogue do
            if v.vid == nil and type(v) ~= 'function' then error('vid of ' .. k) end
        end
    )");
    INFO((function_field ? std::string() : function_field.error().message));
    CHECK(function_field);
    // An unlocked type takes a field set on any of its values, and all of
    // them read it: retail's config.lua leaves booleans unlocked, and its
    // diplomacy.lua opens with `local parent = false; parent.Items = {}`.
    auto boolean_set = state.do_string(R"(
        local parent = false
        parent.Items = {}
        local other = true
        if type(other.Items) ~= 'table' or other.Items ~= parent.Items then
            error('Items on the boolean type')
        end
    )");
    INFO((boolean_set ? std::string() : boolean_set.error().message));
    CHECK(boolean_set);
    // config.lua's lock (its metacleanup): the type's metatable gets a
    // metatable whose __newindex errors, with config.lua's own message.
    auto locked = state.do_string(R"(
        setmetatable(getmetatable(0), { __newindex = function(_, key)
            error('Attempt to set attribute ' .. key .. ' on number', 2)
        end })
        local n = 5
        n.field = 1
    )");
    REQUIRE_FALSE(locked);
    CHECK(locked.error().message.find("Attempt to set attribute field on number") !=
          std::string::npos);
}

TEST_CASE("A Lua state's sim reads back as stored, and as none once cleared", "[lua]") {
    LuaState state;
    lua_State* L = state.raw();
    CHECK(osc::sim::get_sim(L) == nullptr);
    osc::sim::SimState sim{L, nullptr};
    osc::sim::set_sim(L, &sim);
    CHECK(osc::sim::get_sim(L) == &sim);
    // Its threads read the same sim
    lua_State* co = lua_newthread(L);
    CHECK(osc::sim::get_sim(co) == &sim);
    lua_pop(L, 1);
    // The bindings store it the same way
    register_moho_bindings(state, sim);
    CHECK(osc::sim::get_sim(L) == &sim);
    const int top = lua_gettop(L);
    osc::sim::set_sim(L, nullptr);
    CHECK(osc::sim::get_sim(L) == nullptr);
    CHECK(lua_gettop(L) == top);
}

TEST_CASE("Wave 5 hot sim bindings: cached GetBlueprint, CreateProjectile, Damage re-entrancy, "
          "PlaySound, GetPosition, and GetCurrentLayer",
          "[lua][sim]") {
    LuaState state;
    lua_State* L = state.raw();
    osc::blueprints::BlueprintStore store(L);
    osc::sim::SimState sim(L, &store);
    state.set_blueprint_store(&store);
    register_moho_bindings(state, sim);
    register_sim_bindings(state, sim);

    // Register one unit blueprint and one projectile blueprint in BlueprintStore.
    REQUIRE(state
                .do_string(R"(
        _bp_unit = { BlueprintId = 'uel0101', General = { UnitName = 'Scout' } }
        _bp_proj = {
            BlueprintId = '/projectiles/test/test_proj.bp',
            Physics = {
                PositionX = 1, PositionY = 2, PositionZ = 3,
                PositionXRange = 0, PositionYRange = 0, PositionZRange = 0,
                DirectionX = 0, DirectionY = 1, DirectionZ = 0,
                DirectionXRange = 0, DirectionYRange = 0, DirectionZRange = 0,
                InitialSpeed = 10, InitialSpeedRange = 0,
            },
        }
    )")
                .ok());
    lua_getglobal(L, "_bp_unit");
    store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
    lua_pop(L, 1);
    lua_getglobal(L, "_bp_proj");
    store.register_blueprint(L, osc::blueprints::BlueprintType::Projectile, lua_gettop(L));
    lua_pop(L, 1);

    // Advance past beat 1 so post-beat-1 blueprint and ProjectileLaunch caches activate.
    sim.tick();
    sim.tick();
    REQUIRE(sim.beat_count() >= 1);

    REQUIRE(state
                .do_string(R"(
        _test_unit_mt = {
            __index = function(_, k)
                local v = moho.unit_methods[k]
                if v ~= nil then return v end
                return moho.entity_methods[k]
            end,
        }
    )")
                .ok());

    // Spawn two units with Lua handles & OnDamage callbacks.
    auto make_unit = [&](const char* global_name, osc::sim::Vector3 pos, const char* layer) {
        auto u = std::make_unique<osc::sim::Unit>();
        u->set_blueprint_id("uel0101");
        u->set_position(pos);
        u->set_layer(layer);
        u->set_health(100.0f);
        u->set_max_health(100.0f);
        u->set_can_take_damage(true);
        u->set_collision_shape({osc::sim::CollisionShapeType::BOX, 0, 0, 0, 1.0f, 1.0f, 1.0f});
        auto* raw = u.get();
        (void)sim.entity_registry().register_entity(std::move(u));

        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, raw);
        lua_rawset(L, -3);
        lua_getglobal(L, "_test_unit_mt");
        lua_setmetatable(L, -2);
        lua_pushvalue(L, -1);
        raw->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        lua_setglobal(L, global_name);
        return raw;
    };

    auto* u1 = make_unit("u1", {10.0f, 5.0f, 20.0f}, "Land");
    auto* u2 = make_unit("u2", {12.0f, 5.0f, 20.0f}, "Seabed");
    sim.entity_registry().init_spatial_grid(256.0f, 256.0f);

    const auto res = state.do_string(R"(
        -- Cached GetBlueprint hits post-beat-1 EntityBlueprintRefCache
        local bp1 = u1:GetBlueprint()
        local bp2 = u1:GetBlueprint()
        assert(bp1 == bp2 and bp1.General.UnitName == 'Scout')

        -- Pre-interned GetCurrentLayer & SetShieldRatio
        assert(u1:GetCurrentLayer() == 'Land')
        assert(u2:GetCurrentLayer() == 'Seabed')
        u1:SetShieldRatio(0.5)
        u1:SetShieldRatio(0.5)

        -- GetPosition caches ref and updates in-place via lua_push_update_vec3_ref
        local p1 = u1:GetPosition()
        assert(p1[1] == 10 and p1[2] == 5 and p1[3] == 20)
        u1:SetPosition({ 15, 6, 25 }, true)
        local p2 = u1:GetPosition()
        assert(p1 == p2 and p2[1] == 15 and p2[2] == 6 and p2[3] == 25)

        -- PlaySound fast table reader
        u1:PlaySound({ Bank = 'TestBank', Cue = 'TestCue', LodCutoff = 'Weapon_LodCutoff' })

        -- CreateProjectile (explicit offset+dir skips blueprint launch lookup; nil uses cache)
        local pr1 = u1:CreateProjectile('/projectiles/test/test_proj.bp', 1, 0, 2, 0, 0, 1)
        local pr2 = u1:CreateProjectile('/projectiles/test/test_proj.bp')
        local pr3 = u1:CreateProjectile('/projectiles/test/test_proj.bp')
        local pr4 = u1:CreateProjectileAtBone('/projectiles/test/test_proj.bp', 0)
        assert(pr1 ~= nil and pr2 ~= nil and pr3 ~= nil and pr4 ~= nil)

        -- Retail 5-arg Damage(instigator, location, target, amount, type)
        dmg_calls = 0
        dmg_dir = nil
        u1.OnDamage = function(self, inst, amt, vec, dtype)
            dmg_calls = dmg_calls + 1
            dmg_dir = vec
            assert(dtype == 'Normal')
            -- Recursive DamageArea inside OnDamage exercises BlastScratchGuard re-entrancy
            if dmg_calls == 1 then
                DamageArea(self, self:GetPosition(), 10, 5, 'Normal', true, false)
            end
        end
        u2_hits = 0
        u2.OnDamage = function(self, inst, amt, vec, dtype)
            u2_hits = u2_hits + 1
        end
        Damage(u2, { 12, 6, 25 }, u1, 0, 'Normal')  -- early-out: zero damage
        assert(dmg_calls == 0)
        Damage(u2, { 12, 6, 25 }, u1, 10, 'Normal')
        assert(dmg_calls == 1 and dmg_dir[1] == 3 and dmg_dir[2] == 0 and dmg_dir[3] == 0)
        assert(u2_hits == 1)
    )");
    INFO((res.ok() ? std::string() : res.error().message));
    REQUIRE(res.ok());
    CHECK(u1->shield_ratio() == 0.5f);
    REQUIRE(sim.sound_requests().size() == 1);
    CHECK(sim.sound_requests()[0].bank == "TestBank");
    CHECK(sim.sound_requests()[0].cue == "TestCue");
    CHECK(sim.sound_requests()[0].lod_cutoff == "Weapon_LodCutoff");
    CHECK_FALSE(sim.sound_requests()[0].underwater);
    (void)u2;
}

TEST_CASE("CreateUnitHPR caches post-beat-1 unit classes, fuses stock weapon creation, and honors "
          "modded GetWeapon overrides",
          "[lua]") {
    LuaState state;
    lua_State* L = state.raw();
    osc::blueprints::BlueprintStore store(L);
    osc::sim::SimState sim(L, &store);
    osc::lua::register_moho_bindings(state, sim);
    osc::lua::register_sim_bindings(state, sim);
    sim.add_army("ARMY_1", "ARMY_1");

    REQUIRE(state
                .do_string(R"(
        _bp_stock = {
            BlueprintId = 'uel_stock',
            Defense = { MaxHealth = 100 },
            Weapon = { { Label = 'MainGun', Damage = 10, MaxRadius = 20, RateOfFire = 1 } },
        }
        _bp_mod = {
            BlueprintId = 'uel_mod',
            Defense = { MaxHealth = 100 },
            Weapon = { { Label = 'ModGun', Damage = 10, MaxRadius = 20, RateOfFire = 1 } },
        }
    )")
                .ok());
    lua_getglobal(L, "_bp_stock");
    store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
    lua_pop(L, 1);
    lua_getglobal(L, "_bp_mod");
    store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
    lua_pop(L, 1);
    store.expose_to_lua(L);

    // Build stock and modded unit classes in __osc_unit_script_classes.
    REQUIRE(state
                .do_string(R"(
        stock_weapon_oncreate = 0
        mod_gwc_calls = 0
        mod_gw_calls = 0
        mod_weapon_oncreate = 0

        StockWeaponCls = {}
        StockWeaponCls.__index = StockWeaponCls
        function StockWeaponCls:OnCreate() stock_weapon_oncreate = stock_weapon_oncreate + 1 end

        StockUnitCls = setmetatable({}, {
            __index = function(_, k)
                local v = moho.unit_methods[k]
                if v ~= nil then return v end
                return moho.entity_methods[k]
            end,
        })
        StockUnitCls.__index = StockUnitCls
        function StockUnitCls:GetWeaponClass(label) return StockWeaponCls end

        ModUnitCls = setmetatable({}, { __index = moho.unit_methods })
        ModUnitCls.__index = ModUnitCls
        function ModUnitCls:GetWeaponCount()
            mod_gwc_calls = mod_gwc_calls + 1
            return 1
        end
        function ModUnitCls:GetWeapon(idx)
            mod_gw_calls = mod_gw_calls + 1
            return { OnCreate = function() mod_weapon_oncreate = mod_weapon_oncreate + 1 end }
        end
    )")
                .ok());

    lua_pushstring(L, "__osc_unit_script_classes");
    lua_newtable(L);
    lua_pushstring(L, "uel_stock");
    lua_getglobal(L, "StockUnitCls");
    lua_rawset(L, -3);
    lua_pushstring(L, "uel_mod");
    lua_getglobal(L, "ModUnitCls");
    lua_rawset(L, -3);
    lua_rawset(L, LUA_REGISTRYINDEX);

    // Advance past beat 1 so UnitClassRefCache activates.
    sim.tick();
    sim.tick();
    REQUIRE(sim.beat_count() >= 1);

    const auto res = state.do_string(R"(
        local s1 = CreateUnitHPR('uel_stock', 1, 10, 0, 10, 0, 0, 0)
        local s2 = CreateUnitHPR('uel_stock', 1, 15, 0, 10, 0, 0, 0)
        assert(s1 ~= nil and s2 ~= nil)
        assert(s1.UnitId == 'uel_stock' and s2.UnitId == 'uel_stock')
        assert(s1.Layer == 'Land' and s1:GetCurrentLayer() == 'Land')
        assert(stock_weapon_oncreate == 2)
        assert(s1:GetWeapon(1).Label == 'MainGun' and s1:GetWeapon(1).unit == s1)

        -- SetAmbientSound nil fast-exit and active set/clear
        s1:SetAmbientSound(nil, nil)
        s1:SetAmbientSound({ Bank = 'B', Cue = 'C', LodCutoff = 'L' }, nil)
        s1:SetAmbientSound(nil, nil)

        -- Modded unit overriding GetWeaponCount/GetWeapon must bypass C++ weapon fast path
        local m1 = CreateUnitHPR('uel_mod', 1, 20, 0, 10, 0, 0, 0)
        assert(m1 ~= nil)
        assert(mod_gwc_calls == 1 and mod_gw_calls == 1 and mod_weapon_oncreate == 1)
    )");
    INFO((res.ok() ? std::string() : res.error().message));
    REQUIRE(res.ok());
}

TEST_CASE("Lua sandbox refuses binary bytecode chunks and removes string.dump", "[lua][security]") {
    LuaState state;
    // string.dump is disabled
    REQUIRE(state.do_string("assert(string.dump == nil)").ok());

    // Precompiled Lua bytecode signature ("\x1bLua...") is rejected cleanly
    const char bad_chunk[] = "\x1bLua\x50\x00\x01\x04\x04\x04\x06\x08";
    auto res = state.do_buffer(bad_chunk, sizeof(bad_chunk) - 1, "=malicious");
    CHECK_FALSE(res.ok());

    // Script-facing loadstring also rejects bytecode cleanly inside pcall
    REQUIRE(state
                .do_string(R"(
        local fn, err = loadstring('\027Lua\080\000\001\004\004\004\006\008')
        assert(fn == nil and type(err) == 'string')
    )")
                .ok());
}

TEST_CASE("Lua retains EXTRA_STACK margin after caught errors", "[lua][security]") {
    LuaState state;
    // Repeated caught errors followed by deep calls must keep stack safety margin intact
    REQUIRE(state
                .do_string(R"(
        for i = 1, 50 do
            local ok = pcall(function() error('boom') end)
            assert(not ok)
        end
        local function sum(n)
            if n <= 0 then return 0 end
            return n + sum(n - 1)
        end
        assert(sum(100) == 5050)
    )")
                .ok());
}

TEST_CASE("Every NaN makes the same string", "[lua]") {
    LuaState state;
    lua_State* L = state.raw();
    lua_pushnumber(L, std::copysign(std::nan("0x1234"), 1.0));
    lua_setglobal(L, "plus");
    lua_pushnumber(L, std::copysign(std::nan("0x1234"), -1.0));
    lua_setglobal(L, "minus");
    const auto result = state.do_string(R"(
        local zero = 0
        local nans = {zero / zero, -(zero / zero), plus, minus}
        local formats = {'%s', '%e', '%E', '%f', '%g', '%G', '%.3f', '%+08.2f', '%6.1f', '%-6g'}
        local lines = {}
        for i = 1, table.getn(nans) do
            local n = nans[i]
            local out = {tostring(n), n .. ''}
            for f = 1, table.getn(formats) do
                table.insert(out, '[' .. string.format(formats[f], n) .. ']')
            end
            lines[i] = table.concat(out, ' ')
        end
        first, second, third, fourth = lines[1], lines[2], lines[3], lines[4]

        local one = 1
        others = table.concat({tostring(one / zero), tostring(-one / zero),
                               string.format('%f %G %+.2f', one / zero, -one / zero, one / zero),
                               tostring(one / 4), tostring(-zero),
                               string.format('%5.1f', 2.5)}, ' ')
    )");
    REQUIRE(result.ok());

    const std::string expected = "nan nan [nan] [nan] [nan] [nan] [nan] [nan] [nan] [     nan] "
                                 "[   nan] [nan   ]";
    const auto line = [L](const char* name) {
        lua_getglobal(L, name);
        std::string out(lua_tostring(L, -1), lua_strlen(L, -1));
        lua_pop(L, 1);
        return out;
    };
    for (const char* name : {"first", "second", "third", "fourth"}) {
        CHECK(line(name) == expected);
    }
    CHECK(global_string(L, "others") == "inf -inf inf -INF +inf 0.25 -0   2.5");
}

TEST_CASE("string.format makes integers of any number as the original's runtime does", "[lua]") {
    LuaState state;
    lua_State* L = state.raw();
    REQUIRE(state
                .do_string(R"(
        local zero = 0
        local nan, inf = zero / zero, 1 / zero
        local signed = {nan, -nan, inf, -inf, 2147483648, -2147483649, -2147483648, 2147483520, -3.75}
        local unsigned = {nan, -nan, inf, -inf, -1, -3.75, 4294967808, 9223372036854775808,
                          -9223372036854775808, 255}
        local out = {}
        for i = 1, table.getn(signed) do
            table.insert(out, string.format('%d', signed[i]))
        end
        ints = table.concat(out, ' ')
        out = {}
        for i = 1, table.getn(unsigned) do
            table.insert(out, string.format('%x', unsigned[i]))
        end
        hex = table.concat(out, ' ')
        mixed = string.format('[%c%c] %i %u %o %X', nan, 65, inf, -1, -1, 255)
    )")
                .ok());
    CHECK(global_string(L, "ints") ==
          "-2147483648 -2147483648 -2147483648 -2147483648 -2147483648 -2147483648 -2147483648 "
          "2147483520 -3");
    CHECK(global_string(L, "hex") == "0 0 0 0 ffffffff fffffffd 200 0 0 ff");
    CHECK(global_string(L, "mixed") == "[A] -2147483648 4294967295 37777777777 FF");
}
