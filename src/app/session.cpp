// A game's session: test-run results, traces, recording and replays, and
// the sound engine each sim gets (M192 step 2, moved from app.cpp).

#include "app/app_internal.hpp"
#include "core/game_state.hpp"
#include "core/profiler.hpp"
#include "core/worker_pool.hpp"
#include "lua/lua_state.hpp"
#include "lua/special_files.hpp"
#include "renderer/renderer.hpp"
#include "sim/unit.hpp"
#include "sim/build_info.hpp"
#include "sim/lua_sim.hpp"
#include "lua/mp_net_state.hpp"

#include <random>

namespace osc::app {

int finish_test_run(const char* mode, osc::u32 smoke_issues) {
    if (smoke_issues > 0) {
        osc::test_status::record_failure(
            fmt::format("{} smoke issue(s) reported (see smoke report)", smoke_issues));
    }
    // With the validation layer on (as in Debug builds), any of its errors
    if (const u32 errors = osc::renderer::Renderer::validation_error_count(); errors > 0) {
        osc::test_status::record_failure(fmt::format("{} Vulkan validation error(s)", errors));
    }
    const int failures = osc::test_status::failure_count();
    if (failures == 0) {
        spdlog::info("=== {}: PASS ===", mode);
        return 0;
    }
    spdlog::error("=== {}: FAIL ({} failed check(s)) ===", mode, failures);
    for (const auto& message : osc::test_status::failure_messages()) {
        spdlog::error("  - {}", message);
    }
    return 1;
}

void detach_ui_from_sim(lua_State* uiL) {
    sim::set_sim(uiL, nullptr);
}

/// Give a sim (and its Lua state) the application's sound engine. (Only
/// the pointer: a game's sim may load off the window's thread, which the
/// engine plays on.)
void attach_sound(osc::lua::LuaState& sim_lua, osc::sim::SimState& sim,
                  osc::audio::SoundManager* sound) {
    lua_State* L = sim_lua.raw();
    lua_pushstring(L, "osc_sound_manager");
    if (sound) lua_pushlightuserdata(L, sound);
    else lua_pushnil(L);
    lua_rawset(L, LUA_REGISTRYINDEX);
    sim.set_sound_manager(sound);
}

/// --checksum-trace <file>: every game's sims write their per-tick checksum
/// here (see SimState::set_checksum_trace); null when not asked for.
std::ofstream* g_checksum_trace = nullptr;

/// --entity-trace <file> [--entity-trace-ticks <from>-<to>]: every entity's
/// synced state at those ticks (see SimState::set_entity_trace).
std::ofstream* g_entity_trace = nullptr;
osc::u32 g_entity_trace_from = 0;
osc::u32 g_entity_trace_to = 0xFFFFFFFFu;

/// --rng-trace <file> [--rng-trace-ticks <from>-<to>]: every random draw and
/// the script that made it (see SimState::set_rng_trace).
std::ofstream* g_rng_trace = nullptr;

/// --steer-log <file>: every ground unit's steering decisions (see
/// SimState::set_steer_log).
std::ofstream* g_steer_log = nullptr;
osc::u32 g_rng_trace_from = 0;
osc::u32 g_rng_trace_to = 0xFFFFFFFFu;

/// A new game's ground units path as Moho's do (roadmap item 4c-2c; see
/// SimState::moho_pathing), unless --grid-pathing. Its setup records it, so its
/// replays and saves play back with it.
bool g_moho_pathing = true;

/// /noai: no army's opponent AI runs (Moho's CAiBrain::IsOpponentAIRunning reads
/// CFG_GetArgOption("/noai")).
bool g_no_ai = false;

/// The pathing a recorded game (a replay, or a save's history) plays with:
/// the one it records (replay format 16 on), whatever the switch says; an
/// older one, made when the grid's was the default, the grid's.
bool recorded_moho_pathing(const sim::Replay& recording) {
    if (g_moho_pathing != recording.setup.moho_pathing)
        spdlog::info("The recording was made with Moho pathing {}, and plays so",
                     recording.setup.moho_pathing ? "on" : "off");
    return recording.setup.moho_pathing;
}

/// --moho-random: a new game draws from Moho's MT19937 stream (SimRandom::set_mt19937); its
/// setup records it, so its replays and saves play back with it.
bool g_moho_random = false;

/// --record <file>: each game records (SimState::set_recording), and the
/// run writes the last one's replay here as it ends. Empty: no recording.
std::string g_record_path;

/// Write `sim`'s recording to `path`.
bool write_recording(const osc::sim::SimState& sim, const std::string& path) {
    return osc::lua::write_replay_file(sim.recorded_replay(), path);
}

/// A replay file that can start its game, or nothing (the reason logged).
std::optional<osc::sim::Replay> load_replay(const std::string& path) {
    auto replay = osc::lua::read_replay_file(path);
    if (replay && replay->build != osc::sim::build_id()) {
        spdlog::warn("Replay: recorded by build {}, playing on {}; a different build may "
                     "play it differently",
                     replay->build, osc::sim::build_id());
    }
    return replay;
}

namespace {

/// --scripted-orders: the player (command source 0) commands army 1 beside
/// its AI, as no launch numbers it (every army is an AI's). A replay plays
/// the orders as they were applied, and a save keeps the army's sources.
void give_army_the_player(osc::sim::SimState& sim) {
    sim.set_command_source(0, 0, true);
}

} // namespace

/// --scripted-orders: army 1 also takes a player's orders, routed as a
/// player's so a recording holds them: moves, now and then a fire state or
/// a pause (SimCallbacks) and a Stop. Picked from their own random stream,
/// never the sim's, seeded by the tick: they follow from the game as it
/// stands, so a game restored from a save (M208c) is given the same ones.
void issue_scripted_orders(osc::sim::SimState& sim, osc::u32 tick) {
    if (tick % 40 != 20 || !sim.terrain()) return;
    osc::sim::SimRandom rng(0x5C817ED0ull ^ (static_cast<osc::u64>(tick) * 0x9E3779B97F4A7C15ull));
    std::vector<osc::sim::EntityId> movers, all; // army 1's live units, in id order
    sim.entity_registry().for_each([&](const osc::sim::Entity& e) {
        if (!e.is_unit() || e.destroyed() || e.army() != 0) return;
        all.push_back(e.entity_id());
        if (static_cast<const osc::sim::Unit&>(e).has_command_cap("RULEUCC_Move"))
            movers.push_back(e.entity_id());
    });
    if (all.empty()) return;
    auto any = [&](const std::vector<osc::sim::EntityId>& ids) {
        return ids[static_cast<size_t>(rng.next_int(0, static_cast<osc::i64>(ids.size()) - 1))];
    };
    osc::sim::UnitCommand cmd;
    std::vector<osc::sim::EntityId> ids;
    switch ((tick / 40) % 6) {
    case 3: { // a fire state
        osc::sim::SimCallbackEntry cb;
        cb.func_name = osc::sim::kUnitSettingCallback;
        cb.args["Setting"] = std::string("FireState");
        cb.args["Value"] = static_cast<osc::f64>(rng.next_int(0, 2));
        cb.unit_ids = {any(all)};
        sim.submit_callback(std::move(cb));
        return;
    }
    case 4: { // pause or resume
        const osc::sim::EntityId id = any(all);
        const auto* u = static_cast<const osc::sim::Unit*>(sim.entity_registry().find(id));
        osc::sim::SimCallbackEntry cb;
        cb.func_name = osc::sim::kUnitSettingCallback;
        cb.args["Setting"] = std::string("Paused");
        cb.args["Value"] = !u->is_paused();
        cb.unit_ids = {id};
        sim.submit_callback(std::move(cb));
        return;
    }
    case 5: // stop
        cmd.type = osc::sim::CommandType::Stop;
        ids = {any(all)};
        break;
    default: { // move a few units somewhere
        if (movers.empty()) return;
        cmd.type = osc::sim::CommandType::Move;
        const auto w = static_cast<double>(sim.terrain()->map_width());
        const auto h = static_cast<double>(sim.terrain()->map_height());
        cmd.target_pos = {static_cast<osc::f32>(rng.next_double() * w), 0.0f,
                          static_cast<osc::f32>(rng.next_double() * h)};
        for (int k = 0; k < 3; ++k) ids.push_back(any(movers));
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        break;
    }
    }
    give_army_the_player(sim);
    sim.set_human_input_active(true);
    sim.route_command(ids, cmd, true);
    sim.set_human_input_active(false);
}

/// --save-at with --scripted-orders: a player's order given just before the
/// save, so it runs only after it -- as when a player clicks, then saves. A
/// save that lost it would not play on as the game did. Army 1's first
/// mobile unit moves to the map's centre.
void issue_order_before_save(osc::sim::SimState& sim) {
    if (!sim.terrain()) return;
    osc::sim::EntityId mover{};
    sim.entity_registry().for_each([&](const osc::sim::Entity& e) {
        if (mover || !e.is_unit() || e.destroyed() || e.army() != 0) {
            return;
        }
        if (static_cast<const osc::sim::Unit&>(e).has_command_cap("RULEUCC_Move"))
            mover = e.entity_id();
    });
    if (!mover) {
        return;
    }
    osc::sim::UnitCommand cmd;
    cmd.type = osc::sim::CommandType::Move;
    cmd.target_pos = {sim.terrain()->map_width() * 0.5f, 0.0f, sim.terrain()->map_height() * 0.5f};
    give_army_the_player(sim);
    sim.set_human_input_active(true);
    sim.route_command({mover}, cmd, true);
    sim.set_human_input_active(false);
}

/// --replay: play the recorded game to its end, checking the checksum after
/// every beat against the recording's. 0 when they match throughout.
int play_replay(osc::sim::SimState& sim, const osc::sim::Replay& replay) {
    osc::sim::ReplayPlayback playback(replay);
    playback.start(sim);
    spdlog::info("Replay: {} commands over {} beats", replay.commands.size(), replay.final_beat);
    while (!playback.finished(sim)) {
        osc::Profiler::instance().begin_frame();
        sim.tick();
        osc::Profiler::instance().end_frame();
        if (!playback.check(sim)) {
            const osc::u32 beat = playback.diverged_at();
            spdlog::error("Replay diverged at beat {}: checksum {:08x}, recorded {:08x}", beat,
                          sim.compute_sync_checksum(),
                          replay.checksums[beat - replay.checksum_from]);
            std::printf("REPLAY diverged beat=%u\n", beat);
            return 1;
        }
    }
    spdlog::info("Replay: matched the recording at every beat");
    std::printf("REPLAY ok ticks=%u checksum=%08x workers=%u\n", sim.tick_count(),
                sim.compute_sync_checksum(), osc::WorkerPool::instance().workers());
    return 0;
}

/// The random seed of a new game: `--seed` when given; else a fixed one when
/// the run must repeat (tests, headless runs, captures); else a fresh one.
/// A multiplayer session then replaces it with the seed its peers share.
osc::u64 new_game_seed(const std::string& seed_arg, bool reproducible) {
    if (!seed_arg.empty()) return std::strtoull(seed_arg.c_str(), nullptr, 0);
    if (reproducible) return osc::sim::SimRandom::kDefaultSeed;
    std::random_device rd;
    return (static_cast<osc::u64>(rd()) << 32) ^ rd();
}

/// The seed a launch boots its sim with. A multiplayer launch uses the seed
/// the lobby shared: every peer must roll the same numbers from the first
/// line of boot (scenario scripts, BeginSession's AI setup), not only once
/// the session attaches afterwards.
osc::u64 launch_seed(const std::string& seed_arg, bool reproducible) {
    const auto& mp = osc::lua::mp_net_state();
    if (mp.transport_ready) return mp.seed;
    return new_game_seed(seed_arg, reproducible);
}

} // namespace osc::app
