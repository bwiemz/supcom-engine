// The sim's Lua collections (M224g): a lazy sweep, and frozen tables. What a
// program can see must not change -- values stay, garbage goes, weak tables
// clear as before -- whatever the collector skips or leaves for later.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "core/worker_pool.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include <lgc.h>
#include <lhost.h>
#include <llimits.h>
#include <lslab.h>
#include <lstate.h>
#include <lstring.h>
#include <ltable.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace {

/// The slots of a table's array part.
int array_size(const Table* t) {
    // NOLINTNEXTLINE(bugprone-casting-through-void): lobject.h's macro, for C
    return sizearray(t);
}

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

    void collect() const { lua_setgcthreshold(L, 0); }
    [[nodiscard]] int kb() const { return lua_getgccount(L); }

    /// Sweep to the end, in slices of `work`: how many slices it took.
    int sweep_all(int work) const {
        int slices = 0;
        while (lua_sweepstep(L, work) == 0) ++slices;
        return slices;
    }

    /// Freeze the global `name`.
    void freeze(const char* name) const {
        lua_pushstring(L, name);
        lua_rawget(L, LUA_GLOBALSINDEX);
        REQUIRE(lua_istable(L, -1));
        lua_freeze(L, -1);
        lua_pop(L, 1);
    }
};

/// Garbage: `n` tables with a few fields, dropped at once.
const char* kGarbage = R"(
    for i = 1, 20000 do local t = { i, i + 1, name = 'g' .. i, sub = { i } } end
)";

} // namespace

TEST_CASE("A lazy sweep frees garbage over its slices, and keeps what lives", "[lua_gc]") {
    Lua lua;
    lua_setlazysweep(lua.L, 1);
    REQUIRE(lua.run(R"(
        live = {}
        for i = 1, 5000 do live[i] = { value = i, name = 'live' .. i } end
    )")
                .empty());
    REQUIRE(lua.run(kGarbage).empty());
    const int before = lua.kb();
    lua.collect(); // marks; the sweep is left for the slices
    // Nothing is freed yet but userdata and strings: the tables' garbage is
    // still counted
    CHECK(lua.kb() > before / 2);
    // Objects made while it sweeps are the new list's: never swept by it
    REQUIRE(lua.run("fresh = {}; for i = 1, 3000 do fresh[i] = { i } end").empty());
    const int slices = lua.sweep_all(1000);
    CHECK(slices > 5); // it took many slices
    CHECK(lua.kb() < before / 2);
    REQUIRE(lua.run(R"(
        for i = 1, 5000 do
            assert(live[i].value == i and live[i].name == 'live' .. i)
        end
        for i = 1, 3000 do assert(fresh[i][1] == i) end
    )")
                .empty());
    // And the next collections go on as usual
    lua.collect();
    lua.sweep_all(1 << 20);
    lua.collect();
    REQUIRE(lua.run("for i = 1, 5000 do assert(live[i].value == i) end").empty());
}

TEST_CASE("A collection during a lazy sweep ends the sweep first", "[lua_gc]") {
    Lua lua;
    lua_setlazysweep(lua.L, 1);
    REQUIRE(lua.run("keep = {}; for i = 1, 2000 do keep[i] = { i } end").empty());
    REQUIRE(lua.run(kGarbage).empty());
    lua.collect();
    CHECK(lua_sweepstep(lua.L, 10) == 0); // a sweep under way
    REQUIRE(lua.run(kGarbage).empty());
    lua.collect(); // ends it, then collects again
    lua.sweep_all(1 << 20);
    REQUIRE(lua.run("for i = 1, 2000 do assert(keep[i][1] == i) end").empty());
    // Turning it off ends the sweep too
    REQUIRE(lua.run(kGarbage).empty());
    lua.collect();
    lua_setlazysweep(lua.L, 0);
    CHECK(lua_sweepstep(lua.L, 1) == 1); // none under way
}

TEST_CASE("Closing a state in the middle of a lazy sweep frees everything", "[lua_gc]") {
    // (Under ASan and LeakSanitizer, a leak or a double free fails this)
    lua_State* L = lua_open();
    luaopen_base(L);
    lua_setlazysweep(L, 1);
    const char* code = "t = {}; for i = 1, 10000 do t[i] = { i } end; t = nil";
    REQUIRE(luaL_loadbuffer(L, code, std::string(code).size(), "c") == 0);
    REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
    lua_setgcthreshold(L, 0);
    CHECK(lua_sweepstep(L, 10) == 0);
    lua_close(L);
}

TEST_CASE("A state that collects only when told never collects on its own", "[lua_gc]") {
    Lua lua;
    lua_setmanualgc(lua.L, 1);
    const int before = lua.kb();
    REQUIRE(lua.run(kGarbage).empty());
    const int one = lua.kb() - before;
    for (int i = 0; i < 4; ++i) REQUIRE(lua.run(kGarbage).empty());
    // Lua would have collected each time its heap doubled. (The first round made the strings
    // too, which the others find made: a round after it adds some two thirds of `one`.)
    CHECK(lua.kb() - before >= 3 * one);
    lua.collect(); // when told, it does
    CHECK(lua.kb() - before < one);
    // So too after a lazily swept collection
    lua_setlazysweep(lua.L, 1);
    REQUIRE(lua.run(kGarbage).empty());
    lua.collect();
    lua.sweep_all(1000);
    const int swept = lua.kb();
    for (int i = 0; i < 4; ++i) REQUIRE(lua.run(kGarbage).empty());
    CHECK(lua.kb() - swept >= 3 * one);
    // Turned off, it collects on its own again
    lua_setmanualgc(lua.L, 0);
    lua.collect();
    lua.sweep_all(1 << 20);
    const int off = lua.kb();
    for (int i = 0; i < 4; ++i) {
        REQUIRE(lua.run(kGarbage).empty());
        lua.sweep_all(1 << 20);
    }
    CHECK(lua.kb() - off < 3 * one);
}

TEST_CASE("Weak tables clear at the collection, however the sweep is spread", "[lua_gc]") {
    Lua lua;
    lua_setlazysweep(lua.L, 1);
    REQUIRE(lua.run(R"(
        cache = setmetatable({}, { __mode = 'v' })
        held = {}
        for i = 1, 100 do
            local t = { i }
            cache[i] = t
            if i <= 10 then held[i] = t end
        end
    )")
                .empty());
    lua.collect();
    // Before any slice: the dropped values are gone already
    REQUIRE(lua.run(R"(
        local n = 0
        for k, v in cache do n = n + 1; assert(held[k] == v) end
        assert(n == 10, 'weak entries left: ' .. n)
    )")
                .empty());
    lua.sweep_all(1 << 20);
}

TEST_CASE("Frozen tables keep their data through collections", "[lua_gc]") {
    Lua lua;
    REQUIRE(lua.run(R"(
        bp = {}
        for i = 1, 500 do
            bp['unit' .. i] = {
                Id = 'unit' .. i,
                Economy = { Mass = i, Energy = i * 10 },
                Categories = { 'LAND', 'MOBILE', 'TECH' .. i },
                Weapon = { { Damage = i, Label = 'Gun' }, { Damage = i * 2 } },
            }
        end
        bp.self = bp -- a cycle
    )")
                .empty());
    lua.freeze("bp");
    const int frozen = lua.kb();
    for (int i = 0; i < 3; ++i) {
        REQUIRE(lua.run(kGarbage).empty());
        lua.collect();
    }
    CHECK(lua.kb() <= frozen + 64); // the garbage went; the frozen data stayed
    REQUIRE(lua.run(R"(
        for i = 1, 500 do
            local u = bp['unit' .. i]
            assert(u.Id == 'unit' .. i)
            assert(u.Economy.Mass == i and u.Economy.Energy == i * 10)
            assert(u.Categories[1] == 'LAND' and u.Categories[3] == 'TECH' .. i)
            assert(u.Weapon[2].Damage == i * 2 and u.Weapon[1].Label == 'Gun')
        end
        assert(bp.self == bp)
    )")
                .empty());
}

TEST_CASE("What is written into a frozen table lives (the write barrier)", "[lua_gc]") {
    Lua lua;
    lua_setlazysweep(lua.L, 1);
    REQUIRE(
        lua.run("bp = { Unit = { Economy = { Mass = 1 } }, List = { 1, 2 }, Inserted = { 1, 2 }, "
                "Slots = { 1, 2, 3 } }")
            .empty());
    lua.freeze("bp");
    // New tables, a function and a string stored into frozen tables, by
    // every path, each into a table no other write reached first: a field
    // set (luaH_set), rawset, an integer key, table.insert (luaH_setnum)
    REQUIRE(lua.run(R"(
        bp.Unit.Buffs = { Speed = { Add = 3 } }
        rawset(bp.Unit, 'Hook', function() return 'hooked' end)
        bp.List[3] = { 'three' }
        table.insert(bp.Inserted, { 'four' })
        bp.Unit.Economy.Name = string.rep('x', 3) .. 'mass'
    )")
                .empty());
    // An existing array slot, written from C: luaH_setnum with no resize (a
    // table that grows is re-inserted through luaH_set, whose barrier would
    // cover for a missing one here)
    lua_pushstring(lua.L, "bp");
    lua_rawget(lua.L, LUA_GLOBALSINDEX);
    lua_pushstring(lua.L, "Slots");
    lua_rawget(lua.L, -2);
    REQUIRE(lua_istable(lua.L, -1));
    REQUIRE(luaL_loadbuffer(lua.L, "return { 'slot' }", 17, "s") == 0);
    REQUIRE(lua_pcall(lua.L, 0, 1, 0) == 0);
    lua_rawseti(lua.L, -2, 2);
    lua_settop(lua.L, 0);
    for (int i = 0; i < 4; ++i) {
        REQUIRE(lua.run(kGarbage).empty());
        lua.collect();
        lua.sweep_all(1 << 20);
    }
    REQUIRE(lua.run(R"(
        assert(bp.Unit.Buffs.Speed.Add == 3)
        assert(bp.Unit.Hook() == 'hooked')
        assert(bp.List[3][1] == 'three' and bp.Inserted[3][1] == 'four')
        assert(bp.Slots[2][1] == 'slot' and bp.Slots[3] == 3)
        assert(bp.Unit.Economy.Name == 'xxxmass')
        assert(bp.Unit.Economy.Mass == 1)
    )")
                .empty());
}

TEST_CASE("A frozen table holding what can't freeze keeps it alive", "[lua_gc]") {
    Lua lua;
    REQUIRE(lua.run(R"(
        local mt = { __index = function(t, k) return 'default' end }
        bp = {
            Script = function() return 42 end,
            Instance = setmetatable({ x = 1 }, mt),
            Weak = setmetatable({}, { __mode = 'k' }),
            Nested = { Deep = { Fn = function() return 'deep' end } },
        }
    )")
                .empty());
    lua.freeze("bp");
    for (int i = 0; i < 3; ++i) {
        REQUIRE(lua.run(kGarbage).empty());
        lua.collect();
    }
    REQUIRE(lua.run(R"(
        assert(bp.Script() == 42)
        assert(bp.Instance.x == 1 and bp.Instance.missing == 'default')
        assert(bp.Nested.Deep.Fn() == 'deep')
        assert(type(bp.Weak) == 'table')
    )")
                .empty());
    // A metatable given to a frozen table later lives too
    REQUIRE(lua.run(R"(
        setmetatable(bp.Nested, { __index = function() return 'from mt' end })
    )")
                .empty());
    lua.collect();
    lua.collect();
    REQUIRE(lua.run("assert(bp.Nested.nothing == 'from mt')").empty());
}

