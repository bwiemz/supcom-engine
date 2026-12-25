// How the Lua states keep their values: eight bytes each (a double, or a
// tagged pointer in the space of its NaNs), tables whose nodes' chain links
// sit after the nodes, and small blocks on a state's own pages. A script must
// see none of it.

#include <catch2/catch_test_macros.hpp>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include <lhost.h>
#include <lobject.h>
#include <lslab.h>
#include <lstate.h>
#include <ltable.h>

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr std::string_view kNoError; ///< what Lua::run gives for code that ran

struct Lua {
    lua_State* L = lua_open();
    Lua() {
        luaopen_base(L);
        luaopen_table(L);
        luaopen_string(L);
        luaopen_math(L);
        lua_settop(L, 0);
    }
    ~Lua() { lua_close(L); }
    Lua(const Lua&) = delete;
    Lua& operator=(const Lua&) = delete;
    Lua(Lua&&) = delete;
    Lua& operator=(Lua&&) = delete;

    /// Run `code`; its error, or "" if none.
    std::string run(const std::string& code) const {
        if (luaL_loadbuffer(L, code.c_str(), code.size(), "test") != 0 ||
            lua_pcall(L, 0, 0, 0) != 0) {
            std::string err = lua_tostring(L, -1);
            lua_pop(L, 1);
            return err;
        }
        return "";
    }
};

} // namespace

TEST_CASE("Every NaN is a number to Lua, whatever its bits", "[lua_values]") {
    const Lua lua;
    lua_State* L = lua.L;
    // Bits a tag would have, and ones a NaN of the machine's may have
    for (const uint64_t bits :
         {0x7FF8000000000000ull, 0xFFF8000000000000ull, 0x7FF0000000000001ull,
          0xFFF9000000000001ull, 0xFFFA00001234ABCDull, 0xFFFB000000000010ull,
          0xFFFC000000000010ull, 0xFFFFFFFFFFFFFFFFull, 0x7FFFFFFFFFFFFFFFull}) {
        INFO("bits " << std::hex << bits);
        lua_pushnumber(L, std::bit_cast<double>(bits));
        CHECK(lua_type(L, -1) == LUA_TNUMBER);
        CHECK(std::isnan(lua_tonumber(L, -1)));
        CHECK(lua_rawequal(L, -1, -1) == 0);
        lua_setglobal(L, "n");
        CHECK(lua.run("assert(type(n) == 'number' and n ~= n)\n"
                      "local m = -n assert(type(m) == 'number' and m ~= m)\n"
                      "m = n + 1 assert(type(m) == 'number' and m ~= m)\n"
                      "local t = { n } assert(type(t[1]) == 'number')\n"
                      "assert(not pcall(function() t[n] = 1 end))\n"
                      "assert(t[n] == nil)") == kNoError);
    }
    CHECK(lua.run("local a = 0/0 assert(type(a) == 'number' and a ~= a)\n"
                  "local b = -(0/0) assert(type(b) == 'number' and b ~= b)\n"
                  "local i = 1/0 assert(type(i) == 'number' and i > 3e38 and -i < -3e38)\n"
                  "local c = i - i assert(type(c) == 'number' and c ~= c)\n"
                  "local d = i * 0 assert(type(d) == 'number' and d ~= d)\n"
                  "assert(type(math.sqrt(-1)) == 'number')") == kNoError);
}

TEST_CASE("Numbers are floats, kept to the bit, and the two zeros are one key", "[lua_values]") {
    const Lua lua;
    lua_State* L = lua.L;
    // (Moho's lua_Number is a float: this one holds a float's value in a double.)
    using Float = std::numeric_limits<float>;
    for (const float n : {0.0f, -0.0f, 1.0f, -1.0f, 0.1f, -0.3f, 16777216.0f, Float::denorm_min(),
                          -Float::denorm_min(), Float::min(), Float::max(), Float::lowest(),
                          Float::infinity(), -Float::infinity()}) {
        lua_pushnumber(L, n);
        CHECK(lua_type(L, -1) == LUA_TNUMBER);
        CHECK(std::bit_cast<uint64_t>(lua_tonumber(L, -1)) ==
              std::bit_cast<uint64_t>(static_cast<double>(n)));
        lua_pop(L, 1);
    }
    CHECK(lua.run("local z = 0 local m = -z\n"
                  "assert(z == m and 1/m < 0)\n"
                  "local t = { [z] = 'a' } assert(t[m] == 'a')\n"
                  "t[m] = 'b' assert(t[0] == 'b')\n"
                  "local n = 0 for _ in pairs(t) do n = n + 1 end assert(n == 1)") == kNoError);
}

