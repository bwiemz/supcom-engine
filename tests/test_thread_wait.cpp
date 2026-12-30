#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "log_capture.hpp"
#include "lua/engine_bindings.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "sim/manipulator.hpp"
#include "sim/saved_game.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/thread_manager.hpp"
#include "sim/unit.hpp"
#include "sim/waitable.hpp"
#include "ui/ui_control.hpp"

#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

namespace {

struct TestWait : osc::sim::Waitable {
    bool is_done() const override { return false; }
    bool is_cancelled() const override { return false; }
};

TestWait* g_wait = nullptr;

/// Park() -- WaitFor(g_wait)
int park(lua_State* L) {
    lua_pushlightuserdata(L, static_cast<osc::sim::Waitable*>(g_wait));
    return lua_yield(L, 1);
}

/// Sleep(n) -- WaitTicks(n)
int sleep_ticks(lua_State* L) {
    lua_pushnumber(L, luaL_checknumber(L, 1));
    return lua_yield(L, 1);
}

/// Fork global function `name`; returns the thread's registry ref.
int fork(osc::sim::ThreadManager& tm, lua_State* L, const char* name) {
    lua_settop(L, 0);
    lua_pushstring(L, name);
    lua_rawget(L, LUA_GLOBALSINDEX);
    tm.fork_thread(L);
    lua_pushstring(L, "_c_ref");
    lua_rawget(L, -2);
    const int ref = static_cast<int>(lua_tonumber(L, -1));
    lua_settop(L, 0);
    return ref;
}

bool global_true(lua_State* L, const char* name) {
    lua_pushstring(L, name);
    lua_rawget(L, LUA_GLOBALSINDEX);
    const bool v = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return v;
}

} // namespace

