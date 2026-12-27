// The sim's own thread (OE-134): one job at a time, waited for between
// frames; what a job throws reaches the waiting thread; a Lua state used off
// its owner's thread is caught.

#include <catch2/catch_test_macros.hpp>

#include "app/sim_thread.hpp"
#include "lua/lua_state.hpp"
#include "lua/lua_thread_check.hpp"
#include "renderer/render_scripts.hpp"
#include "renderer/runtime_decals.hpp"
#include "sim/army_brain.hpp"
#include "sim/decal.hpp"
#include "sim/ieffect.hpp"
#include "sim/manipulator.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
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
            sim.request_sound({osc::InternedString("Bank"),
                               osc::InternedString("Cue"),
                               osc::InternedString("UnitMove_LodCutoff"),
                               {1.0f, 2.0f, 3.0f},
                               false,
                               {}});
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

TEST_CASE("DecalSplatTable immutability, unsettled promotion, tombstone compaction, and "
          "RuntimeDecals split parity",
          "[simthread][snapshot][decal][wave6]") {
    osc::lua::LuaState sim_lua;
    osc::sim::SimState sim(sim_lua.raw(), nullptr);
    (void)sim.add_army("ARMY_1", "ARMY_1");
    (void)sim.add_army("ARMY_2", "ARMY_2");

    const auto make_decal = [&](bool splat, osc::u32 seen_by, osc::u32 remove_tick, osc::f32 x) {
        auto spec = std::make_shared<osc::sim::DecalSpec>();
        spec->splat = splat;
        spec->type = splat ? "" : "Albedo";
        spec->texture1 = splat ? "/textures/s.dds" : "/textures/d.dds";
        spec->position = {x, 0.0f, 10.0f};
        spec->size_x = 4.0f;
        spec->size_z = 4.0f;
        spec->lod = 200.0f;
        spec->remove_tick = remove_tick;
        auto* fx = sim.effect_registry().create();
        fx->set_type(splat ? osc::sim::EffectType::SPLAT : osc::sim::EffectType::DECAL);
        fx->set_decal(std::move(spec));
        fx->set_seen_by(seen_by);
        fx->set_created_tick(sim.tick_count());
        return fx->id();
    };

    // Advance sim to tick 10 so sight-window checks have headroom.
    for (int t = 0; t < 10; ++t) sim.tick();

    // Unsettled decal (seen only by army 0, not army 1, no remove_tick).
    const osc::u32 id_unsettled = make_decal(false, 0b01u, 0, 12.0f);
    // Settled decal (seen by both looker armies 0 and 1).
    const osc::u32 id_settled = make_decal(false, 0b11u, 0, 20.0f);
    // Settled splat (seen by both armies).
    const osc::u32 id_splat = make_decal(true, 0b11u, 0, 28.0f);
    // Dynamic trail + beam effects must still land in snap.effects with kind indices.
    {
        auto* tr = sim.effect_registry().create();
        tr->set_type(osc::sim::EffectType::TRAIL_EMITTER);
        tr->set_blueprint_path("/effects/trail.bp");
        auto* bm = sim.effect_registry().create();
        bm->set_type(osc::sim::EffectType::BEAM_EMITTER);
        bm->set_blueprint_path("/effects/beam.bp");
    }

    osc::sim::WorldHistory history;
    osc::renderer::RuntimeDecals rd_split;
    osc::renderer::RuntimeDecals rd_legacy;

    const auto check_parity = [&](osc::i32 focus_army) {
        history.capture(sim);
        const osc::sim::WorldSnapshot& split_snap = history.cur();
        osc::sim::WorldSnapshot legacy_snap;
        osc::sim::capture_world(sim, legacy_snap);
        REQUIRE(split_snap.has_decal_split());
        REQUIRE_FALSE(legacy_snap.has_decal_split());
        rd_split.update(split_snap, focus_army);
        rd_legacy.update(legacy_snap, focus_army);
        REQUIRE(rd_split.decals().size() == rd_legacy.decals().size());
        for (size_t i = 0; i < rd_split.decals().size(); ++i) {
            CHECK(rd_split.decals()[i].id == rd_legacy.decals()[i].id);
            CHECK(rd_split.decals()[i].live == rd_legacy.decals()[i].live);
            CHECK(rd_split.decals()[i].alpha == rd_legacy.decals()[i].alpha);
        }
        REQUIRE(rd_split.splats().size() == rd_legacy.splats().size());
        for (size_t i = 0; i < rd_split.splats().size(); ++i) {
            CHECK(rd_split.splats()[i].id == rd_legacy.splats()[i].id);
            CHECK(rd_split.splats()[i].live == rd_legacy.splats()[i].live);
            CHECK(rd_split.splats()[i].alpha == rd_legacy.splats()[i].alpha);
        }
    };

    check_parity(1);
    const auto table_v1 = history.cur().decal_table;
    REQUIRE(table_v1 != nullptr);
    CHECK(table_v1->entries.size() == 2); // id_settled + id_splat
    CHECK(history.cur().unsettled_decals.size() == 1);
    CHECK(history.cur().unsettled_decals[0].id == id_unsettled);
    CHECK(history.cur().effects.size() == 2); // only dynamic trail + beam

    // Verify kind-partitioned effect iteration and InternedPath.
    size_t trail_count = 0;
    size_t beam_count = 0;
    history.cur().for_each_trail_effect([&](const osc::sim::EffectRecord& fx) {
        ++trail_count;
        CHECK(fx.blueprint_path == "/effects/trail.bp");
    });
    history.cur().for_each_beam_effect([&](const osc::sim::EffectRecord& fx) {
        ++beam_count;
        CHECK(fx.blueprint_path == "/effects/beam.bp");
    });
    CHECK(trail_count == 1);
    CHECK(beam_count == 1);

    // Next tick with zero decal mutations reuses the exact immutable DecalSplatTable pointer.
    sim.tick();
    check_parity(1);
    CHECK(history.cur().decal_table.get() == table_v1.get());
    CHECK(history.cur().decal_table->generation == table_v1->generation);

    // Army 1 now sees id_unsettled: unsettled promotes via pending_settled, and parity holds.
    if (auto* fx = sim.effect_registry().find(id_unsettled)) fx->set_seen_by(0b11u);
    sim.tick();
    check_parity(1);
    CHECK(rd_split.decals().size() == 2); // id_settled + newly visible id_unsettled

    // Destroying id_settled tombstones it without mutating table_v1 (COW immutability).
    if (auto* fx = sim.effect_registry().find(id_settled)) fx->mark_destroyed();
    sim.tick();
    check_parity(1);
    CHECK(table_v1->entries.size() == 2);
    CHECK(history.cur().decal_tombstones.size() == 1);
    CHECK(history.cur().decal_tombstones[0] == id_settled);

    // IntelType enum zero-alloc parity.
    osc::sim::IntelTypeName v("Vision");
    osc::sim::IntelTypeName r("Radar");
    osc::sim::IntelTypeName sf("RadarStealthField");
    CHECK(v.kind == osc::sim::IntelType::Vision);
    CHECK(r.kind == osc::sim::IntelType::Radar);
    CHECK(sf.kind == osc::sim::IntelType::RadarStealthField);
    CHECK(v == "Vision");
    CHECK(r != "Sonar");
    (void)id_splat;
}