TEST_CASE("The kinds of value stay apart", "[lua_values]") {
    const Lua lua;
    lua_State* L = lua.L;
    lua_pushnil(L);
    lua_pushboolean(L, 0);
    lua_pushboolean(L, 1);
    lua_pushnumber(L, 0);
    lua_pushlightuserdata(L, nullptr);
    lua_pushstring(L, "");
    lua_newtable(L);
    lua_newuserdata(L, 8);
    const int kinds[] = {LUA_TNIL,           LUA_TBOOLEAN, LUA_TBOOLEAN, LUA_TNUMBER,
                         LUA_TLIGHTUSERDATA, LUA_TSTRING,  LUA_TTABLE,   LUA_TUSERDATA};
    for (int i = 0; i < 8; ++i) {
        CHECK(lua_type(L, i + 1) == kinds[i]);
        for (int j = 0; j < 8; ++j) {
            CHECK((lua_rawequal(L, i + 1, j + 1) != 0) == (i == j));
        }
    }
    CHECK(lua_toboolean(L, 2) == 0);
    CHECK(lua_toboolean(L, 3) == 1);
    CHECK(lua_toboolean(L, 4) == 1); // 0 is true in Lua
}

TEST_CASE("Light userdata keep their address, at either end of memory", "[lua_values]") {
    const Lua lua;
    lua_State* L = lua.L;
    for (const intptr_t at :
         {intptr_t{0}, intptr_t{1}, intptr_t{0x7FFFFFFFFFFF}, intptr_t{0x800000000000},
          intptr_t{0x800000001000}, intptr_t{0xFFFFFFFFFFFE}, intptr_t{0xFFFFFFFFFFFF},
          intptr_t{0x123456789ABC}}) {
        // NOLINTNEXTLINE(performance-no-int-to-ptr): addresses no object has are the test
        void* const p = reinterpret_cast<void*>(at);
        lua_pushlightuserdata(L, p);
        CHECK(lua_islightuserdata(L, -1));
        CHECK(lua_touserdata(L, -1) == p);
        lua_newtable(L);
        lua_pushvalue(L, -2);
        lua_pushnumber(L, 7);
        lua_rawset(L, -3);
        lua_pushlightuserdata(L, p);
        lua_rawget(L, -2);
        CHECK(lua_tonumber(L, -1) == 7);
        lua_settop(L, 0);
    }
}

TEST_CASE("Tables of every size find their keys, whatever their links' width", "[lua_values]") {
    const Lua lua;
    // Links are 1 byte to 256 nodes, 2 to 65,536 and 4 above
    for (const int n : {1, 3, 4, 200, 256, 257, 1000, 65536, 65537, 140000}) {
        INFO(n << " keys");
        lua_pushnumber(lua.L, n);
        lua_setglobal(lua.L, "n");
        CHECK(lua.run("local t = {}\n"
                      "for i = 1, n do t['k' .. i] = i end\n"
                      "for i = 1, n do assert(t['k' .. i] == i) end\n"
                      "assert(t.k0 == nil and t[n] == nil)\n"
                      "local c = 0\n"
                      "for k, v in pairs(t) do assert(k == 'k' .. v) c = c + 1 end\n"
                      "assert(c == n)\n"
                      // half go while it is walked, and new ones take their places
                      "for k, v in pairs(t) do if math.mod(v, 2) == 0 then t[k] = nil end end\n"
                      "for i = 1, n do assert(t['k' .. i] == (math.mod(i, 2) == 1 and i or nil)) "
                      "end\n"
                      "for i = 2, n, 2 do t['j' .. i] = i end\n"
                      "for i = 2, n, 2 do assert(t['j' .. i] == i and t['k' .. i] == nil) end\n"
                      "for i = 1, n, 2 do assert(t['k' .. i] == i) end") == kNoError);
    }
}