TEST_CASE("Weak tables keep frozen keys and values", "[lua_gc]") {
    Lua lua;
    REQUIRE(lua.run(R"(
        bp = { A = { 1 }, B = { 2 } }
        byKey = setmetatable({}, { __mode = 'k' })
        byValue = setmetatable({}, { __mode = 'v' })
    )")
                .empty());
    lua.freeze("bp");
    REQUIRE(lua.run(R"(
        byKey[bp.A] = 'a'
        byValue.b = bp.B
        byValue.gone = {}
    )")
                .empty());
    lua.collect();
    REQUIRE(lua.run(R"(
        assert(byKey[bp.A] == 'a', 'frozen key cleared')
        assert(byValue.b == bp.B, 'frozen value cleared')
        assert(byValue.gone == nil, 'a dead value stayed')
    )")
                .empty());
}

TEST_CASE("Freezing asks nothing of what isn't a plain table", "[lua_gc]") {
    Lua lua;
    REQUIRE(lua.run("obj = setmetatable({ x = 1 }, {}); plain = { y = { 2 } }").empty());
    lua.freeze("obj"); // has a metatable: not frozen, no harm
    lua.freeze("plain");
    lua.freeze("plain"); // twice: no harm
    REQUIRE(lua.run(kGarbage).empty());
    lua.collect();
    REQUIRE(lua.run("assert(obj.x == 1 and plain.y[1] == 2)").empty());
}

TEST_CASE("Closing a state with frozen tables frees them", "[lua_gc]") {
    // (Under ASan and LeakSanitizer, a leak fails this)
    lua_State* L = lua_open();
    luaopen_base(L);
    const char* code =
        "bp = {}; for i = 1, 1000 do bp[i] = { i, name = 'n' .. i } end; bp[1].x = {}";
    REQUIRE(luaL_loadbuffer(L, code, std::string(code).size(), "c") == 0);
    REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
    lua_pushstring(L, "bp");
    lua_rawget(L, LUA_GLOBALSINDEX);
    lua_freeze(L, -1);
    lua_pop(L, 1);
    const char* write = "bp[2].later = { 'x' }"; // a frozen root, in the roots list
    REQUIRE(luaL_loadbuffer(L, write, std::string(write).size(), "w") == 0);
    REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
    lua_close(L);
}

TEST_CASE("A host key is the string a script has, kept through collections", "[lua_gc]") {
    Lua lua;
    lua_State* L = lua.L;
    // The value lua_pushstring gives
    lua_pushhostkey(L, 0, "a host key");
    lua_pushstring(L, "a host key");
    CHECK(lua_rawequal(L, -1, -2));
    const char* first = lua_tostring(L, -2);
    lua_settop(L, 0);
    // Nothing else holds it, and the collections pass it by: the string
    // table still has it, so lua_pushstring finds the same string.
    lua.collect();
    REQUIRE(lua.run(kGarbage).empty());
    lua.collect();
    lua_pushhostkey(L, 0, "a host key");
    lua_pushstring(L, "a host key");
    CHECK(lua_tostring(L, -2) == first);
    CHECK(lua_tostring(L, -1) == first);
    CHECK(std::string(first) == "a host key");
    lua_settop(L, 0);
    // A field a script set reads through it
    REQUIRE(lua.run("t = { ['a host key'] = 42 }").empty());
    lua_pushstring(L, "t");
    lua_rawget(L, LUA_GLOBALSINDEX);
    lua_pushhostkey(L, 0, "a host key");
    lua_rawget(L, -2);
    CHECK(lua_tonumber(L, -1) == 42);
    lua_settop(L, 0);
}

TEST_CASE("A state's threads share its host data and keys", "[lua_gc]") {
    Lua lua;
    lua_State* L = lua.L;
    CHECK(lua_gethostdata(L) == nullptr);
    int data = 0;
    lua_sethostdata(L, &data);
    lua_State* co = lua_newthread(L);
    CHECK(lua_gethostdata(co) == &data);
    lua_pushhostkey(L, 1, "a shared key");
    lua_pushhostkey(co, 1, "a shared key");
    CHECK(lua_tostring(co, -1) == lua_tostring(L, -1));
    lua_settop(co, 0);
    lua_sethostdata(co, nullptr);
    CHECK(lua_gethostdata(L) == nullptr);
    lua_settop(L, 0);
}

TEST_CASE("Instruction is 32-bit and computed-goto handles dynamic hook transitions", "[lua_gc]") {
    static_assert(sizeof(Instruction) == 4, "Instruction must be 32-bit");
    Lua lua;
    lua_State* L = lua.L;

    struct HookCtx {
        int count_hits = 0;
        int line_hits = 0;
        bool disable_after_three = false;
    } ctx;
    lua_sethostdata(L, &ctx);

    lua_register(L, "enable_hook", [](lua_State* hL) -> int {
        auto* c = static_cast<HookCtx*>(lua_gethostdata(hL));
        c->disable_after_three = lua_toboolean(hL, 1) != 0;
        constexpr int kHookMask = static_cast<int>((1u << static_cast<unsigned>(LUA_HOOKCOUNT)) |
                                                   (1u << static_cast<unsigned>(LUA_HOOKLINE)));
        lua_sethook(
            hL,
            [](lua_State* sL, lua_Debug* ar) {
                auto* hc = static_cast<HookCtx*>(lua_gethostdata(sL));
                if (ar->event == LUA_HOOKCOUNT) ++hc->count_hits;
                if (ar->event == LUA_HOOKLINE) ++hc->line_hits;
                if (hc->disable_after_three && hc->count_hits >= 3) {
                    lua_sethook(sL, nullptr, 0, 0);
                }
            },
            kHookMask, 5);
        return 0;
    });

    // Exercise hookless fast path (arithmetic, bitwise, concat, closures, tailcalls,
    // metamethods) transitioning dynamically into hooked loop mid-function and back to fast path.
    const std::string vm_err = lua.run(R"(
        local mt = {}
        mt.__add = function(a, b) return setmetatable({ v = a.v + b.v }, mt) end
        mt.__eq = function(a, b) return a.v == b.v end
        mt.__index = function(t, k) return k == 'extra' and 7 or nil end
        local function tail_sum(n, acc)
            if n == 0 then return acc end
            return tail_sum(n - 1, acc + n)
        end
        local a = setmetatable({ v = 10 }, mt)
        local b = setmetatable({ v = 32 }, mt)
        local c = a + b
        assert(c.v == 42 and a.extra == 7)
        assert(setmetatable({ v = 42 }, mt) == c)
        assert(tail_sum(20, 0) == 210)
        assert((1 | 2) == 3 and (7 & 3) == 3 and (1 << 4) == 16 and (32 >> 2) == 8)
        local arr = { 10, 20, 30 }
        assert(table.getn(arr) == 3 and ('a' .. 'b' .. 'c') == 'abc')

        enable_hook(true)
        local s = 0
        for i = 1, 100 do s = s + i end
        assert(s == 5050)
    )");
    INFO(vm_err);
    REQUIRE(vm_err.empty());
    CHECK(ctx.count_hits == 3);
    CHECK(ctx.line_hits >= 1);
    CHECK(L->hookmask == 0);

    // Hook yielding inside a coroutine must suspend and resume cleanly.
    REQUIRE(lua.run(R"(
        co = coroutine.create(function()
            local total = 0
            for i = 1, 20 do total = total + i end
            return total
        end)
    )")
                .empty());
    lua_getglobal(L, "co");
    lua_State* co = lua_tothread(L, -1);
    REQUIRE(co != nullptr);
    lua_pop(L, 1);
    constexpr int kCountMask = static_cast<int>(1u << static_cast<unsigned>(LUA_HOOKCOUNT));
    lua_sethook(
        co,
        [](lua_State* sL, lua_Debug*) {
            lua_sethook(sL, nullptr, 0, 0);
            lua_yield(sL, 0);
        },
        kCountMask, 3);
    CHECK(lua_resume(co, 0) == 0);
    CHECK(co->hookmask == 0);
    CHECK(lua_resume(co, 0) == 0);
    REQUIRE(lua_gettop(co) == 1);
    CHECK(lua_tonumber(co, -1) == 210);
    lua_settop(co, 0);
}

TEST_CASE("Metatable weak-mode cache invalidates when __mode mutates", "[lua_gc]") {
    Lua lua;
    REQUIRE(lua.run(R"(
        mt = { __mode = 'v' }
        bags = {}
        for i = 1, 40 do
            bags[i] = setmetatable({ a = {}, b = 'keep' }, mt)
        end
    )")
                .empty());
    lua.collect();
    REQUIRE(lua.run(R"(
        for i = 1, 40 do
            assert(bags[i].a == nil, 'weak value not cleared')
            assert(bags[i].b == 'keep')
        end
        -- Mutate __mode from 'v' to 'k': cache must invalidate via luaH_set.
        mt.__mode = 'k'
        kref = {}
        bags[1][{}] = { tag = 'dead_key' }
        bags[1][kref] = { tag = 'live_key' }
    )")
                .empty());
    lua.collect();
    REQUIRE(lua.run(R"(
        local n = 0
        for k, v in pairs(bags[1]) do
            if type(k) == 'table' then
                n = n + 1
                assert(k == kref and v.tag == 'live_key')
            end
        end
        assert(n == 1)
        -- Mutate __mode to nil (strong) and non-string: entries must stay.
        mt.__mode = nil
        bags[2][{}] = { tag = 'strong' }
    )")
                .empty());
    lua.collect();
    REQUIRE(lua.run(R"(
        local found = false
        for k, v in pairs(bags[2]) do
            if type(k) == 'table' and v.tag == 'strong' then found = true end
        end
        assert(found)
        mt.__mode = 123
        bags[3].held = { x = 9 }
    )")
                .empty());
    lua.collect();
    REQUIRE(lua.run(R"(
        assert(bags[3].held and bags[3].held.x == 9)
        mt.__mode = 'kv'
        bags[4][{}] = {}
    )")
                .empty());
    lua.collect();
    REQUIRE(lua.run(R"(
        for k in pairs(bags[4]) do assert(type(k) ~= 'table') end
    )")
                .empty());
}

