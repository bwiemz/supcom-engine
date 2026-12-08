// The sim's own thread (OE-134): one job at a time, waited for between
// frames; what a job throws reaches the waiting thread; a Lua state used off
// its owner's thread is caught.

#include <catch2/catch_test_macros.hpp>

#include "app/sim_thread.hpp"
#include "lua/lua_state.hpp"
#include "lua/lua_thread_check.hpp"
#include "renderer/render_scripts.hpp"
#include "sim/sim_state.hpp"
#include "sim/world_snapshot.hpp"

extern "C" {
#include <lua.h>
}

#include <atomic>
#include <stdexcept>
#include <thread>

TEST_CASE("A frame can ask whether the sim thread's job is done without waiting", "[simthread]") {
    // A game sped past its sim's pace draws while the job runs (draw_while_ticking)
    osc::app::SimThread sim;
    CHECK(sim.done()); // none started
    std::atomic<bool> release{false};
    sim.start([&] {
        while (!release) std::this_thread::yield();
    });
    CHECK(sim.busy());
    CHECK_FALSE(sim.done()); // still running: not waited for
    release = true;
    while (!sim.done()) std::this_thread::yield();
    CHECK(sim.busy()); // finished, and still to be collected
    sim.wait();
    CHECK_FALSE(sim.busy());
}

TEST_CASE("The sim thread runs a job off the caller's thread, one at a time", "[simthread]") {
    osc::app::SimThread sim;
    CHECK_FALSE(sim.busy());
    sim.wait(); // nothing to wait for

    std::atomic<int> runs{0};
    std::thread::id ran_on;
    for (int i = 0; i < 50; ++i) {
        sim.start([&] {
            ran_on = std::this_thread::get_id();
            ++runs;
        });
        CHECK(sim.busy());
        sim.wait();
        CHECK_FALSE(sim.busy());
        CHECK(runs == i + 1); // done, and seen, once waited for
    }
    CHECK(ran_on != std::this_thread::get_id());

    // What a job throws is thrown where it is waited for, and the thread runs on
    sim.start([] { throw std::runtime_error("a tick failed"); });
    CHECK_THROWS_AS(sim.wait(), std::runtime_error);
    sim.start([&] { ++runs; });
    sim.wait();
    CHECK(runs == 51);
}

TEST_CASE("A watched Lua state used off its owner's thread is counted", "[simthread]") {
    lua_State* L = lua_open();
    osc::lua::install_lua_thread_check();
    const auto before = osc::lua::lua_thread_violations();

    // Owned by another thread (the sim thread, say): this one may not use it
    std::thread other([] {});
    const std::thread::id other_id = other.get_id();
    other.join();
    osc::lua::watch_lua_state(L, other_id);
    lua_pushnil(L);
    lua_pop(L, 1);
#ifdef OSC_LUA_THREAD_CHECK
    CHECK(osc::lua::lua_thread_violations() > before);
#else
    // Release builds compile lua_lock(L) out unless OSC_LUA_THREAD_CHECK is enabled.
    CHECK(osc::lua::lua_thread_violations() == before);
#endif

    // Anyone's again: no more counted
    osc::lua::watch_lua_state(L, {});
    const auto after = osc::lua::lua_thread_violations();
    lua_pushnil(L);
    lua_pop(L, 1);
    CHECK(osc::lua::lua_thread_violations() == after);
    osc::lua::watch_lua_state(nullptr, {});
    lua_close(L);
}

TEST_CASE("RenderScriptScope separates live-sim lock from UI-state blueprint reads",
          "[simthread][renderer]") {
    using osc::renderer::RenderScriptMode;
    using osc::renderer::RenderScriptScope;

    CHECK(RenderScriptScope::allowed());
    CHECK(RenderScriptScope::ui_lua_allowed());
    CHECK_FALSE(RenderScriptScope::live_sim_locked());
    CHECK(RenderScriptScope::live_sim_scripts_allowed());

    {
        const RenderScriptScope snap(RenderScriptMode::SnapshotOnly);
        CHECK(RenderScriptScope::allowed());
        CHECK(RenderScriptScope::ui_lua_allowed());
        CHECK(RenderScriptScope::live_sim_locked());
        CHECK_FALSE(RenderScriptScope::live_sim_scripts_allowed());

        {
            const RenderScriptScope suspended(RenderScriptMode::Suspended);
            CHECK_FALSE(RenderScriptScope::allowed());
            CHECK_FALSE(RenderScriptScope::ui_lua_allowed());
            CHECK(RenderScriptScope::live_sim_locked());
            CHECK_FALSE(RenderScriptScope::live_sim_scripts_allowed());
        }
        // Restores SnapshotOnly cleanly.
        CHECK(RenderScriptScope::ui_lua_allowed());
        CHECK(RenderScriptScope::live_sim_locked());
        CHECK_FALSE(RenderScriptScope::live_sim_scripts_allowed());
    }

    // Legacy bool constructor remains backward-compatible.
    {
        const RenderScriptScope busy(false);
        CHECK_FALSE(RenderScriptScope::allowed());
        CHECK_FALSE(RenderScriptScope::ui_lua_allowed());
        CHECK(RenderScriptScope::live_sim_locked());
        CHECK_FALSE(RenderScriptScope::live_sim_scripts_allowed());
    }
    CHECK(RenderScriptScope::allowed());
    CHECK_FALSE(RenderScriptScope::live_sim_locked());
    CHECK(RenderScriptScope::live_sim_scripts_allowed());
}

