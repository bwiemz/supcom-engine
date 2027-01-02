#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "core/worker_pool.hpp"
#include "support/raw_lua.hpp"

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

#include <string>

using osc::test::raw_lua::kGarbage;
using osc::test::raw_lua::Lua;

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