TEST_CASE("Extended lua_freeze freezes Protos and 0-upvalue C closures", "[lua_gc]") {
    Lua lua;
    lua_State* L = lua.L;

    // Build a table with nested Lua closures (with sub-Protos + string constants),
    // a 0-upvalue C closure (freezable), and a 1-upvalue C closure (not freezable).
    REQUIRE(lua.run(R"(
        c_only = {
            sub = { str = 'const_text' },
        }
        mod = {
            make = function(x)
                local prefix = 'nested_'
                return function(y)
                    return prefix .. tostring(x) .. '_' .. tostring(y)
                end
            end,
        }
    )")
                .empty());

    auto zero_upval_fn = [](lua_State* sL) -> int {
        lua_pushnumber(sL, 99);
        return 1;
    };
    auto one_upval_fn = [](lua_State* sL) -> int {
        lua_pushvalue(sL, lua_upvalueindex(1));
        return 1;
    };

    lua_getglobal(L, "c_only");
    lua_pushstring(L, "fn0");
    lua_pushcclosure(L, zero_upval_fn, 0);
    lua_rawset(L, -3);
    lua_pop(L, 1);

    lua_getglobal(L, "mod");
    lua_pushstring(L, "fn1");
    lua_pushstring(L, "upval_kept");
    lua_pushcclosure(L, one_upval_fn, 1);
    lua_rawset(L, -3);
    lua_pop(L, 1);

    // Freezing c_only (plain table + 0-upvalue C closure) adds ZERO frozenroots!
    lua.freeze("c_only");
    CHECK(G(L)->nfrozenroots == 0);
    lua_getglobal(L, "c_only");
    lua_pushstring(L, "fn0");
    lua_rawget(L, -2);
    const auto* ccl = static_cast<const Closure*>(lua_topointer(L, -1));
    CHECK(isfrozen(&ccl->c) != 0);
    lua_settop(L, 0);

    // Freezing mod freezes make's Proto and its nested sub-Proto (and fixes their strings),
    // while keeping mod as a frozenroot for the LClosure + 1-upvalue CClosure.
    lua.freeze("mod");
    CHECK(G(L)->nfrozenroots == 1);
    lua_getglobal(L, "mod");
    lua_pushstring(L, "make");
    lua_rawget(L, -2);
    const auto* lcl = static_cast<const Closure*>(lua_topointer(L, -1));
    REQUIRE(lcl != nullptr);
    REQUIRE(!lcl->c.isC);
    CHECK(isfrozen(lcl->l.p) != 0);
    REQUIRE(lcl->l.p->sizep == 1);
    CHECK(isfrozen(lcl->l.p->p[0]) != 0);
    CHECK((static_cast<unsigned>(lcl->l.p->source->tsv.marked) & STR_FIXED) != 0);
    lua_settop(L, 0);

    // Direct lua_freeze on a Lua closure freezes its Proto tree too.
    REQUIRE(lua.run("standalone = function() return 'standalone_str' end").empty());
    lua_getglobal(L, "standalone");
    lua_freeze(L, -1);
    const auto* scl = static_cast<const Closure*>(lua_topointer(L, -1));
    CHECK(isfrozen(scl->l.p) != 0);
    lua_settop(L, 0);

    for (int i = 0; i < 3; ++i) {
        REQUIRE(lua.run(kGarbage).empty());
        lua.collect();
    }
    REQUIRE(lua.run(R"(
        assert(c_only.fn0() == 99)
        assert(mod.fn1() == 'upval_kept')
        assert(mod.make(3)(4) == 'nested_3_4')
        assert(standalone() == 'standalone_str')
    )")
                .empty());
}

TEST_CASE("Lazy sweepstrings defers string sweep and read barrier revives dead strings",
          "[lua_gc]") {
    Lua lua;
    lua_State* L = lua.L;
    lua_setlazysweep(L, 1);
    lua_setmanualgc(L, 1);

    // Create a distinctive dynamic string and record its interned pointer, then drop it.
    REQUIRE(lua.run(R"(
        local tmp = 'revive_' .. tostring(987654)
        for i = 1, 8000 do local s = 'ephem_' .. i end
        probe_ptr_str = tmp
    )")
                .empty());
    lua_getglobal(L, "probe_ptr_str");
    const char* orig_ptr = lua_tostring(L, -1);
    REQUIRE(orig_ptr != nullptr);
    lua_pop(L, 1);
    REQUIRE(lua.run("probe_ptr_str = nil").empty());

    const int nuse_before = static_cast<int>(G(L)->strt.nuse);
    lua.collect();
    // Lazy string sweep must still be active right after collect (not stop-the-world).
    CHECK(G(L)->sweepstr_active == 1);
    CHECK(static_cast<int>(G(L)->strt.nuse) == nuse_before);

    // Read barrier: re-intern the dead-but-unswept string before sweep reaches its bucket.
    lua_pushstring(L, "revive_987654");
    const char* revived_ptr = lua_tostring(L, -1);
    CHECK(revived_ptr == orig_ptr);
    lua_setglobal(L, "revived");

    // Sweep to completion in small slices: ephemeral strings freed, revived string intact.
    const int slices = lua.sweep_all(200);
    CHECK(slices > 5);
    CHECK(G(L)->sweepstr_active == 0);
    CHECK(static_cast<int>(G(L)->strt.nuse) < nuse_before / 2);
    REQUIRE(lua.run("assert(revived == 'revive_987654')").empty());

    // Another collection + sweep must keep the revived string alive cleanly.
    lua.collect();
    lua.sweep_all(1'000'000);
    REQUIRE(lua.run("assert(revived == 'revive_987654')").empty());

    // Triggering luaS_resize mid-lazy-string-sweep must not leak or corrupt revived strings.
    REQUIRE(lua.run("for i = 1, 6000 do local s = 'drop_' .. i end").empty());
    lua.collect();
    REQUIRE(G(L)->sweepstr_active == 1);
    // Force string table growth while sweepstr_active == 1.
    REQUIRE(lua.run("kept = {}; for i = 1, 10000 do kept[i] = 'grow_' .. i end").empty());
    lua.sweep_all(1'000'000);
    REQUIRE(lua.run(R"(
        assert(revived == 'revive_987654')
        assert(kept[1] == 'grow_1' and kept[10000] == 'grow_10000')
    )")
                .empty());
}

TEST_CASE("New C-API primitives: createtable, pushvec3, get_cobject, hostkeys, epochs",
          "[lua_gc]") {
    Lua lua;
    lua_State* L = lua.L;

    // 1. lua_createtable: exact array sizing + pairs/getn parity + hash pre-sizing.
    lua_createtable(L, 5, 0);
    const auto* arr_tbl = static_cast<const Table*>(lua_topointer(L, -1));
    CHECK(array_size(arr_tbl) == 5);
    CHECK(arr_tbl->lsizenode == 0);
    for (int i = 1; i <= 5; ++i) {
        lua_pushnumber(L, i * 10);
        lua_rawseti(L, -2, i);
    }
    lua_setglobal(L, "ct_arr");
    const std::string ct_err = lua.run(R"(
        assert(table.getn(ct_arr) == 5)
        local s = 0
        for k, v in pairs(ct_arr) do s = s + k * v end
        assert(s == 1*10 + 2*20 + 3*30 + 4*40 + 5*50)
    )");
    INFO(ct_err);
    REQUIRE(ct_err.empty());

    lua_createtable(L, 0, 3);
    const auto* hash_tbl = static_cast<const Table*>(lua_topointer(L, -1));
    CHECK(array_size(hash_tbl) == 0);
    CHECK(hash_tbl->lsizenode >= 2); // >= 4 slots: 3 keys fit with 0 rehashes
    const Node* orig_nodes = hash_tbl->node;
    for (const char* k : {"a", "b", "c"}) {
        lua_pushstring(L, k);
        lua_pushnumber(L, 1);
        lua_rawset(L, -3);
    }
    CHECK(hash_tbl->node == orig_nodes);
    lua_pop(L, 1);

    // 2. lua_set_vector_mt + lua_pushvec3
    REQUIRE(lua.run("vec_mt = { __index = { len2 = function(v) return "
                    "v[1]*v[1]+v[2]*v[2]+v[3]*v[3] end } }")
                .empty());
    lua_getglobal(L, "vec_mt");
    lua_set_vector_mt(L, -1);
    lua_pop(L, 1);

    lua_pushvec3(L, 3.0, 4.0, 12.0);
    const auto* vtbl = static_cast<const Table*>(lua_topointer(L, -1));
    CHECK(array_size(vtbl) == 3);
    CHECK(vtbl->lsizenode == 0);
    lua_setglobal(L, "v");
    REQUIRE(lua.run("assert(v[1] == 3 and v[2] == 4 and v[3] == 12 and v:len2() == 169)").empty());

    // Clearing vector_mt produces a plain table without metatable.
    lua_set_vector_mt(L, 0);
    lua_pushvec3(L, 1.0, 2.0, 3.0);
    CHECK(lua_getmetatable(L, -1) == 0);
    lua_pop(L, 1);

    // 3. lua_get_cobject: 0 stack push/pop, optional NULL outputs, missing vs 0 sim_gen.
    int dummy_obj = 1;
    int dummy_unit = 2;
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, &dummy_obj);
    lua_rawset(L, -3);
    lua_pushstring(L, "_c_sim_gen");
    lua_pushnumber(L, 77);
    lua_rawset(L, -3);
    lua_pushstring(L, "_c_unit");
    lua_pushlightuserdata(L, &dummy_unit);
    lua_rawset(L, -3);

    const int top_before = lua_gettop(L);
    void* got_obj = nullptr;
    std::uint64_t got_gen = 0;
    void* got_unit = nullptr;
    const unsigned int flags = lua_get_cobject(L, -1, &got_obj, &got_gen, &got_unit);
    CHECK(lua_gettop(L) == top_before);
    CHECK(flags == (LUA_COBJECT_TABLE | LUA_COBJECT_OBJ | LUA_COBJECT_SIMGEN | LUA_COBJECT_CUNIT));
    CHECK(got_obj == &dummy_obj);
    CHECK(got_gen == 77);
    CHECK(got_unit == &dummy_unit);

    // Partial query with NULL outputs skips those fields cleanly.
    got_obj = nullptr;
    const unsigned int partial_flags = lua_get_cobject(L, -1, &got_obj, nullptr, nullptr);
    CHECK(partial_flags == (LUA_COBJECT_TABLE | LUA_COBJECT_OBJ));
    CHECK(got_obj == &dummy_obj);
    lua_pop(L, 1);

    // Non-table returns 0.
    lua_pushnumber(L, 5);
    CHECK(lua_get_cobject(L, -1, &got_obj, &got_gen, &got_unit) == 0);
    CHECK(got_obj == nullptr);
    lua_pop(L, 1);

    // 4. Expanded LUA_HOSTKEYS (>= 32 slots including ThreadManager & Wave 4 UI keys).
    static_assert(LUA_HOSTKEYS >= 32);
    constexpr std::array<const char*, 10> extra_keys = {
        "_c_ref", "_c_serial", "__osc_thread_mt", "Left",   "Top",
        "Right",  "Bottom",    "Width",           "Height", "Depth",
    };
    for (int i = 0; i < static_cast<int>(extra_keys.size()); ++i) {
        lua_pushhostkey(L, 8 + i, extra_keys[static_cast<size_t>(i)]);
        CHECK(std::string(lua_tostring(L, -1)) == extra_keys[static_cast<size_t>(i)]);
        lua_pop(L, 1);
    }

    // 5. osc_lua_gc_epoch & osc_lua_category_write_epoch.
    const std::uint64_t gc0 = osc_lua_gc_epoch(L);
    lua.collect();
    const std::uint64_t gc1 = osc_lua_gc_epoch(L);
    CHECK(gc1 == gc0 + 1);
    lua.collect();
    CHECK(osc_lua_gc_epoch(L) == gc1 + 1);

    REQUIRE(lua.run(R"(
        cat_mt = {}
        cat_a = setmetatable({ __name = 'LAND' }, cat_mt)
        plain_t = { x = 1 }
    )")
                .empty());
    lua_getglobal(L, "cat_mt");
    const std::uint64_t cw0 = osc_lua_category_write_epoch(L);
    osc_lua_set_category_mt(L, -1);
    lua_pop(L, 1);
    const std::uint64_t cw1 = osc_lua_category_write_epoch(L);
    CHECK(cw1 == cw0 + 1);

    // Writing to a plain table must NOT bump category_write_epoch.
    REQUIRE(lua.run("plain_t.y = 2; plain_t[1] = 3").empty());
    CHECK(osc_lua_category_write_epoch(L) == cw1);

    // Writing to a category_mt table via luaH_set and luaH_setnum MUST bump it.
    REQUIRE(lua.run("cat_a.__name = 'AIR'").empty());
    const std::uint64_t cw2 = osc_lua_category_write_epoch(L);
    CHECK(cw2 > cw1);

    REQUIRE(lua.run("cat_a[1] = 42").empty());
    const std::uint64_t cw3 = osc_lua_category_write_epoch(L);
    CHECK(cw3 > cw2);

    // Changing a category table's metatable MUST bump it too.
    REQUIRE(lua.run("setmetatable(cat_a, nil)").empty());
    CHECK(osc_lua_category_write_epoch(L) > cw3);
}

