// The sim's Lua collections (M224g): a lazy sweep, and frozen tables. What a
// program can see must not change -- values stay, garbage goes, weak tables
// clear as before -- whatever the collector skips or leaves for later.

#include <catch2/catch_test_macros.hpp>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include <lgc.h>
#include <lhost.h>
#include <llimits.h>
#include <lstate.h>
#include <lstring.h>
#include <ltable.h>

#include <array>
#include <cstdint>
#include <string>

namespace {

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
    // Lua would have collected each time its heap doubled
    CHECK(lua.kb() - before >= 4 * one);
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
    CHECK(arr_tbl->sizearray == 5);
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
    CHECK(hash_tbl->sizearray == 0);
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
    CHECK(vtbl->sizearray == 3);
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

TEST_CASE("Coroutine pool recycles threads across GC cycles and drains cleanly on lua_close",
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

    // Collect and sweep to populate and exercise the thread/stack/CI pools.
    lua_setgcthreshold(L, 0);
    while (lua_sweepstep(L, 500) == 0) {}
    CHECK(G(L)->nthread_pool > 0);
    CHECK(G(L)->nthread_pool <= THREAD_POOL_MAX);
    CHECK(G(L)->nstack_pool > 0);
    CHECK(G(L)->nci_pool > 0);

    // Reuse pooled coroutines in a second wave, then close mid-lazy-sweep to verify
    // drain_thread_pools + exact nblocks accounting under lua_assert & ASan/LSan.
    REQUIRE(luaL_loadbuffer(L, script, std::string(script).size(), "co_pool_reuse") == 0);
    REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
    lua_setgcthreshold(L, 0);
    (void)lua_sweepstep(L, 32);
    lua_close(L);
}