TEST_CASE("pairs visits number keys in the original game's order", "[lua_values]") {
    const Lua lua;
    CHECK(lua.run("local t = {}\n"
                  "for _, k in ipairs({0.5, 1.5, -1, 100000, 3, 2, 1, 2.5, 1e10, -0.25}) do\n"
                  "    t[k] = true\n"
                  "end\n"
                  "local s = ''\n"
                  "for k in pairs(t) do s = s .. k .. ' ' end\n"
                  "assert(s == '1 2 3 -1 10000000000 1.5 2.5 -0.25 100000 0.5 ', s)") == kNoError);
}

TEST_CASE("pairs visits a table's array part in its keys' order", "[lua_values]") {
    const Lua lua;
    CHECK(lua.run("local t = {}\n"
                  "for i = 1, 100 do t[i] = i end\n"
                  "t[0.5] = 'half' t[-7] = 'less'\n"
                  "local last = 0\n"
                  "for k, v in pairs(t) do\n"
                  "    if last < 100 then assert(k == last + 1 and v == k) last = k end\n"
                  "end\n"
                  "assert(last == 100 and t[0.5] == 'half' and t[-7] == 'less')") == kNoError);
}

TEST_CASE("A number no float equals shares the bucket of the float nearest it", "[lua_values]") {
    const Lua lua;
    lua_State* L = lua.L;
    constexpr double kFloat = 16777216.0;
    constexpr double kBetween = 16777217.0;
    lua_newtable(L);
    for (int i = 1; i <= 20; ++i) {
        lua_pushnumber(L, i + 0.5);
        lua_pushboolean(L, 1);
        lua_rawset(L, -3);
    }
    lua_pushdouble(L, kFloat);
    lua_pushstring(L, "float");
    lua_rawset(L, -3);
    lua_pushdouble(L, kBetween);
    lua_pushstring(L, "between");
    lua_rawset(L, -3);

    const auto* t = static_cast<const Table*>(lua_topointer(L, -1));
    TObject on_float;
    TObject between;
    setnvalue(&on_float, kFloat);
    setnvalue(&between, kBetween);
    CHECK(luaH_mainposition(t, &on_float) == luaH_mainposition(t, &between));
    lua_pushdouble(L, kFloat);
    lua_rawget(L, -2);
    CHECK(std::string(lua_tostring(L, -1)) == "float");
    lua_pop(L, 1);
    lua_pushdouble(L, kBetween);
    lua_rawget(L, -2);
    CHECK(std::string(lua_tostring(L, -1)) == "between");
    lua_pop(L, 2);
}