TEST_CASE("lua_freeze_code freezes loaded Protos and rooted 0-upvalue C closures safely",
          "[lua_gc]") {
    Lua lua;
    lua_State* L = lua.L;
    lua_setlazysweep(L, 1);

    auto noop_cfunc = [](lua_State*) -> int { return 0; };
    lua_pushcfunction(L, noop_cfunc);
    lua_setglobal(L, "global_c_fn");
    lua_newtable(L);
    lua_pushstring(L, "unit_methods");
    lua_newtable(L);
    lua_pushstring(L, "Method");
    lua_pushcfunction(L, noop_cfunc);
    lua_rawset(L, -3);
    lua_rawset(L, -3);
    lua_setglobal(L, "moho");

    REQUIRE(lua.run(R"(
        function make_adder(base)
            return function(x) return base + x .. '_ok' end
        end
        add10 = make_adder(10)
        weak_closures = setmetatable({ temp = function() return 1 end }, { __mode = 'v' })
    )")
                .empty());

    lua_freeze_code(L);

    // Loaded Proto and rooted 0-upvalue C closures must be frozen on frozengc.
    lua_getglobal(L, "add10");
    const auto* lcl = static_cast<const Closure*>(lua_topointer(L, -1));
    REQUIRE(lcl != nullptr);
    REQUIRE(!lcl->c.isC);
    CHECK(isfrozen(lcl->l.p));
    CHECK_FALSE(isfrozen(&lcl->l)); // LClosure itself stays collectable
    lua_pop(L, 1);

    lua_getglobal(L, "global_c_fn");
    const auto* gcl = static_cast<const Closure*>(lua_topointer(L, -1));
    REQUIRE(gcl != nullptr);
    CHECK(isfrozen(&gcl->c));
    lua_pop(L, 1);

    lua_getglobal(L, "moho");
    lua_pushstring(L, "unit_methods");
    lua_rawget(L, -2);
    lua_pushstring(L, "Method");
    lua_rawget(L, -2);
    const auto* mcl = static_cast<const Closure*>(lua_topointer(L, -1));
    REQUIRE(mcl != nullptr);
    CHECK(isfrozen(&mcl->c));
    lua_pop(L, 3);

    // Weak table holding an LClosure still clears on GC (only its Proto froze).
    lua.collect();
    lua.sweep_all(1 << 20);
    REQUIRE(lua.run("assert(add10(5) == '15_ok'); assert(weak_closures.temp == nil)").empty());
}

TEST_CASE("Wave 5 Lua 5.0 VM, stdlib fast paths, and direct C helpers preserve exact semantics",
          "[lua_gc]") {
    Lua lua;
    lua_State* L = lua.L;
    luaopen_math(L);
    lua_settop(L, 0);

    // 1. OP_TFORLOOP fast path for standard `next` + fallback on custom next / call-ret hooks.
    const std::string tfor_err = lua.run(R"(
        local empty = {}
        local count = 0
        for k, v in pairs(empty) do count = count + 1 end
        assert(count == 0)

        local arr = { 10, 20, 30, 40 }
        local sum = 0
        for k, v in pairs(arr) do sum = sum + k * v end
        assert(sum == 10 + 40 + 90 + 160)

        -- Lua 5.0 compat `for k, v in tbl do` (OP_TFORPREP cached next_key)
        local mixed = { 5, 6, a = 100, b = 200 }
        local msum = 0
        local seen_nil_third = true
        for k, v, extra in mixed do
            msum = msum + v
            if extra ~= nil then seen_nil_third = false end
        end
        assert(msum == 311 and seen_nil_third)

        -- 1-var loop and custom iterator must behave identically
        local keys = 0
        for k in pairs(mixed) do keys = keys + 1 end
        assert(keys == 4)

        local orig_next = next
        local custom_calls = 0
        next = function(t, k)
            custom_calls = custom_calls + 1
            return orig_next(t, k)
        end
        local csum = 0
        for k, v in pairs(arr) do csum = csum + v end
        next = orig_next
        assert(csum == 100 and custom_calls == 5)
    )");
    INFO(tfor_err);
    REQUIRE(tfor_err.empty());

    // Call/return hook must bypass OP_TFORLOOP next fast path so C-call hooks still fire.
    int hook_calls = 0;
    lua_sethostdata(L, &hook_calls);
    constexpr int kCallMask = static_cast<int>(1u << static_cast<unsigned>(LUA_HOOKCALL));
    lua_sethook(
        L,
        [](lua_State* sL, lua_Debug* ar) {
            if (ar->event == LUA_HOOKCALL) {
                ++(*static_cast<int*>(lua_gethostdata(sL)));
            }
        },
        kCallMask, 0);
    REQUIRE(lua.run("local t = { 1, 2, 3 }; local s = 0; for k, v in pairs(t) do s = s + v end; "
                    "assert(s == 6)")
                .empty());
    lua_sethook(L, nullptr, 0, 0);
    lua_sethostdata(L, nullptr);
    CHECK(hook_calls >= 5); // pairs + 4 next() calls

    // 2. Fast getmetatable / setmetatable / type / assert / table.* / math.*
    const std::string stdlib_err = lua.run(R"(
        -- getmetatable / setmetatable + protected __metatable
        local t = {}
        assert(getmetatable(t) == nil)
        local mt = { tag = 7 }
        assert(setmetatable(t, mt) == t)
        assert(getmetatable(t) == mt)
        assert(setmetatable(t, nil) == t)
        assert(getmetatable(t) == nil)
        local locked = setmetatable({}, { __metatable = 'sealed' })
        assert(getmetatable(locked) == 'sealed')
        local ok_lock = pcall(setmetatable, locked, {})
        assert(not ok_lock)

        -- type() across all Lua value tags
        assert(type(nil) == 'nil')
        assert(type(true) == 'boolean')
        assert(type(42) == 'number')
        assert(type('hi') == 'string')
        assert(type({}) == 'table')
        assert(type(print) == 'function')
        assert(type(coroutine.create(function() end)) == 'thread')

        -- assert() pass-through & error
        assert(assert(123, 'ignored') == 123)
        local ok_a, err_a = pcall(assert, false, 'custom boom')
        assert(not ok_a and string.find(err_a, 'custom boom', 1, true))

        -- table.getn / setn / insert (both weak sizes table and explicit .n field)
        local a = {}
        assert(table.getn(a) == 0)
        for i = 1, 20 do table.insert(a, i * 2) end
        assert(table.getn(a) == 20 and a[1] == 2 and a[20] == 40)
        table.insert(a, 2, 999)
        assert(table.getn(a) == 21 and a[2] == 999 and a[3] == 4 and a[21] == 40)
        table.setn(a, 5)
        assert(table.getn(a) == 5)

        local with_n = { n = 0 }
        table.insert(with_n, 'x')
        table.insert(with_n, 'y')
        assert(with_n.n == 2 and table.getn(with_n) == 2 and with_n[2] == 'y')
        table.setn(with_n, 1)
        assert(with_n.n == 1)

        -- math.abs / ceil / floor / min / max (numbers + numeric strings)
        assert(math.abs(-3.5) == 3.5 and math.abs('-4') == 4)
        assert(math.floor(2.75) == 2 and math.ceil(2.25) == 3)
        assert(math.min(9, -2, 5, '3') == -2)
        assert(math.max(9, -2, '12', 5) == 12)
    )");
    INFO(stdlib_err);
    REQUIRE(stdlib_err.empty());

    // 3. Direct C helpers: effect id/fast push, vec3 ref update + reader, sound table reader.
    REQUIRE(lua.run("effect_mt = { __index = { kind = 'fx' } }").empty());
    lua_getglobal(L, "effect_mt");
    lua_pushhostkey(L, LUA_HOSTKEY_EFFECT_MT, "osc_ieffect_mt");
    lua_insert(L, -2);
    lua_rawset(L, LUA_REGISTRYINDEX);

    REQUIRE(lua_push_ieffect_fast(L, 12345678u) == 1);
    std::uint32_t got_id = 0;
    CHECK(lua_get_effect_id(L, -1, &got_id) == 1);
    CHECK(got_id == 12345678u);
    lua_setglobal(L, "fx_obj");
    REQUIRE(lua.run("assert(fx_obj.kind == 'fx' and fx_obj._c_effect_id == 12345678)").empty());

    lua_pushvec3(L, 1.0, 2.0, 3.0);
    const int vec_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    REQUIRE(lua_push_update_vec3_ref(L, vec_ref, 4.5, -5.25, 6.125) == 1);
    float out_v[3] = {};
    CHECK(lua_read_vec3(L, -1, out_v) == 1);
    CHECK(out_v[0] == 4.5f);
    CHECK(out_v[1] == -5.25f);
    CHECK(out_v[2] == 6.125f);
    lua_pop(L, 1);
    luaL_unref(L, LUA_REGISTRYINDEX, vec_ref);

    REQUIRE(lua.run("snd = { Bank = 'Explosions', Cue = 'Boom', LodCutoff = 'Weapon_LodCutoff' }")
                .empty());
    lua_getglobal(L, "snd");
    const char* bank = nullptr;
    const char* cue = nullptr;
    const char* lod = nullptr;
    size_t bank_len = 0;
    size_t cue_len = 0;
    size_t lod_len = 0;
    CHECK(lua_read_sound_table(L, -1, &bank, &bank_len, &cue, &cue_len, &lod, &lod_len) == 1);
    CHECK(std::string(bank, bank_len) == "Explosions");
    CHECK(std::string(cue, cue_len) == "Boom");
    CHECK(std::string(lod, lod_len) == "Weapon_LodCutoff");
    lua_pop(L, 1);
}

