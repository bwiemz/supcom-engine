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

#include <array>
#include <cstdint>
#include <string>

using osc::test::raw_lua::kGarbage;
using osc::test::raw_lua::Lua;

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