TEST_CASE("Keys of every kind share one table", "[lua_values]") {
    const Lua lua;
    CHECK(lua.run(R"(
        local t, keys = {}, {}
        for i = 1, 300 do
            table.insert(keys, i + 0.5)
            table.insert(keys, -i)
            table.insert(keys, 'x' .. i)
            table.insert(keys, {})
            table.insert(keys, function() return i end)
        end
        table.insert(keys, true)
        table.insert(keys, false)
        for i, k in ipairs(keys) do t[k] = i end
        for i, k in ipairs(keys) do assert(t[k] == i) end
        local seen = 0
        for k, i in pairs(t) do assert(keys[i] == k) seen = seen + 1 end
        assert(seen == table.getn(keys))
        for i, k in ipairs(keys) do t[k] = nil end
        assert(next(t) == nil)
    )") == kNoError);
}

TEST_CASE("A state's allocator gives blocks that do not overlap, and takes them back",
          "[lua_values]") {
    Slab* slab = luaA_new();
    REQUIRE(slab != nullptr);
    struct Block {
        unsigned char* at;
        size_t size;
        unsigned char fill;
    };
    std::vector<Block> blocks;
    const auto fill = [&] {
        for (size_t round = 0; round < 40; ++round) {
            for (size_t size = 1; size <= SLAB_MAX; size += 1 + size / 9) {
                auto* at = static_cast<unsigned char*>(luaA_alloc(slab, size));
                REQUIRE(at != nullptr);
                REQUIRE(reinterpret_cast<uintptr_t>(at) % 8 == 0);
                const auto value = static_cast<unsigned char>(blocks.size() * 31 + 7);
                std::memset(at, value, size);
                blocks.push_back({at, size, value});
            }
        }
    };
    const auto intact = [](const Block& b) {
        for (size_t i = 0; i < b.size; ++i) {
            if (b.at[i] != b.fill) return false;
        }
        return true;
    };
    fill();
    const size_t reserved = luaA_reserved(slab);
    // Every other block goes and comes back
    std::vector<Block> kept;
    for (size_t i = 0; i < blocks.size(); ++i) {
        REQUIRE(intact(blocks[i]));
        if (i % 2 == 0) kept.push_back(blocks[i]);
        else luaA_free(slab, blocks[i].at, blocks[i].size);
    }
    for (const Block& b : kept) REQUIRE(intact(b));
    for (const Block& b : kept) luaA_free(slab, b.at, b.size);
    blocks.clear();
    // All free: the same blocks again take no more memory
    fill();
    CHECK(luaA_reserved(slab) == reserved);
    std::set<unsigned char*> distinct;
    for (const Block& b : blocks) {
        CHECK(intact(b));
        distinct.insert(b.at);
        luaA_free(slab, b.at, b.size);
    }
    CHECK(distinct.size() == blocks.size());
    luaA_delete(slab);
}

TEST_CASE("A block's class decides whether it does for another size", "[lua_values]") {
    // (Under a sanitizer the blocks are malloc's, and none does for another.)
    CHECK(luaA_fits(9, 16) == luaA_fits(8, 8));
    CHECK_FALSE(luaA_fits(8, 9));
    CHECK_FALSE(luaA_fits(SLAB_MAX, SLAB_MAX + 1));
}

TEST_CASE("A finished coroutine gives back its stack and leaves its closures whole",
          "[lua_values]") {
    const Lua lua;
    lua_State* L = lua.L;
    CHECK(lua.run(R"(
        function body()
            local count = 10
            get = function() return count end
            add = function(n) count = count + n end
            local function deep(n) if n == 0 then return 0 end return 1 + deep(n - 1) end
            assert(deep(150) == 150)
            coroutine.yield()
            count = count + 1
        end
    )") == kNoError);
    lua_State* co = lua_newthread(L);
    lua_pushstring(co, "body");
    lua_rawget(co, LUA_GLOBALSINDEX);
    REQUIRE(lua_resume(co, 0) == 0);
    REQUIRE(lua_resume(co, 0) == 0); // to its end

    const int before = co->stacksize;
    lua_retirethread(co);
    CHECK(co->stacksize < before);
    CHECK(lua_gettop(co) == 0);
    // The locals its closures share live on, and are still shared
    CHECK(lua.run("assert(get() == 11) add(5) assert(get() == 16)") == kNoError);
    // Resuming it is an error, not a crash
    CHECK(lua_resume(co, 0) != 0);
    lua_setgcthreshold(L, 0);
    CHECK(lua.run("assert(get() == 16)") == kNoError);
}

TEST_CASE("One that ended in an error can be retired too", "[lua_values]") {
    const Lua lua;
    lua_State* L = lua.L;
    CHECK(lua.run("function body() local t = { 1 } keep = function() return t[1] end "
                  "error('no') end") == kNoError);
    lua_State* co = lua_newthread(L);
    lua_pushstring(co, "body");
    lua_rawget(co, LUA_GLOBALSINDEX);
    REQUIRE(lua_resume(co, 0) != 0);
    lua_retirethread(co);
    lua_pop(L, 1); // the thread goes, its closures stay
    lua_setgcthreshold(L, 0);
    CHECK(lua.run("assert(keep() == 1)") == kNoError);
}
