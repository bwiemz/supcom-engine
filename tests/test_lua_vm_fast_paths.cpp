#include <catch2/catch_test_macros.hpp>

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

#include <array>
#include <cstdint>
#include <string>

using osc::test::raw_lua::Lua;

namespace {

int array_size(const Table* t) {
    // NOLINTNEXTLINE(bugprone-casting-through-void): lobject.h's macro, for C
    return sizearray(t);
}

} // namespace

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