TEST_CASE("A second wave of coroutines reuses the first's memory, and lua_close frees it all",
          "[lua_gc]") {
    lua_State* L = lua_open();
    luaopen_base(L);
    lua_setlazysweep(L, 1);

    const char* script = R"(
        local function recurse(n)
            if n <= 0 then return 1 end
            return 1 + recurse(n - 1)
        end
        for round = 1, 4 do
            for i = 1, 200 do
                local co = coroutine.create(function(x)
                    coroutine.yield(x + 1)
                    if i == 1 then return recurse(18) end -- grows CallInfo past BASIC_CI_SIZE
                    return x * 2
                end)
                local ok1, v1 = coroutine.resume(co, i)
                assert(ok1 and v1 == i + 1)
                local ok2, v2 = coroutine.resume(co)
                assert(ok2 and (i == 1 and v2 == 19 or v2 == i * 2))
            end
        end
    )";
    REQUIRE(luaL_loadbuffer(L, script, std::string(script).size(), "co_pool") == 0);
    REQUIRE(lua_pcall(L, 0, 0, 0) == 0);

    // Collect and sweep: the threads, stacks and call infos go back to the slab.
    lua_setgcthreshold(L, 0);
    while (lua_sweepstep(L, 500) == 0) {}
    const size_t reserved = luaA_reserved(G(L)->slab);

    // A second wave takes no more pages; close in the middle of its sweep to verify the exact
    // nblocks accounting under lua_assert & ASan/LSan.
    REQUIRE(luaL_loadbuffer(L, script, std::string(script).size(), "co_pool_reuse") == 0);
    REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
    CHECK(luaA_reserved(G(L)->slab) == reserved);
    lua_setgcthreshold(L, 0);
    (void)lua_sweepstep(L, 32);
    lua_close(L);
}

TEST_CASE("Parallel tick-70 GC mark matches serial reachability, weak clearing, __gc, and "
          "static-tree freezing",
          "[lua_gc]") {
    auto run_gc_scenario = [](bool parallel) {
        int gc_count = 0; // (before the state, whose closing runs __gc too)
        Lua lua;
        lua_State* L = lua.L;
        lua_setlazysweep(L, 1);
        lua_setmanualgc(L, 1);

        lua_sethostdata(L, &gc_count);
        lua_register(L, "make_ud", [](lua_State* sL) -> int {
            lua_newuserdata(sL, sizeof(int));
            lua_pushvalue(sL, 1);
            lua_setmetatable(sL, -2);
            return 1;
        });

        auto& pool = osc::WorkerPool::instance();
        const bool was_enabled = pool.enabled();
        if (parallel) {
            pool.set_enabled(true);
            lua_setparallelfor(
                L,
                [](void* pool_ud, size_t count, size_t grain, lua_ParallelTaskFn task,
                   void* task_ctx) {
                    static_cast<osc::WorkerPool*>(pool_ud)->parallel_for(
                        count, grain,
                        [task, task_ctx](size_t lo, size_t hi) { task(task_ctx, lo, hi); });
                },
                &pool, 4);
        }

        // Register a userdata metatable whose __gc increments gc_count.
        lua_newtable(L);
        lua_pushstring(L, "__gc");
        lua_pushcclosure(
            L,
            [](lua_State* sL) -> int {
                ++(*static_cast<int*>(lua_gethostdata(sL)));
                return 0;
            },
            0);
        lua_rawset(L, -3);
        lua_setglobal(L, "ud_mt");

        REQUIRE(lua.run(R"(
            -- Non-weak class tree + metatable (should freeze via lua_freeze_static_tree)
            local base_mt = { tag = 'base' }
            base_mt.__index = base_mt
            static_tree = setmetatable({
                k = 'hello',
                sub = setmetatable({ v = 99 }, base_mt),
                weak_skip = setmetatable({}, { __mode = 'v' }),
                cobj_skip = { _c_object = 1, x = 2 },
            }, base_mt)

            -- Rich live/dead graph with weak-k, weak-v, weak-kv, closures, open UpVals,
            -- coroutines with shrinkable stacks, and userdata with __gc.
            live = {}
            wk = setmetatable({}, { __mode = 'k' })
            wv = setmetatable({}, { __mode = 'v' })
            wkv = setmetatable({}, { __mode = 'kv' })
            closures = {}
            coros = {}
            uds_live = {}

            for i = 1, 2500 do
                local node = { id = i, name = 'n' .. i, child = { a = i, b = i * 2 } }
                node.self = node
                live[i] = node
                wk[node] = i
                wv[i] = node
                wkv[node] = node.child

                -- Dead entries that must be cleared from weak tables
                local dead_k = { dead = i }
                local dead_v = { dead = -i }
                wk[dead_k] = i
                wv[10000 + i] = dead_v
                wkv[dead_k] = dead_v

                -- Dead userdata whose __gc must run
                local dead_ud = make_ud(ud_mt)
                if i <= 20 then uds_live[i] = make_ud(ud_mt) end
            end

            for i = 1, 200 do
                local acc = i
                closures[i] = function(d) acc = acc + d; return acc end
            end

            local function deep_yield(n)
                if n <= 0 then return coroutine.yield('ok') end
                local a, b, c = n, n + 1, n + 2
                return deep_yield(n - 1) + (a - a) + (b - b) + (c - c)
            end
            for i = 1, 64 do
                local co = coroutine.create(function()
                    local x = i * 3
                    local r = deep_yield(16)
                    return r .. ':' .. x
                end)
                local ok, y = coroutine.resume(co)
                assert(ok and y == 'ok')
                coros[i] = co
            end
        )")
                    .empty());

        // Exercise lua_freeze_static_tree and lua_isfrozen + lua_frozenwriteepoch.
        lua_getglobal(L, "static_tree");
        lua_freeze_static_tree(L, -1);
        CHECK(lua_isfrozen(L, -1) == 1);
        lua_pushstring(L, "sub");
        lua_rawget(L, -2);
        CHECK(lua_isfrozen(L, -1) == 1);
        lua_pop(L, 1);
        lua_pushstring(L, "weak_skip");
        lua_rawget(L, -2);
        CHECK(lua_isfrozen(L, -1) == 0);
        lua_pop(L, 1);
        lua_pushstring(L, "cobj_skip");
        lua_rawget(L, -2);
        CHECK(lua_isfrozen(L, -1) == 0);
        lua_pop(L, 2);

        const unsigned long long fep0 = lua_frozenwriteepoch(L);
        REQUIRE(lua.run("static_tree.sub.v = 100").empty());
        CHECK(lua_frozenwriteepoch(L) > fep0);

        // Two full tick-70 collections + lazy sweeps.
        for (int round = 0; round < 2; ++round) {
            lua.collect();
            int steps = 0;
            while (lua_sweepstep(L, 2000) == 0) {
                ++steps;
                REQUIRE(steps < 200);
            }
        }

        // Resume all coroutines and compute deterministic summary signature.
        REQUIRE(lua.run(R"(
            sum_live = 0
            for i = 1, 2500 do sum_live = sum_live + live[i].child.b end
            cnt_wk = 0; for _ in pairs(wk) do cnt_wk = cnt_wk + 1 end
            cnt_wv = 0; for _ in pairs(wv) do cnt_wv = cnt_wv + 1 end
            cnt_wkv = 0; for _ in pairs(wkv) do cnt_wkv = cnt_wkv + 1 end
            sum_cl = 0
            for i = 1, 200 do sum_cl = sum_cl + closures[i](5) end
            coro_ok = 0
            for i = 1, 64 do
                local ok, res = coroutine.resume(coros[i], 100)
                if ok and res == ('100:' .. (i * 3)) then coro_ok = coro_ok + 1 end
            end
            assert(static_tree.sub.v == 100 and static_tree.sub.tag == 'base')
        )")
                    .empty());

        auto get_num = [&](const char* name) {
            lua_getglobal(L, name);
            const double v = lua_tonumber(L, -1);
            lua_pop(L, 1);
            return static_cast<std::int64_t>(v);
        };
        std::array<std::int64_t, 7> result = {
            get_num("sum_live"),
            get_num("cnt_wk"),
            get_num("cnt_wv"),
            get_num("cnt_wkv"),
            get_num("sum_cl"),
            get_num("coro_ok"),
            static_cast<std::int64_t>(gc_count),
        };
        if (parallel) {
            lua_setparallelfor(L, nullptr, nullptr, 0);
            pool.set_enabled(was_enabled);
        }
        return result;
    };

    const auto serial = run_gc_scenario(false);
    const auto parallel = run_gc_scenario(true);
    CHECK(parallel == serial);
    CHECK(serial[1] == 2500); // weak-k kept live, cleared dead
    CHECK(serial[2] == 2500); // weak-v kept live, cleared dead
    CHECK(serial[3] == 2500); // weak-kv kept live, cleared dead
    CHECK(serial[5] == 64);   // all 64 coroutines resumed intact
    CHECK(serial[6] == 2500); // all 2500 dead userdata finalized
}

TEST_CASE("A closure keeps the locals it took from a dropped coroutine, marked in parallel or not",
          "[lua_gc]") {
    const bool parallel = GENERATE(false, true);
    CAPTURE(parallel);
    Lua lua;
    lua_State* L = lua.L;
    lua_setmanualgc(L, 1);
    auto& pool = osc::WorkerPool::instance();
    const bool was_enabled = pool.enabled();
    if (parallel) {
        pool.set_enabled(true);
        lua_setparallelfor(
            L,
            [](void* pool_ud, size_t count, size_t grain, lua_ParallelTaskFn task, void* task_ctx) {
                static_cast<osc::WorkerPool*>(pool_ud)->parallel_for(
                    count, grain,
                    [task, task_ctx](size_t lo, size_t hi) { task(task_ctx, lo, hi); });
            },
            &pool, 4);
    }

    // The parallel mark starts from the registry's slots, once there are enough
    // of them: the script tables of units, in a game.
    for (int i = 0; i < 4096; ++i) {
        lua_newtable(L);
        luaL_ref(L, LUA_REGISTRYINDEX);
    }
    // Each closure's local is still on its coroutine's stack (an open upvalue)
    // when nothing but the closure holds either: a ForkThread'ed function that
    // handed out a callback, then was killed as it waited.
    REQUIRE(lua.run(R"(
        held = {}
        seen = setmetatable({}, { __mode = 'v' })
        for i = 1, 200 do
            local co = coroutine.create(function()
                local mine = { id = i }
                seen[i] = mine
                held[i] = function() return mine.id end
                coroutine.yield()
            end)
            assert(coroutine.resume(co))
        end
    )")
                .empty());
    lua.collect();
    // (Counted first: a value collected must not be read.)
    const std::string collected = lua.run(R"(
        kept = 0
        for _ in pairs(seen) do kept = kept + 1 end
        assert(kept == 200, 'collected with their closures alive: ' .. (200 - kept))
    )");
    INFO(collected);
    REQUIRE(collected.empty());
    // What replaces freed memory doesn't show through, and a second collection,
    // with the coroutines gone, keeps them too
    REQUIRE(lua.run(kGarbage).empty());
    lua.collect();
    CHECK(lua.run("for i = 1, 200 do assert(held[i]() == i) end").empty());
    if (parallel) {
        lua_setparallelfor(L, nullptr, nullptr, 0);
        pool.set_enabled(was_enabled);
    }
}