TEST_CASE("WaitFor: a wake reaches only the thread that waited", "[threads]") {
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    osc::sim::ThreadManager tm(L);
    TestWait wait;
    g_wait = &wait;
    lua_register(L, "Park", park);
    lua_register(L, "Sleep", sleep_ticks);
    REQUIRE(state.do_string(R"(
        function waiter() Park() waiter_resumed = true end
        function sleeper() Sleep(1000) sleeper_resumed = true end
    )"));

    // A thread parks on the waitable, then is killed: its registry ref
    // goes back to Lua's free list...
    const int killed = fork(tm, L, "waiter");
    tm.resume_all(1);
    REQUIRE(wait.has_waiting_thread());
    tm.kill_thread(killed);
    tm.resume_all(2); // releases the dead thread's ref

    // ... and a new, unrelated thread gets it.
    const int reused = fork(tm, L, "sleeper");
    REQUIRE(reused == killed);
    tm.resume_all(3); // sleeps 1000 ticks

    // The old wait ends: it must not wake the sleeper.
    tm.wake(wait, 4);
    tm.resume_all(5);
    CHECK_FALSE(global_true(L, "sleeper_resumed"));
    CHECK_FALSE(wait.has_waiting_thread());

    // A live waiter is woken.
    fork(tm, L, "waiter");
    tm.resume_all(6);
    REQUIRE(wait.has_waiting_thread());
    tm.wake(wait, 7);
    tm.resume_all(7);
    CHECK(global_true(L, "waiter_resumed"));
    g_wait = nullptr;
}

TEST_CASE("KillThread: a stale handle can't kill the thread that took its ref", "[threads]") {
    // A trash bag keeps a finished thread's handle; its ref goes back to
    // Lua's free list and a new thread gets it. Destroying the bag must not
    // kill the new thread (a unit's death thread was killed this way, so
    // the unit never died).
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    osc::sim::ThreadManager tm(L);
    tm.register_in_registry(L);
    lua_register(L, "Sleep", sleep_ticks);
    REQUIRE(state.do_string(R"(
        function quick() end
        function sleeper() Sleep(1000) sleeper_resumed = true end
    )"));

    lua_settop(L, 0);
    lua_pushstring(L, "quick");
    lua_rawget(L, LUA_GLOBALSINDEX);
    tm.fork_thread(L);
    lua_pushstring(L, "stale");
    lua_pushvalue(L, -2);
    lua_rawset(L, LUA_GLOBALSINDEX); // stale = the quick thread's handle
    lua_pushstring(L, "_c_ref");
    lua_rawget(L, -2);
    const int quick_ref = static_cast<int>(lua_tonumber(L, -1));
    lua_settop(L, 0);
    tm.resume_all(1); // it finishes
    tm.resume_all(2); // and its ref is released

    const int sleeper_ref = fork(tm, L, "sleeper");
    REQUIRE(sleeper_ref == quick_ref); // the ref is reused
    tm.resume_all(3);
    REQUIRE(tm.active_count() == 1);

    REQUIRE(state.do_string("stale:Destroy()"));
    tm.resume_all(4);
    CHECK(tm.active_count() == 1); // the sleeper lives on
}

TEST_CASE("A thread's handle lives as long as the thread, even in a weak table", "[threads]") {
    // Retail keeps threads in trash bags, which are weak tables. A handle
    // collected from one was never killed when the bag was destroyed: a
    // disbanded platoon's threads ran on.
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    osc::sim::ThreadManager tm(L);
    tm.register_in_registry(L);
    lua_register(L, "Sleep", sleep_ticks);
    REQUIRE(state.do_string(R"(
        function sleeper() Sleep(1000) end
        bag = setmetatable({}, {__mode = 'v'})
    )"));
    lua_settop(L, 0);
    lua_pushstring(L, "sleeper");
    lua_rawget(L, LUA_GLOBALSINDEX);
    tm.fork_thread(L);
    lua_pushstring(L, "bag");
    lua_rawget(L, LUA_GLOBALSINDEX);
    lua_pushvalue(L, -2);
    lua_rawseti(L, -2, 1); // bag[1] = the handle, held nowhere else
    lua_settop(L, 0);
    tm.resume_all(1);

    lua_setgcthreshold(L, 0); // a full collection
    REQUIRE(state.do_string("kept = bag[1] ~= nil; if kept then bag[1]:Destroy() end"));
    CHECK(global_true(L, "kept"));
    tm.resume_all(2); // the killed thread is released
    CHECK(tm.active_count() == 0);

    lua_setgcthreshold(L, 0);
    REQUIRE(state.do_string("gone = bag[1] == nil"));
    CHECK(global_true(L, "gone")); // and now its handle can go
}

TEST_CASE("SuspendCurrentThread sleeps until ResumeThread, as SingleEvent waits", "[threads]") {
    // SimCamera's WaitFor: OnEvent(ResumeThread, CurrentThread()), then
    // SuspendCurrentThread(); the UI's callback sets the event later.
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    osc::sim::ThreadManager tm(L);
    tm.register_in_registry(L);
    lua_register(L, "Sleep", sleep_ticks);
    lua_register(L, "CurrentThread", osc::sim::ThreadManager::lua_current_thread);
    lua_register(L, "SuspendCurrentThread", osc::sim::ThreadManager::lua_suspend_current_thread);
    lua_register(L, "ResumeThread", osc::sim::ThreadManager::lua_resume_thread);
    REQUIRE(state.do_string(R"(
        resumed = 0
        outside = CurrentThread()
        function waiter()
            me = CurrentThread()
            SuspendCurrentThread()
            resumed = resumed + 1
        end
        function sleeper() Sleep(1000) sleeper_resumed = true end
    )"));
    CHECK_FALSE(global_true(L, "outside")); // no thread: nil

    lua_settop(L, 0);
    lua_pushstring(L, "waiter");
    lua_rawget(L, LUA_GLOBALSINDEX);
    tm.fork_thread(L);
    lua_pushstring(L, "handle");
    lua_pushvalue(L, -2);
    lua_rawset(L, LUA_GLOBALSINDEX);
    lua_settop(L, 0);
    for (osc::u32 tick = 1; tick <= 50; ++tick) tm.resume_all(tick);
    REQUIRE(state.do_string("same = me == handle"));
    CHECK(global_true(L, "same")); // CurrentThread is ForkThread's handle
    CHECK(state.do_string("assert(resumed == 0)"));
    CHECK(tm.active_count() == 1);

    REQUIRE(state.do_string("ResumeThread(me)"));
    tm.resume_all(51);
    CHECK(state.do_string("assert(resumed == 1)"));
    CHECK(tm.active_count() == 0);

    // ResumeThread ends a WaitTicks too: CLuaTask clears the thread's pending frames
    lua_settop(L, 0);
    lua_pushstring(L, "sleeper");
    lua_rawget(L, LUA_GLOBALSINDEX);
    tm.fork_thread(L);
    lua_pushstring(L, "sleeping");
    lua_pushvalue(L, -2);
    lua_rawset(L, LUA_GLOBALSINDEX);
    lua_settop(L, 0);
    tm.resume_all(52);
    REQUIRE(state.do_string("ResumeThread(sleeping)"));
    tm.resume_all(53);
    CHECK(global_true(L, "sleeper_resumed"));
    // Nor does a stale handle (another thread's serial) wake a suspended one
    lua_settop(L, 0);
    lua_pushstring(L, "waiter");
    lua_rawget(L, LUA_GLOBALSINDEX);
    tm.fork_thread(L);
    lua_settop(L, 0);
    tm.resume_all(54);
    REQUIRE(state.do_string("ResumeThread({_c_ref = me._c_ref, _c_serial = me._c_serial + 99})"));
    tm.resume_all(55);
    CHECK(state.do_string("assert(resumed == 1)"));
    REQUIRE(state.do_string("ResumeThread(me)"));
    tm.resume_all(56);
    CHECK(state.do_string("assert(resumed == 2)"));
}

namespace {

osc::sim::ThreadManager* g_manager = nullptr;
osc::u32 g_tick = 0;

/// Signal() -- g_wait's event is set as Moho's setters set it
int signal(lua_State*) {
    g_manager->wake(*g_wait, g_tick);
    return 0;
}

std::string global_text(lua_State* L, const char* name) {
    lua_pushstring(L, name);
    lua_rawget(L, LUA_GLOBALSINDEX);
    std::string v = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    return v;
}

} // namespace

TEST_CASE("A thread WaitFor wakes between passes runs after the threads before it", "[threads]") {
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    osc::sim::ThreadManager tm(L);
    TestWait wait;
    g_wait = &wait;
    lua_register(L, "Park", park);
    lua_register(L, "Sleep", sleep_ticks);
    REQUIRE(state.do_string(R"(
        log = ''
        function waiter() Park() log = log .. 'W' end
        function ticker() while true do log = log .. 'T' Sleep(1) end end
    )"));
    fork(tm, L, "waiter");
    fork(tm, L, "ticker");
    tm.resume_all(1);
    REQUIRE(wait.has_waiting_thread());
    tm.wake(wait, 1);
    tm.resume_all(2);
    CHECK(global_text(L, "log") == "TTW");
    g_wait = nullptr;
}

TEST_CASE("A thread another thread's signal wakes runs in that pass, after the rest", "[threads]") {
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    osc::sim::ThreadManager tm(L);
    TestWait wait;
    g_wait = &wait;
    g_manager = &tm;
    lua_register(L, "Park", park);
    lua_register(L, "Sleep", sleep_ticks);
    lua_register(L, "Signal", signal);
    REQUIRE(state.do_string(R"(
        log = ''
        function waiter() Park() log = log .. 'W' end
        function setter() Sleep(2) Signal() log = log .. 'S' end
        function other() Sleep(2) log = log .. 'O' end
    )"));
    fork(tm, L, "waiter");
    fork(tm, L, "setter");
    fork(tm, L, "other");
    g_tick = 1;
    tm.resume_all(1);
    REQUIRE(wait.has_waiting_thread());
    g_tick = 2;
    tm.resume_all(2);
    CHECK(global_text(L, "log") == "SOW");
    g_wait = nullptr;
    g_manager = nullptr;
}

TEST_CASE("The UI's KillThread ends a thread its ForkThread made", "[threads][ui]") {
    osc::lua::LuaState state;
    osc::ui::UIControlRegistry registry;
    osc::lua::register_blueprint_bindings(state);
    osc::lua::register_ui_bindings(state, registry);
    lua_State* L = state.raw();
    osc::sim::ThreadManager tm(L);
    lua_pushstring(L, "__osc_ui_thread_manager");
    lua_pushlightuserdata(L, &tm);
    lua_rawset(L, LUA_REGISTRYINDEX);

    REQUIRE(state.do_string("n = 0 t = ForkThread(function() while true do n = n + 1 "
                            "WaitTicks(1) end end)"));
    tm.resume_all(1);
    tm.resume_all(2);
    REQUIRE(state.do_string("KillThread(t) before = n"));
    tm.resume_all(3);
    tm.resume_all(4);
    REQUIRE(state.do_string("assert(n == before, 'ran on after KillThread')"));
    CHECK(tm.active_count() == 0);
}

TEST_CASE("A thread yielding n ticks runs again n - 1 ticks later as Moho's", "[threads]") {
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    osc::sim::ThreadManager tm(L);
    lua_register(L, "Sleep", sleep_ticks);
    REQUIRE(state.do_string(R"(
        now = 0
        function waits()
            local a = now
            Sleep(1)
            one = now - a
            a = now
            Sleep(5)
            five = now - a
            a = now
            Sleep(20)
            twenty = now - a
            a = now
            Sleep(0)
            zero = now - a
        end
    )"));
    fork(tm, L, "waits");
    for (osc::u32 tick = 1; tick <= 40; ++tick) {
        REQUIRE(state.do_string("now = " + std::to_string(tick)));
        tm.resume_all(tick);
    }
    CHECK(state.do_string("assert(one == 1, one)"));
    CHECK(state.do_string("assert(five == 4, five)"));
    CHECK(state.do_string("assert(twenty == 19, twenty)"));
    CHECK(state.do_string("assert(zero == 0, zero)"));
}

TEST_CASE("A thread's first yielded value is its tick count, and without one it ends as Moho's",
          "[threads]") {
    struct Yield {
        const char* values;
        int runs_at; // 0: never again
        const char* warning;
    };
    const char* const negative = "Invalid args to yield(); tick count must be >=0";
    const char* const no_count = "Invalid args to yield(); expected tick count";
    const Yield yield = GENERATE_COPY(values<Yield>({{"", 0, nullptr},
                                                     {"nil", 0, no_count},
                                                     {"'5'", 0, no_count},
                                                     {"{}", 0, no_count},
                                                     {"-1", 0, negative},
                                                     {"-0.5", 1, nullptr},
                                                     {"0", 1, nullptr},
                                                     {"1", 2, nullptr},
                                                     {"3", 3, nullptr},
                                                     {"'x', 1", 0, no_count},
                                                     {"nil, 3", 0, no_count},
                                                     {"3, 1", 3, nullptr},
                                                     {"1, 'x'", 2, nullptr}}));
    const int budget = GENERATE(0, 100000);
    CAPTURE(yield.values, budget);
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    osc::sim::ThreadManager tm(L);
    tm.set_instruction_budget(budget);
    REQUIRE(state.do_string(std::string("ran = 0 now = 0 function yields() coroutine.yield(") +
                            yield.values + ") ran = now end"));
    fork(tm, L, "yields");
    const osc::test::LogCapture log;
    for (int tick = 1; tick <= 6; ++tick) {
        REQUIRE(state.do_string("now = " + std::to_string(tick)));
        tm.resume_all(static_cast<osc::u32>(tick));
        CHECK(tm.active_count() == (tick < yield.runs_at ? 1u : 0u));
    }
    CHECK(global_text(L, "ran") == std::to_string(yield.runs_at));
    CHECK(log.count("Invalid args") == (yield.warning ? 1u : 0u));
    if (yield.warning) {
        CHECK(log.count(yield.warning) == 1);
    }
}

TEST_CASE("A thread forked by a running thread runs the same tick after the rest", "[threads]") {
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    osc::sim::ThreadManager tm(L);
    tm.register_in_registry(L);
    lua_register(L, "Sleep", sleep_ticks);
    lua_register(L, "ForkThread", [](lua_State* s) {
        lua_pushstring(s, "osc_thread_mgr");
        lua_rawget(s, LUA_REGISTRYINDEX);
        auto* m = static_cast<osc::sim::ThreadManager*>(lua_touserdata(s, -1));
        lua_pop(s, 1);
        return m->fork_thread(s);
    });
    REQUIRE(state.do_string(R"(
        now = 0
        order = ''
        function parent()
            ForkThread(function() child_at = now order = order .. 'c' end)
            order = order .. 'p'
            Sleep(1)
        end
        function other() order = order .. 'o' end
    )"));
    fork(tm, L, "parent");
    fork(tm, L, "other");
    REQUIRE(state.do_string("now = 1"));
    tm.resume_all(1);
    CHECK(state.do_string("assert(child_at == 1, child_at)"));
    CHECK(state.do_string("assert(order == 'poc', order)"));
}

TEST_CASE("ThreadManager O(1) slots, packed wake_ticks, and lazy fork-site preserve FIFO order "
          "across 1,000+ coroutines",
          "[threads]") {
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    osc::sim::ThreadManager tm(L);
    tm.register_in_registry(L);
    lua_register(L, "Sleep", sleep_ticks);
    lua_register(L, "Park", park);
    lua_register(L, "CurrentThread", osc::sim::ThreadManager::lua_current_thread);
    lua_register(L, "SuspendCurrentThread", osc::sim::ThreadManager::lua_suspend_current_thread);
    lua_register(L, "ResumeThread", osc::sim::ThreadManager::lua_resume_thread);
    lua_register(L, "ForkThread", [](lua_State* s) {
        lua_pushstring(s, "osc_thread_mgr");
        lua_rawget(s, LUA_REGISTRYINDEX);
        auto* m = static_cast<osc::sim::ThreadManager*>(lua_touserdata(s, -1));
        lua_pop(s, 1);
        return m->fork_thread(s);
    });

    TestWait wait;
    g_wait = &wait;
    REQUIRE(state.do_string(R"(
        done_order = {}
        done_n = 0
        handles = {}
        suspended_handles = {}
        susp_n = 0
        function record(id)
            done_n = done_n + 1
            done_order[done_n] = id
        end
        function sleeper_fn(id, delay)
            Sleep(delay)
            record(id)
        end
        function susp_fn(id)
            susp_n = susp_n + 1
            suspended_handles[susp_n] = CurrentThread()
            SuspendCurrentThread()
            record(id)
        end
        function self_kill_fn(id)
            CurrentThread():Destroy()
            Sleep(2)
            record(id)
        end
        function spawn_all()
            local d = 2
            for i = 1, 1024 do
                if i == 500 then
                    handles[i] = ForkThread(self_kill_fn, i)
                elseif i == 600 or i == 900 then
                    handles[i] = ForkThread(susp_fn, i)
                else
                    handles[i] = ForkThread(sleeper_fn, i, d)
                    d = d + 1
                    if d > 5 then d = 2 end
                end
            end
        end
        spawn_all()
    )"));
    REQUIRE(tm.active_count() == 1024);

    // Kill every 4th coroutine before first resume (256 killed; note 500, 600, 900 are % 4 == 0,
    // so only kill i % 4 == 1 to keep 500, 600, 900 alive for their specific checks).
    REQUIRE(state.do_string(R"(
        for i = 1, 1024, 4 do
            handles[i]:Destroy()
        end
    )"));
    CHECK(tm.active_count() == 768);

    // Tick 1: all surviving 768 run initial body; 500 self-kills, 600 & 900 suspend, rest sleep.
    tm.resume_all(1);
    CHECK(tm.active_count() == 767);

    // describe_threads lazily formats fork-site strings ("...:line") for live threads.
    const auto desc = tm.describe_threads();
    REQUIRE(desc.size() == 767);
    CHECK(desc.front().find("forked at ") != std::string::npos);
    CHECK(desc.front().find(':') != std::string::npos);

    // Run through tick 6 so all sleepers (delays 2..5 -> ticks 2..5) finish in exact FIFO order.
    for (osc::u32 tick = 2; tick <= 6; ++tick) {
        tm.resume_all(tick);
    }
    CHECK(tm.active_count() == 2); // only suspended 600 and 900 remain

    // Resume suspended 600 and 900 via O(1) ResumeThread.
    REQUIRE(state.do_string(R"(
        ResumeThread(suspended_handles[1])
        ResumeThread(suspended_handles[2])
    )"));
    tm.resume_all(7);
    CHECK(tm.active_count() == 0);

    // Verify exact FIFO completion order: for each wake tick 2..5, ascending ids; then 600, 900.
    std::vector<int> expected;
    expected.reserve(767);
    for (int delay = 2; delay <= 5; ++delay) {
        int d = 2;
        for (int i = 1; i <= 1024; ++i) {
            if (i == 500 || i == 600 || i == 900) continue;
            const int this_d = d;
            d = d + 1;
            if (d > 5) d = 2;
            if ((i - 1) % 4 == 0) continue; // killed before tick 1
            if (this_d == delay) expected.push_back(i);
        }
    }
    expected.push_back(600);
    expected.push_back(900);

    lua_pushstring(L, "done_n");
    lua_rawget(L, LUA_GLOBALSINDEX);
    const auto got_n = static_cast<size_t>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    REQUIRE(got_n == expected.size());
    lua_pushstring(L, "done_order");
    lua_rawget(L, LUA_GLOBALSINDEX);
    for (size_t k = 0; k < expected.size(); ++k) {
        lua_rawgeti(L, -1, static_cast<int>(k) + 1);
        const int got = static_cast<int>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        REQUIRE(got == expected[k]);
    }
    lua_pop(L, 1);
    g_wait = nullptr;
}

TEST_CASE("ThreadManager snapshot save/load rebuilds O(1) ref_to_slot_, wake_ticks_, and "
          "fork_sites_",
          "[threads][snapshot]") {
    osc::sim::GameSetup game;
    game.scenario = "/maps/test/test_scenario.lua";
    game.seed = 19;

    osc::lua::LuaState state;
    osc::sim::SimState sim(state.raw(), nullptr);
    osc::lua::register_moho_bindings(state, sim);
    osc::lua::register_sim_bindings(state, sim);
    lua_register(state.raw(), "Sleep", sleep_ticks);
    sim.add_army("ARMY_1", "ARMY_1");
    sim.set_game_setup(game);
    sim.set_recording(true);

    REQUIRE(state.do_string(R"(
        done = 0
        susp_h = nil
        kill_h = nil
        function worker(n)
            Sleep(n)
            done = done + 1
        end
        function suspender()
            susp_h = CurrentThread()
            SuspendCurrentThread()
            done = done + 10
        end
        function boot()
            for i = 1, 20 do
                local h = ForkThread(worker, i + 2)
                if i == 10 then kill_h = h end
            end
            ForkThread(suspender)
        end
        boot()
    )"));

    lua_settop(state.raw(), 0);
    sim.tick(); // threads start, sleep / suspend
    REQUIRE(sim.thread_manager().active_count() == 21);
    const auto desc_before = sim.thread_manager().describe_threads();

    lua_settop(state.raw(), 0);
    const osc::sim::SavedGame save = osc::sim::save_game(sim, "threads");
    REQUIRE_FALSE(save.snapshot.empty());

    osc::lua::LuaState state2;
    osc::sim::SimState restored(state2.raw(), nullptr);
    osc::lua::register_moho_bindings(state2, restored);
    osc::lua::register_sim_bindings(state2, restored);
    lua_register(state2.raw(), "Sleep", sleep_ticks);
    restored.add_army("ARMY_1", "ARMY_1");
    restored.set_game_setup(game);
    lua_settop(state2.raw(), 0);
    const std::string err = osc::sim::load_snapshot(restored, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());

    CHECK(restored.thread_manager().active_count() == 21);
    CHECK(restored.thread_manager().describe_threads() == desc_before);

    // Exercise O(1) KillThread + ResumeThread identically on both original and restored sims.
    REQUIRE(state.do_string("KillThread(kill_h); ResumeThread(susp_h)"));
    REQUIRE(state2.do_string("KillThread(kill_h); ResumeThread(susp_h)"));
    for (int t = 0; t < 25; ++t) {
        sim.tick();
        restored.tick();
    }
    CHECK(sim.thread_manager().active_count() == 0);
    CHECK(restored.thread_manager().active_count() == 0);
    CHECK(restored.compute_sync_checksum() == sim.compute_sync_checksum());
    CHECK(state2.do_string("assert(done == 29, done)"));
}

TEST_CASE("Fused lua_fork_thread_fast and lua_resume_thread_fast preserve level-2 fork sites and "
          "yield modes",
          "[threads]") {
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    osc::sim::ThreadManager tm(L);
    tm.register_in_registry(L);
    TestWait wait;
    g_wait = &wait;
    lua_register(L, "Park", park);
    lua_register(L, "Sleep", sleep_ticks);
    lua_register(L, "CurrentThread", osc::sim::ThreadManager::lua_current_thread);
    lua_register(L, "SuspendCurrentThread", osc::sim::ThreadManager::lua_suspend_current_thread);
    lua_register(L, "ResumeThread", osc::sim::ThreadManager::lua_resume_thread);
    lua_register(L, "ForkThread", [](lua_State* s) {
        lua_pushstring(s, "osc_thread_mgr");
        lua_rawget(s, LUA_REGISTRYINDEX);
        auto* m = static_cast<osc::sim::ThreadManager*>(lua_touserdata(s, -1));
        lua_pop(s, 1);
        return m->fork_thread(s);
    });

    // Load with an explicit chunk name so fork-site formatting is deterministic.
    const std::string script = R"(
        zero_resumed = 0
        wait_resumed = 0
        susp_resumed = 0
        susp_handle = nil
        function UnitFork(fn, a, b)
            return ForkThread(fn, a, b)
        end
        function worker_sleep(a, b)
            Sleep(0)
            zero_resumed = zero_resumed + a + b
            Sleep(4)
        end
        function worker_park()
            Park()
            wait_resumed = wait_resumed + 1
        end
        function worker_susp()
            susp_handle = CurrentThread()
            SuspendCurrentThread()
            susp_resumed = susp_resumed + 1
        end
        function caller_site()
            for i = 1, 50 do UnitFork(worker_sleep, 1, 2) end
            UnitFork(worker_park)
            UnitFork(worker_susp)
        end
        caller_site()
    )";
    REQUIRE(luaL_loadbuffer(L, script.data(), script.size(), "@unit_fork_test.lua") == 0);
    REQUIRE(lua_pcall(L, 0, 0, 0) == 0);

    // Every thread forked through UnitFork must record caller_site()'s line (level 2),
    // not UnitFork's wrapper line (level 1).
    const auto desc = tm.describe_threads();
    REQUIRE(desc.size() == 52);
    CHECK(desc[0].find("forked at @unit_fork_test.lua:24") != std::string::npos);
    CHECK(desc[50].find("forked at @unit_fork_test.lua:25") != std::string::npos);
    CHECK(desc[51].find("forked at @unit_fork_test.lua:26") != std::string::npos);

    // Tick 1: Sleep(0) re-runs immediately on same tick; Park() and SuspendCurrentThread() block.
    tm.resume_all(1);
    REQUIRE(state.do_string("assert(zero_resumed == 150, zero_resumed)"));
    REQUIRE(wait.has_waiting_thread());
    CHECK(tm.active_count() == 52);

    // Wake parked & suspended threads and run until all complete.
    tm.wake(wait, 2);
    REQUIRE(state.do_string("ResumeThread(susp_handle)"));
    for (osc::u32 tick = 2; tick <= 6; ++tick) tm.resume_all(tick);
    REQUIRE(state.do_string("assert(wait_resumed == 1 and susp_resumed == 1)"));
    CHECK(tm.active_count() == 0);
    g_wait = nullptr;
}

TEST_CASE("Multiple threads waiting on the same Waitable all wake in FIFO order",
          "[threads][wait]") {
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    osc::sim::ThreadManager tm(L);
    tm.register_in_registry(L);

    TestWait wait;
    g_wait = &wait;
    lua_register(L, "Park", park);
    lua_register(L, "ForkThread", [](lua_State* s) {
        lua_pushstring(s, "osc_thread_mgr");
        lua_rawget(s, LUA_REGISTRYINDEX);
        auto* m = static_cast<osc::sim::ThreadManager*>(lua_touserdata(s, -1));
        lua_pop(s, 1);
        return m->fork_thread(s);
    });

    REQUIRE(state.do_string(R"(
        wake_order = {}
        ForkThread(function()
            Park()
            table.insert(wake_order, 'first')
        end)
        ForkThread(function()
            Park()
            table.insert(wake_order, 'second')
        end)
        ForkThread(function()
            Park()
            table.insert(wake_order, 'third')
        end)
    )"));

    tm.resume_all(1);
    REQUIRE(wait.has_waiting_thread());
    CHECK(wait.waiters().size() == 3);
    CHECK(tm.active_count() == 3);

    tm.wake(wait, 2);
    CHECK_FALSE(wait.has_waiting_thread());
    tm.resume_all(2);

    REQUIRE(state.do_string("assert(table.concat(wake_order, ',') == 'first,second,third', "
                            "table.concat(wake_order, ','))"));
    CHECK(tm.active_count() == 0);
    g_wait = nullptr;
}

namespace {

struct EventSim {
    osc::lua::LuaState state;
    osc::sim::SimState sim{state.raw(), nullptr};

    EventSim() {
        lua_State* L = state.raw();
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        lua_register(L, "Sleep", sleep_ticks);
        sim.add_army("ARMY_1", "ARMY_1");
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 19;
        sim.set_game_setup(game);
        lua_settop(L, 0);
    }

    void spawn() {
        lua_State* L = state.raw();
        auto unit = std::make_unique<osc::sim::Unit>();
        unit->set_army(0);
        osc::sim::Unit* raw = unit.get();
        sim.entity_registry().register_entity(std::move(unit));
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, raw);
        lua_rawset(L, -3);
        lua_pushvalue(L, -1);
        raw->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        lua_pushstring(L, "u");
        lua_insert(L, -2);
        lua_rawset(L, LUA_GLOBALSINDEX);
    }

    void run(const std::string& code) {
        const auto r = state.do_string(code);
        INFO((r.ok() ? std::string() : r.error().message));
        REQUIRE(r.ok());
    }
    std::string text(const char* name) { return global_text(state.raw(), name); }
};

} // namespace

TEST_CASE("WaitFor takes an event, and raises Moho's errors for no object or a destroyed one",
          "[threads]") {
    const char* const expected = "Expected a game object. (Did you call with '.' instead of ':'?)";
    const char* const destroyed = "Game object has been destroyed";
    struct Case {
        const char* setup;
        int ticks; // between the setup and the wait
        const char* error;
        bool goes_on;
    };
    const Case c = GENERATE_COPY(values<Case>({
        {"e = nil", 0, expected, false},
        {"e = 5", 0, expected, false},
        {"e = {}", 0, expected, false},
        {"e = CreateRotator(u, 0, 'y', 90, 1) e:Destroy()", 0, destroyed, false},
        {"e = CreateRotator(u, 0, 'y', 90, 1) e:Destroy()", 2, destroyed, false},
        {"e = CreateEconomyEvent(u, 0, 0, 5) RemoveEconomyEvent(u, e)", 0, destroyed, false},
        {"e = CreateEconomyEvent(u, 0, 0, 5) RemoveEconomyEvent(u, e)", 2, destroyed, false},
        {"e = CreateEconomyEvent(u, 0, 0, 0.1)", 3, nullptr, true},
        {"e = CreateEconomyEvent(u, 0, 0, 5)", 2, nullptr, false},
        {"e = CreateRotator(u, 0, 'y', 90)", 2, nullptr, true},
        {"e = CreateRotator(u, 0, 'y', 90, 1)", 2, nullptr, false},
    }));
    CAPTURE(c.setup, c.ticks);
    EventSim s;
    s.spawn();
    s.run(c.setup);
    for (int i = 0; i < c.ticks; ++i) {
        s.sim.tick();
    }
    const osc::test::LogCapture log;
    s.run("out = 'waits' ForkThread(function() WaitFor(e) out = 'goes on' end)");
    s.sim.tick();
    CHECK(s.text("out") == (c.goes_on ? "goes on" : "waits"));
    CHECK(s.sim.thread_manager().active_count() == (c.error || c.goes_on ? 0u : 1u));
    CHECK(log.count("Thread error") == (c.error ? 1u : 0u));
    if (c.error) {
        CHECK(log.count(c.error) == 1);
    }
}

TEST_CASE("A destroyed event ends the threads waiting on it; one reached wakes them", "[threads]") {
    struct Case {
        const char* event;
        const char* end;
        bool wakes;
    };
    const Case c = GENERATE(values<Case>({
        {"CreateRotator(u, 0, 'y', 90, 0)", "e:Destroy()", false},
        {"CreateRotator(u, 0, 'y', 90, 0)", "e:SetGoal(0)", true},
        {"CreateRotator(u, 0, 'y', 90, 0)", "e:SetGoal(0) e:Destroy()", true},
        {"CreateRotator(u, 0, 'y', 90, 0)", "e:SetSpeed(900)", true},
        {"CreateEconomyEvent(u, 0, 0, 1)", "RemoveEconomyEvent(u, e)", false},
        {"CreateEconomyEvent(u, 0, 0, 1)", "", true},
        {"CreateEconomyEvent(u, 0, 0, 1)", "moho.entity_methods.Destroy(u)", false},
    }));
    CAPTURE(c.event, c.end);
    EventSim s;
    s.spawn();
    s.run(std::string("woken = 0 e = ") + c.event +
          " for i = 1, 2 do ForkThread(function() WaitFor(e) woken = woken + 1 end) end");
    s.sim.tick();
    s.sim.tick();
    REQUIRE(s.sim.thread_manager().active_count() == 2);
    s.run(c.end);
    for (int i = 0; i < 12; ++i) {
        s.sim.tick();
    }
    CHECK(s.text("woken") == (c.wakes ? "2" : "0"));
    CHECK(s.sim.thread_manager().active_count() == 0);
}