TEST_CASE("WorldEvents double-buffering loses zero events across overlapped SimThread frames",
          "[simthread][events]") {
    osc::lua::LuaState sim_lua;
    osc::sim::SimState sim(sim_lua.raw(), nullptr);
    osc::sim::WorldHistory history;
    osc::app::SimThread sim_thread;

    // Seed an initial published snapshot so FrameView is always valid.
    history.capture(sim);

    constexpr int kIterations = 120;
    size_t total_deaths = 0;
    size_t total_shakes = 0;
    size_t total_follows = 0;
    size_t total_sounds = 0;
    osc::f32 death_x_sum = 0.0f;

    osc::sim::WorldEvents frame_events;
    for (int i = 1; i <= kIterations; ++i) {
        // Phase A (sim idle): drain previously published front events into frame-local buffer.
        history.take_render_events(frame_events);
        total_sounds += history.events().sounds.size();
        history.events().sounds.clear();

        // Snapshot view for Phase B.
        const osc::sim::FrameView view(&history.prev(), &history.cur(), 1.0f);
        const osc::u32 seen_tick = view.cur() ? view.cur()->tick : 0;

        // Launch SimThread to stage the next tick's events + world concurrently.
        sim.set_ticking_elsewhere(true);
        sim_thread.start([&, iter = i] {
            sim.tick();
            sim.add_death_event(static_cast<osc::f32>(iter), 1.0f, 2.0f, 3.0f, 0);
            sim.add_camera_shake({static_cast<osc::f32>(iter), 0.0f, 10.0f, 2.0f, 0.5f});
            sim.add_camera_follow({osc::sim::EntityId::of(static_cast<osc::u32>(iter), 1),
                                   osc::sim::EntityId::of(static_cast<osc::u32>(iter + 1), 1),
                                   1.0f});
            sim.request_sound({"Bank", "Cue", "UnitMove_LodCutoff", {1.0f, 2.0f, 3.0f}, false, {}});
            history.stage_events(sim);
            history.stage_world(sim);
        });

        // Phase B (concurrent with SimThread): consume frame-local events and read FrameView.
        if (i % 7 != 0) {
            for (const auto& d : frame_events.deaths) {
                ++total_deaths;
                death_x_sum += d.x;
            }
            total_shakes += frame_events.shakes.size();
            total_follows += frame_events.camera_follows.size();
            frame_events.clear();
        }
        // On skipped frames (i % 7 == 0), frame_events stays populated for the next frame.
        CHECK(view.cur() != nullptr);
        CHECK(view.cur()->tick == seen_tick);

        // Quiesce SimThread and publish staged snapshot + events to front buffer.
        sim_thread.wait();
        sim.set_ticking_elsewhere(false);
        CHECK(history.publish());
    }

    // Drain final published frame.
    history.take_render_events(frame_events);
    total_sounds += history.events().sounds.size();
    history.events().sounds.clear();
    for (const auto& d : frame_events.deaths) {
        ++total_deaths;
        death_x_sum += d.x;
    }
    total_shakes += frame_events.shakes.size();
    total_follows += frame_events.camera_follows.size();
    frame_events.clear();

    CHECK(total_deaths == static_cast<size_t>(kIterations));
    CHECK(total_shakes == static_cast<size_t>(kIterations));
    CHECK(total_follows == static_cast<size_t>(kIterations));
    CHECK(total_sounds == static_cast<size_t>(kIterations));
    const osc::f32 expected_sum = static_cast<osc::f32>(kIterations * (kIterations + 1)) * 0.5f;
    CHECK(death_x_sum == expected_sum);
}