TEST_CASE("Metatable-index cache hits deep chains and invalidates on writes, setmetatable, and GC",
          "[lua_gc]") {
    Lua lua;
    const std::string err = lua.run(R"(
        Base = { val = 10, who = function(self) return 'base:' .. self.id end }
        Base.__index = Base

        Sub = setmetatable({ sub_only = 77 }, Base)
        Sub.__index = Sub

        State = setmetatable({ tag = 's1' }, Sub)
        State.__index = State

        AltState = setmetatable({ val = 999, who = function(self) return 'alt:' .. self.id end }, Base)
        AltState.__index = AltState

        local objs = {}
        for i = 1, 20 do objs[i] = setmetatable({ id = i }, State) end

        -- Warm cache on deep chain (OP_GETTABLE + OP_SELF).
        for r = 1, 5 do
            for i = 1, 20 do
                assert(objs[i].val == 10)
                assert(objs[i].sub_only == 77)
                assert(objs[i].missing == nil)
                assert(objs[i]:who() == 'base:' .. i)
            end
        end

        -- 1. Existing-key overwrite on ancestor table must invalidate cache.
        Base.val = 20
        Base.who = function(self) return 'base2:' .. self.id end
        assert(objs[1].val == 20)
        assert(objs[2]:who() == 'base2:2')

        -- 2. New-key shadow on intermediate table must invalidate cache.
        State.val = 300
        assert(objs[3].val == 300)

        -- 3. Nil deletion on intermediate table must expose ancestor again.
        State.val = nil
        assert(objs[3].val == 20)

        -- 4. setmetatable swap on instance must resolve new state immediately.
        setmetatable(objs[4], AltState)
        assert(objs[4].val == 999)
        assert(objs[4]:who() == 'alt:4')

        -- 5. Function __index must never be cached.
        local calls = 0
        local dyn = setmetatable({}, {
            __index = function(t, k)
                calls = calls + 1
                return k .. '#' .. calls
            end,
        })
        assert(dyn.a == 'a#1')
        assert(dyn.a == 'a#2')
        assert(dyn.a == 'a#3')

        -- 6. Weak __index table entry cleared by GC must not return stale cached value.
        local wmt = setmetatable({}, { __mode = 'v' })
        wmt.__index = wmt
        local target = { x = 1 }
        wmt.ephemeral = target
        local holder = setmetatable({}, wmt)
        assert(holder.ephemeral == target)
        target = nil
        collectgarbage()
        assert(holder.ephemeral == nil)

        -- 7. Plain table (defaultmeta) and metatable without __index return nil.
        local plain = { a = 1 }
        assert(plain.nope == nil)
        local no_idx = setmetatable({ a = 1 }, { __tostring = function() return 'x' end })
        assert(no_idx.nope == nil)
    )");
    INFO(err);
    REQUIRE(err.empty());
}

TEST_CASE(
    "Hookless C-call fast path handles stack growth, yields, errors, multi-results, and hooks",
    "[lua_gc]") {
    Lua lua;
    lua_State* L = lua.L;

    // C function that forces a stack reallocation via lua_checkstack(L, 250).
    lua_register(L, "c_grow", [](lua_State* sL) -> int {
        const int want = static_cast<int>(luaL_checknumber(sL, 1));
        luaL_checkstack(sL, 250, "grow");
        for (int i = 1; i <= 200; ++i) lua_pushnumber(sL, i);
        lua_pop(sL, 200);
        for (int i = 1; i <= want; ++i) lua_pushnumber(sL, i * 10);
        return want;
    });

    // C function that yields its argument (CI_YIELD).
    lua_register(L, "c_yield", [](lua_State* sL) -> int {
        lua_pushnumber(sL, luaL_checknumber(sL, 1) + 1);
        return lua_yield(sL, 1);
    });

    // C function that raises a Lua error (tests savedpc line accuracy).
    lua_register(L, "c_boom", [](lua_State* sL) -> int { return luaL_error(sL, "kaboom"); });

    // C function that enables LUA_MASKRET mid-call.
    int ret_hooks = 0;
    lua_sethostdata(L, &ret_hooks);
    lua_register(L, "c_arm_ret_hook", [](lua_State* sL) -> int {
        lua_sethook(
            sL,
            [](lua_State* hL, lua_Debug* ar) {
                if (ar->event == LUA_HOOKRET) {
                    ++(*static_cast<int*>(lua_gethostdata(hL)));
                }
            },
            LUA_MASKRET, 0);
        lua_pushnumber(sL, 42);
        return 1;
    });

    const std::string err = lua.run(R"(
        -- 0, 1, 2, nil-padded, and MULTRET results across stack reallocation
        c_grow(0)
        local x = c_grow(1)
        assert(x == 10)
        local a, b, c = c_grow(2)
        assert(a == 10 and b == 20 and c == nil)
        local t = { c_grow(4) }
        assert(t[1] == 10 and t[2] == 20 and t[3] == 30 and t[4] == 40 and t[5] == nil)

        -- Tail call through C fast path
        local function tail_grow(k) return c_grow(k) end
        local p, q, r = tail_grow(3)
        assert(p == 10 and q == 20 and r == 30)

        -- Yield inside OP_CALL and OP_TAILCALL
        local function tail_yield(v) return c_yield(v) end
        local co = coroutine.create(function()
            local r1 = c_yield(5)
            local r2 = tail_yield(r1)
            return r2 * 2
        end)
        local ok1, y1 = coroutine.resume(co)
        assert(ok1 and y1 == 6)
        local ok2, y2 = coroutine.resume(co, 10)
        assert(ok2 and y2 == 11)
        local ok3, y3 = coroutine.resume(co, 7)
        assert(ok3 and y3 == 14)

        -- Error traceback reports exact line number from savedpc
        local ok_e, msg = pcall(function()
            local dummy = 1
            c_boom()
        end)
        assert(not ok_e and string.find(msg, 'kaboom', 1, true), msg)
        assert(string.find(msg, ':33:', 1, true), msg)

        -- Arming LUA_MASKRET from inside a C call triggers return hook
        local v = c_arm_ret_hook()
        assert(v == 42)
    )");
    lua_sethook(L, nullptr, 0, 0);
    lua_sethostdata(L, nullptr);
    INFO(err);
    REQUIRE(err.empty());
    CHECK(ret_hooks >= 1);
}

TEST_CASE("Freed small objects' memory is reused, and fused effect/projectile C helpers stay "
          "leak-free",
          "[lua_gc]") {
    lua_State* L = lua_open();
    luaopen_base(L);
    lua_setlazysweep(L, 1);

    const char* churn = R"(
        for round = 1, 3 do
            for i = 1, 300 do
                local t2 = { a = i, b = i + 1 }                 -- Node[2]
                local t4 = { a = i, b = 2, c = 3, d = 4 }       -- Node[4]
                local f0 = function() return 1 end              -- LClosure[0]
                local x = i
                local f1 = function() return x end              -- LClosure[1] + UpVal
                assert(t2.a == i and t4.d == 4 and f0() == 1 and f1() == i)
            end
        end
    )";
    REQUIRE(luaL_loadbuffer(L, churn, std::string(churn).size(), "pool_churn") == 0);
    REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
    for (int i = 0; i < 300; ++i) {
        lua_pushvec3(L, i, i + 1, i + 2);
        lua_pop(L, 1);
    }

    lua_setgcthreshold(L, 0);
    while (lua_sweepstep(L, 1000) == 0) {}

    const size_t reserved = luaA_reserved(G(L)->slab);

    // A second wave fits where the first was.
    REQUIRE(luaL_loadbuffer(L, churn, std::string(churn).size(), "pool_reuse") == 0);
    REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
    for (int i = 0; i < 128; ++i) {
        lua_pushvec3(L, i, i, i);
        lua_pop(L, 1);
    }
    CHECK(luaA_reserved(G(L)->slab) == reserved);

    // Fused IEffect ref push + destroy + projectile handle fast + string identity.
    const char* setup = R"(
        fx_mt = { __index = { kind = 'fx' } }
        proj_cls = { __index = { kind = 'proj' } }
        proj_cls.__index = proj_cls
    )";
    REQUIRE(luaL_loadbuffer(L, setup, std::string(setup).size(), "setup") == 0);
    REQUIRE(lua_pcall(L, 0, 0, 0) == 0);

    // Seed luaL_ref once so registry FREELIST_REF is initialized.
    lua_newtable(L);
    const int seed_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    luaL_unref(L, LUA_REGISTRYINDEX, seed_ref);

    lua_getglobal(L, "fx_mt");
    lua_pushhostkey(L, LUA_HOSTKEY_EFFECT_MT, "osc_ieffect_mt");
    lua_insert(L, -2);
    lua_rawset(L, LUA_REGISTRYINDEX);

    int fx_ref = LUA_NOREF;
    REQUIRE(lua_push_ieffect_fast_ref(L, 4242u, &fx_ref) == 1);
    REQUIRE(fx_ref >= 0);
    std::uint32_t destroyed_id = 0;
    CHECK(lua_destroy_ieffect_fast(L, -1, &destroyed_id) == 1);
    CHECK(destroyed_id == 4242u);
    lua_pushhostkey(L, LUA_HOSTKEY_DESTROYED, "_destroyed");
    lua_rawget(L, -2);
    CHECK(lua_toboolean(L, -1) != 0);
    lua_pop(L, 2);
    luaL_unref(L, LUA_REGISTRYINDEX, fx_ref);

    lua_getglobal(L, "proj_cls");
    const int proj_cls_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    int dummy_proj = 0;
    int proj_ref = LUA_NOREF;
    REQUIRE(lua_create_projectile_handle_fast(L, &dummy_proj, 77u, proj_cls_ref, &proj_ref) == 1);
    REQUIRE(proj_ref >= 0);
    void* got_obj = nullptr;
    std::uint64_t got_gen = 0;
    void* got_cunit = nullptr;
    const unsigned int flags = lua_get_cobject(L, -1, &got_obj, &got_gen, &got_cunit);
    CHECK(flags == (LUA_COBJECT_TABLE | LUA_COBJECT_OBJ | LUA_COBJECT_SIMGEN));
    CHECK(got_obj == &dummy_proj);
    CHECK(got_gen == 77u);
    CHECK(got_cunit == nullptr);
    lua_pop(L, 1);
    luaL_unref(L, LUA_REGISTRYINDEX, proj_ref);
    luaL_unref(L, LUA_REGISTRYINDEX, proj_cls_ref);

    lua_pushstring(L, "Muzzle01");
    lua_pushstring(L, "Muzzle01");
    const char* s1 = nullptr;
    size_t l1 = 0;
    const void* id1 = lua_string_identity(L, -2, &s1, &l1);
    const void* id2 = lua_string_identity(L, -1, nullptr, nullptr);
    CHECK(id1 != nullptr);
    CHECK(id1 == id2);
    CHECK(std::string(s1, l1) == "Muzzle01");
    lua_pop(L, 2);

    // Close mid-lazy-sweep to verify all 7 freelists drain with exact nblocks accounting.
    lua_setgcthreshold(L, 0);
    (void)lua_sweepstep(L, 32);
    lua_close(L);
}

