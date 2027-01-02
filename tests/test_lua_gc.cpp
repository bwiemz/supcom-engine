#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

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

#include <cstdint>
#include <string>

using osc::test::raw_lua::kGarbage;
using osc::test::raw_lua::Lua;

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