TEST_CASE("Wave 7 R7e: O(delta) DecalSplatCache parity, sorted dynamic_fx after swap-pop, and "
          "inline capture_recon",
          "[sim][snapshot][wave7]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    sim.set_terrain(std::make_unique<osc::map::Terrain>(
        osc::map::Heightmap(64, 64, 1.0f / 128.0f, std::vector<osc::u16>(65 * 65, 0)), 0.0f,
        false));
    (void)sim.add_army("ARMY_1", "ARMY_1");
    (void)sim.add_army("ARMY_2", "ARMY_2");

    // 1. Inline capture_recon reads Unit::recon_any_mask() & recon_vis_bits(a) directly.
    auto u = std::make_unique<osc::sim::Unit>();
    u->set_army(0);
    u->set_position({16.0f, 0.0f, 16.0f});
    u->set_recon_vis_bits(0, osc::sim::SimState::kReconLOS);
    u->set_recon_vis_bits(1, osc::sim::SimState::kReconRadar);
    const osc::sim::EntityId uid = sim.entity_registry().register_entity(std::move(u));

    // 2. Non-decal effects undergo swap-and-pop in gc(); Capture::effects must still emit
    //    out.effects sorted by ascending id (bit-exact splitmix64 particle RNG order).
    std::vector<osc::u32> emitter_ids;
    for (int i = 0; i < 10; ++i) {
        auto* fx = sim.effect_registry().create();
        fx->set_type(osc::sim::EffectType::EMITTER_AT_ENTITY);
        fx->set_frame({static_cast<osc::f32>(i), 0.0f, 0.0f}, {});
        emitter_ids.push_back(fx->id());
    }
    // Destroy early ids so swap-pop scrambles non_decal_effects_ internal order.
    sim.effect_registry().find(emitter_ids[1])->mark_destroyed();
    sim.effect_registry().find(emitter_ids[3])->mark_destroyed();
    sim.effect_registry().gc();

    // 3. Seed settled + unsettled decals and exercise O(delta) transitions + 512 compaction.
    auto add_decal = [&](osc::u32 seen_by, bool splat) {
        auto* fx = sim.effect_registry().create();
        osc::sim::DecalSpec spec;
        spec.splat = splat;
        spec.type = splat ? osc::sim::DecalString("") : osc::sim::DecalString("Albedo");
        spec.texture1 = osc::sim::DecalString("/textures/scorch.dds");
        spec.position = {10.0f, 0.0f, 10.0f};
        spec.size_x = 2.0f;
        spec.size_z = 2.0f;
        fx->set_type(splat ? osc::sim::EffectType::SPLAT : osc::sim::EffectType::DECAL);
        fx->set_decal(sim.effect_registry().alloc_decal_spec(spec));
        fx->set_seen_by(seen_by);
        fx->set_created_tick(sim.tick_count());
        return fx->id();
    };

    const osc::u32 d_settled = add_decal(0b11u, false);
    const osc::u32 d_unsettled = add_decal(0b01u, false);

    osc::sim::DecalSplatCache cache;
    osc::sim::CaptureScratch scratch;
    osc::sim::WorldSnapshot snap_delta;
    osc::sim::WorldSnapshot snap_full;

    const auto verify_parity = [&](osc::i32 focus_army) {
        osc::sim::capture_world(sim, snap_delta, -1, cache, &scratch);
        osc::sim::capture_world(sim, snap_full, -1);

        // Non-decal dynamic effects must be strictly sorted by ascending id.
        REQUIRE(snap_delta.effects.size() == 8);
        for (size_t i = 1; i < snap_delta.effects.size(); ++i) {
            CHECK(snap_delta.effects[i - 1].id < snap_delta.effects[i].id);
        }

        osc::renderer::RuntimeDecals rd_delta;
        osc::renderer::RuntimeDecals rd_full;
        rd_delta.update(snap_delta, focus_army);
        rd_full.update(snap_full, focus_army);
        REQUIRE(rd_delta.decals().size() == rd_full.decals().size());
        for (size_t i = 0; i < rd_delta.decals().size(); ++i) {
            CHECK(rd_delta.decals()[i].id == rd_full.decals()[i].id);
        }
        REQUIRE(rd_delta.splats().size() == rd_full.splats().size());
        for (size_t i = 0; i < rd_delta.splats().size(); ++i) {
            CHECK(rd_delta.splats()[i].id == rd_full.splats()[i].id);
        }
    };

    verify_parity(1);
    // Check inline capture_recon on uid: army 0 LOS + detected, army 1 radar detected only.
    const osc::sim::EntityRecord* urec = snap_delta.find(uid);
    REQUIRE(urec != nullptr);
    CHECK(urec->los_now == 0b01u);
    CHECK(urec->detected == 0b11u);

    // Tick with delta mutation (d_unsettled becomes visible to army 1), then tombstone d_settled.
    const osc::u64 gen0 = cache.table->generation;
    sim.effect_registry().find(d_unsettled)->set_seen_by(0b11u);
    verify_parity(1);
    CHECK(cache.table->generation == gen0);

    sim.effect_registry().find(d_settled)->mark_destroyed();
    verify_parity(1);
    CHECK(snap_delta.decal_tombstones.size() == 1);
    CHECK(snap_delta.decal_tombstones[0] == d_settled);

    // Trigger 512+ batch compaction via O(delta) path and verify exact parity.
    for (int i = 0; i < 520; ++i) (void)add_decal(0b11u, true);
    verify_parity(1);
    CHECK(cache.table->generation > gen0);
    CHECK(snap_delta.decal_tombstones.empty());
}