TEST_CASE("Parallel GC round 2 giant-table splitting and parallel weak clearing match serial",
          "[lua_gc]") {
    auto run_giant_gc = [](bool parallel) {
        int gc_count = 0; // (before the state, whose closing runs __gc too)
        Lua lua;
        lua_State* L = lua.L;
        lua_setlazysweep(L, 1);
        lua_setmanualgc(L, 1);

        lua_sethostdata(L, &gc_count);
        lua_register(L, "make_ud", [](lua_State* sL) -> int {
            lua_newuserdata(sL, sizeof(int));
            lua_pushvalue(sL, 1);
            lua_setmetatable(sL, -2);
            return 1;
        });

        auto& pool = osc::WorkerPool::instance();
        const bool was_enabled = pool.enabled();
        if (parallel) {
            pool.set_enabled(true);
            lua_setparallelfor(
                L,
                [](void* pool_ud, size_t count, size_t grain, lua_ParallelTaskFn task,
                   void* task_ctx) {
                    static_cast<osc::WorkerPool*>(pool_ud)->parallel_for(
                        count, grain,
                        [task, task_ctx](size_t lo, size_t hi) { task(task_ctx, lo, hi); });
                },
                &pool, 8);
        }

        const char* script = R"(
            resuscitated_hits = 0
            ud_mt = { __gc = function(u) resuscitated_hits = resuscitated_hits + 1 end }

            -- Giant root table (>2048 array + >2048 hash) split in Wave 0, plus
            -- a giant nested table split in Wave 1+.
            giant_root = {}
            giant_nested = {}
            giant_root.nested = giant_nested
            for i = 1, 2600 do
                giant_root[i] = { id = i, tag = 'arr_' .. i }
                giant_root['hk_' .. i] = { id = -i }
                giant_nested[i] = { v = i * 2 }
                giant_nested['nk_' .. i] = 'nv_' .. i
            end

            -- Giant weak-value, weak-key, and weak-kv tables (>2048 entries each)
            wv = setmetatable({}, { __mode = 'v' })
            wk = setmetatable({}, { __mode = 'k' })
            wkv = setmetatable({}, { __mode = 'kv' })
            keep_vals = {}
            keep_keys = {}
            for i = 1, 2500 do
                local v = { i }
                wv[i] = v
                wv['s' .. i] = v
                if i <= 250 then keep_vals[i] = v end

                local k = { i }
                wk[k] = 'val_' .. i
                if i <= 200 then keep_keys[i] = k end

                local k2 = { i }
                local v2 = { i }
                wkv[k2] = v2
                if i <= 150 then
                    keep_keys[1000 + i] = k2
                    keep_vals[1000 + i] = v2
                end
            end
            -- Weak-key entry whose userdata key has a __gc finalizer: must survive
            -- until post-finalizer collection, matching Lua 5.0 semantics.
            local fin_ud = make_ud(ud_mt)
            wk[fin_ud] = 'ud_alive_for_finalizer'
        )";
        REQUIRE(lua.run(script).empty());

        // Run 3 consecutive GC cycles to exercise reusable ParMarkScratch and
        // ensure weak-table bits/disjointness hold across multiple cycles.
        for (int round = 0; round < 3; ++round) {
            lua.collect();
            lua.sweep_all(1 << 20);
        }

        const char* verify = R"(
            for i = 1, 2600 do
                assert(giant_root[i].id == i and giant_root[i].tag == 'arr_' .. i)
                assert(giant_root['hk_' .. i].id == -i)
                assert(giant_nested[i].v == i * 2 and giant_nested['nk_' .. i] == 'nv_' .. i)
            end
            local wv_n, wk_n, wkv_n = 0, 0, 0
            for k, v in pairs(wv) do wv_n = wv_n + 1 end
            for k, v in pairs(wk) do wk_n = wk_n + 1 end
            for k, v in pairs(wkv) do wkv_n = wkv_n + 1 end
            result_summary = wv_n .. ':' .. wk_n .. ':' .. wkv_n .. ':' .. resuscitated_hits
        )";
        REQUIRE(lua.run(verify).empty());
        lua_getglobal(L, "result_summary");
        std::string summary = lua_tostring(L, -1) ? lua_tostring(L, -1) : "";
        lua_pop(L, 1);

        if (parallel) {
            lua_setparallelfor(L, nullptr, nullptr, 0);
            pool.set_enabled(was_enabled);
        }
        return summary;
    };

    const std::string serial = run_giant_gc(false);
    const std::string parallel = run_giant_gc(true);
    CHECK(serial == "500:200:150:1");
    CHECK(parallel == serial);
}

TEST_CASE("VM hot-opcode fast paths preserve call/return/settable/gettable/tforloop/metatable "
          "semantics",
          "[lua_gc]") {
    Lua lua;

    const std::string err = lua.run(R"(
        -- 1. Lua-to-Lua OP_CALL / OP_RETURN: nil-fill of omitted params + stale stack
        local function dirty_stack()
            local a, b, c, d, e, f = 11, 22, 33, 44, 55, 66
            return a + b + c + d + e + f
        end
        local function check_nil_fill(x, y, z)
            local loc1, loc2
            assert(x == 7 and y == nil and z == nil and loc1 == nil and loc2 == nil)
            return x, 8, 9
        end
        assert(dirty_stack() == 231)
        local r1, r2, r3, r4 = check_nil_fill(7)
        assert(r1 == 7 and r2 == 8 and r3 == 9 and r4 == nil)
        -- Truncate extra arguments cleanly
        local function one_arg(a) return a * 3 end
        assert(one_arg(4, 99, 100, 101) == 12)
        -- 0 results, 1 result, multi-ret into table constructor
        local side = 0
        local function multi(a, b) side = side + 1 return a + 1, b + 2, a + b end
        multi(1, 2)
        assert(side == 1)
        local m1 = multi(10, 20)
        assert(m1 == 11)
        local mt_arr = { multi(3, 4) }
        assert(mt_arr[1] == 4 and mt_arr[2] == 6 and mt_arr[3] == 7 and mt_arr[4] == nil)

        -- 2. Open upvalue closing on Lua-to-Lua OP_RETURN
        local function make_adder(base)
            local x = base
            local function inc(d)
                x = x + d
                return x
            end
            return inc
        end
        local f1 = make_adder(10)
        local f2 = make_adder(100)
        assert(f1(5) == 15 and f1(2) == 17 and f2(1) == 101 and f1(0) == 17)

        -- 3. Deep recursion past BASIC_CI_SIZE + varargs + __call slow paths
        local function fib(n)
            if n <= 1 then return n end
            return fib(n - 1) + fib(n - 2)
        end
        assert(fib(12) == 144)
        local function vsum(...)
            local s = 0
            for i = 1, arg.n do s = s + arg[i] end
            return s
        end
        assert(vsum(1, 2, 3, 4, 5) == 15)
        local callable = setmetatable({ bias = 50 }, {
            __call = function(self, x) return self.bias + x end,
        })
        assert(callable(7) == 57)

        -- 4. Existing-slot OP_SETTABLE / OP_SETGLOBAL + index_cache & TABLE_NO_METATABLE_FIELD
        g_hot = 1
        g_hot = 2
        assert(g_hot == 2)
        local base_idx = { foo = 'old' }
        local proto_mt = { __index = base_idx }
        local inst = setmetatable({}, proto_mt)
        assert(inst.foo == 'old')       -- populates index_cache + TABLE_IS_INDEX_TARGET
        base_idx.foo = 'new'            -- must bump index_cache_epoch (not bypass!)
        assert(inst.foo == 'new')

        -- TABLE_NO_METATABLE_FIELD caching & invalidation on __metatable write
        local pmt = { tag = 1 }
        local pobj = setmetatable({}, pmt)
        assert(getmetatable(pobj) == pmt)  -- sets TABLE_NO_METATABLE_FIELD
        assert(getmetatable(pobj) == pmt)  -- cached hit
        pmt.__metatable = 'locked'         -- must clear TABLE_NO_METATABLE_FIELD
        assert(getmetatable(pobj) == 'locked')
        local ok_sm = pcall(setmetatable, pobj, {})
        assert(not ok_sm)

        -- 5. OP_GETTABLE / OP_SETTABLE integer array fast path + edge keys + __newindex on hole
        local ni_hits = 0
        local arr_t = setmetatable({ 10, 20, nil, 40 }, {
            __index = function(_, k) return 'idx_' .. tostring(k) end,
            __newindex = function(t, k, v) ni_hits = ni_hits + 1 rawset(t, k, v) end,
        })
        assert(arr_t[1] == 10 and arr_t[2] == 20 and arr_t[4] == 40)
        assert(arr_t[3] == 'idx_3' and arr_t[0] == 'idx_0' and arr_t[1.5] == 'idx_1.5')
        assert(arr_t[1e20] == 'idx_' .. tostring(1e20))
        arr_t[2] = 200                  -- existing non-nil array slot: no __newindex
        assert(arr_t[2] == 200 and ni_hits == 0)
        arr_t[3] = 300                  -- nil hole: MUST trigger __newindex
        assert(arr_t[3] == 300 and ni_hits == 1)

        -- 6. OP_TFORLOOP dense array-step + mixed hash/array + sparse holes
        local mix = { 10, nil, 30, 40 }
        mix.a = 100
        mix.b = 200
        local sum_k, sum_v, count = 0, 0, 0
        for k, v in pairs(mix) do
            count = count + 1
            if type(k) == 'number' then sum_k = sum_k + k end
            sum_v = sum_v + v
        end
        assert(count == 5 and sum_k == 8 and sum_v == 380)
        -- Pure dense array (lsizenode == 0)
        local dense = { 5, 6, 7, 8 }
        local dsum = 0
        for i, v in pairs(dense) do dsum = dsum + i * v end
        assert(dsum == 1*5 + 2*6 + 3*7 + 4*8)
    )");
    INFO(err);
    REQUIRE(err.empty());
}

TEST_CASE("OP_TFORLOOP switch-dispatch under LUA_MASKCOUNT hook terminates cleanly",
          "[lua_gc][lua]") {
    Lua lua;
    lua_State* L = lua.L;

    // Force luaV_execute() into hooked_loop (switch-based dispatch, matching MSVC's
    // non-computed-goto loop) and abort if any loop ever runs away.
    static int hook_hits = 0;
    hook_hits = 0;
    lua_sethook(
        L,
        [](lua_State* hl, lua_Debug*) {
            if (++hook_hits > 10000) {
                luaL_error(hl, "OP_TFORLOOP hook iteration limit exceeded");
            }
        },
        LUA_MASKCOUNT, 100);

    const std::string err = lua.run(R"(
        -- Exact Lua 5.0 bare-table OP_TFORPREP/OP_TFORLOOP pattern from BuildRuleHarness
        local seen = {}
        local n_bare = 0
        for _, id in {'a', 'b'} do
            n_bare = n_bare + 1
            seen[id] = true
        end
        assert(n_bare == 2 and seen.a and seen.b)

        -- Dense array via pairs()
        local dense = { 5, 6, 7, 8 }
        local dsum, dcnt = 0, 0
        for i, v in pairs(dense) do
            dcnt = dcnt + 1
            dsum = dsum + i * v
        end
        assert(dcnt == 4 and dsum == 1*5 + 2*6 + 3*7 + 4*8)

        -- Mixed array + sparse holes + hash entries via pairs()
        local mix = { 10, nil, 30, 40 }
        mix.x = 100
        mix.y = 200
        local mcnt, msum = 0, 0
        for _, v in pairs(mix) do
            mcnt = mcnt + 1
            msum = msum + v
        end
        assert(mcnt == 5 and msum == 380)
    )");
    lua_sethook(L, nullptr, 0, 0);
    INFO(err);
    REQUIRE(err.empty());
    CHECK(hook_hits > 0);
}

TEST_CASE("Frozen tables that hold the same share it, and each stays its own to scripts",
          "[lua_gc]") {
    Lua lua;
    lua_State* L = lua.L;
    luaopen_math(L);
    lua_settop(L, 0);
    lua_setlazysweep(L, 1);
    // Curves' points as blueprints have them, by name and by place; two tables that differ in one
    // value; and one that holds another table, which is never shared.
    REQUIRE(lua.run(R"(
        bp = { points = {}, lists = {}, nests = {} }
        for i = 1, 300 do
            bp.points[i] = { x = 1, y = 2.5, name = 'point', on = true }
            bp.lists[i] = { 'LAND', 'MOBILE', 3 }
            bp.nests[i] = { sub = { 1, 2 } }
        end
        bp.odd = { x = 1, y = 2.25, name = 'point', on = true }
    )")
                .empty());
    lua.collect();
    lua.sweep_all(1000);
    const int before = lua.kb();
    lua.freeze("bp");
    lua_sharefrozen(L);
    CHECK(lua.kb() < before - 30);
    const auto parts = [L](const char* list, int i) {
        lua_getglobal(L, "bp");
        lua_pushstring(L, list);
        lua_gettable(L, -2);
        lua_rawgeti(L, -1, i);
        const auto* t = static_cast<const Table*>(lua_topointer(L, -1));
        lua_pop(L, 3);
        return t;
    };
    CHECK(parts("points", 1) != parts("points", 2)); // two tables still
    CHECK(parts("points", 1)->node == parts("points", 2)->node);
    CHECK(parts("lists", 1)->array == parts("lists", 300)->array);

    REQUIRE(lua.run(R"(
        assert(bp.points[1] ~= bp.points[2] and bp.odd.y == 2.25)
        -- a write to one, whichever owns the parts, is seen in that one alone
        for i = 1, 300, 50 do bp.points[i].x = i end
        for i = 2, 300, 50 do bp.points[i].added = { i } end
        for i = 3, 300, 50 do bp.points[i].name = nil end
        for i = 1, 300, 50 do bp.lists[i][4] = 'NAVAL' end
        for i = 2, 300, 50 do table.insert(bp.lists[i], 'AIR') end
        for i = 3, 300, 50 do table.remove(bp.lists[i]) end
        for i = 4, 300, 50 do table.setn(bp.lists[i], 2) end
        for i = 5, 300, 50 do rawset(bp.lists[i], 1, 'SEA') end
    )")
                .empty());
    const char* const check = R"(
        for i = 1, 300 do
            local p, k = bp.points[i], math.mod(i, 50)
            assert(p.x == (k == 1 and i or 1) and p.y == 2.5 and p.on == true)
            assert(k == 2 and p.added[1] == i or p.added == nil)
            assert(p.name == (k ~= 3 and 'point' or nil))
            local n = 0
            for _ in pairs(p) do n = n + 1 end
            assert(n == 4 + (k == 2 and 1 or 0) - (k == 3 and 1 or 0))
            local l = bp.lists[i]
            assert(l[1] == (k == 5 and 'SEA' or 'LAND') and l[2] == 'MOBILE')
            assert(l[3] == (k ~= 3 and 3 or nil))
            assert(l[4] == (k == 1 and 'NAVAL' or k == 2 and 'AIR' or nil))
            if k == 4 then assert(table.getn(l) == 2) end
            if k == 2 then assert(table.getn(l) == 4) end
            assert(bp.nests[i].sub[2] == 2)
        end
    )";
    CHECK(lua.run(check).empty());
    // What was written lives through collections, with garbage to take its place
    for (int i = 0; i < 3; ++i) {
        REQUIRE(lua.run(kGarbage).empty());
        lua.collect();
        lua.sweep_all(5000);
        CHECK(lua.run(check).empty());
    }
    // (Under ASan and LeakSanitizer, closing fails on parts freed twice or never)
}

TEST_CASE("What a frozen class or table takes on later lives, collection after collection",
          "[lua_gc]") {
    const bool parallel = GENERATE(false, true);
    CAPTURE(parallel);
    Lua lua;
    lua_State* L = lua.L;
    lua_setlazysweep(L, 1);
    auto& pool = osc::WorkerPool::instance();
    const bool was_enabled = pool.enabled();
    if (parallel) {
        pool.set_enabled(true);
        lua_setparallelfor(
            L,
            [](void* pool_ud, size_t count, size_t grain, lua_ParallelTaskFn task, void* task_ctx) {
                static_cast<osc::WorkerPool*>(pool_ud)->parallel_for(
                    count, grain,
                    [task, task_ctx](size_t lo, size_t hi) { task(task_ctx, lo, hi); });
            },
            &pool, 4);
    }
    // Class tables that hold closures over locals: frozen roots, whose unfrozen holdings the
    // collector keeps a list of.
    REQUIRE(lua.run(R"(
        classes = {}
        for i = 1, 200 do
            local count = { i }
            classes[i] = { Get = function() return count end, tag = 'c' }
        end
    )")
                .empty());
    lua.freeze("classes");
    lua_sharefrozen(L);
    const auto churn = [&] {
        REQUIRE(lua.run(kGarbage).empty());
        lua.collect();
        lua.sweep_all(5000);
    };
    churn();
    churn();
    const std::string got = lua.run(R"(
        for i = 1, 200 do assert(classes[i].Get()[1] == i) end
        classes[7].late = { 'late' }                      -- into a root on the list
        classes[8].Get = function() return { 'new' } end  -- in place of what is on it
        classes[201] = { fresh = { 1 } }                  -- into one that held only frozen tables
        classes[9].Get()[1] = { 'deep' }                  -- under a closure
    )");
    INFO(got);
    REQUIRE(got.empty());
    for (int i = 0; i < 3; ++i) {
        churn();
        const std::string err = lua.run(R"(
            assert(classes[7].late[1] == 'late' and classes[7].Get()[1] == 7)
            assert(classes[8].Get()[1] == 'new')
            assert(classes[201].fresh[1] == 1)
            assert(classes[9].Get()[1][1] == 'deep')
            for i = 10, 200 do assert(classes[i].Get()[1] == i) end
        )");
        INFO(err);
        REQUIRE(err.empty());
    }
    // Let go of again, it goes: the list is not what keeps it
    REQUIRE(lua.run(R"(
        weak = setmetatable({}, { __mode = 'v' })
        weak[1] = classes[7].late
        classes[7].late = nil
        weak[2] = classes[8].Get
        classes[8].Get = nil
    )")
                .empty());
    churn();
    churn();
    CHECK(lua.run("assert(weak[1] == nil and weak[2] == nil)").empty());
    pool.set_enabled(was_enabled);
}

TEST_CASE("Closing a state frees it all, though its coroutines' locals still have to be linked",
          "[lua_gc]") {
    // Each coroutine left waiting closes its open upvalues as it is freed, which links them with
    // the collectable objects: thousands of them, amid the sweep of all there is, whatever number
    // of chains that has by then. (ASan and LeakSanitizer see what goes wrong.)
    const int tables = GENERATE(0, 5000, 12000, 20000);
    CAPTURE(tables);
    Lua lua;
    lua_setmanualgc(lua.L, 1);
    const std::string err = lua.run(R"(
        waiting, kept = {}, {}
        for i = 1, 2500 do
            local co = coroutine.create(function()
                local a, b, c, d = { i }, { i }, { i }, { i }
                kept[i] = function() return a, b, c, d end
                coroutine.yield()
            end)
            coroutine.resume(co)
            waiting[i] = co
        end
        for i = 1, )" + std::to_string(tables) +
                                    R"( do kept[-i] = { i } end
    )");
    INFO(err);
    REQUIRE(err.empty());
    if (tables % 2000 == 0) lua.collect(); // some with every object on a chain, some not
}

TEST_CASE("A frozen class's metatable made weak later on makes it weak", "[lua_gc]") {
    Lua lua;
    REQUIRE(lua.run(R"(
        meta = { __index = { shared = 1 } }
        roots = {}
        for i = 1, 50 do
            local own = { i }
            roots[i] = setmetatable({ Get = function() return own end }, meta)
        end
    )")
                .empty());
    lua_getglobal(lua.L, "roots");
    lua_freeze_static_tree(lua.L, -1);
    lua_rawgeti(lua.L, -1, 1);
    REQUIRE(lua_isfrozen(lua.L, -1) == 1);
    lua_getmetatable(lua.L, -1);
    REQUIRE(lua_isfrozen(lua.L, -1) == 1);
    lua_pop(lua.L, 3);
    lua.collect();
    lua.collect();
    REQUIRE(lua.run("for i = 1, 50 do assert(roots[i].Get()[1] == i) end").empty());
    REQUIRE(lua.run("meta.__mode = 'v'").empty());
    lua.collect();
    CHECK(lua.run("for i = 1, 50 do assert(roots[i].Get == nil) end").empty());
}
