#pragma once

// What the game loop and the integration runner's test modes both drive
// (app.cpp): the command line, a test run's result, UI frames and the sim
// beat, FA's world UI, selection and command-mode dispatch, and the reload
// into a new game.

#include "app/app.hpp"
#include "renderer/input_handler.hpp"
#include "sim/game_setup.hpp"
#include "sim/saved_game.hpp"

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

struct lua_State;

namespace osc::sim {
class SimCallbackQueue;
struct Replay;
class ReplayPlayback;
} // namespace osc::sim

namespace osc::lua {
class SyncQueue;
} // namespace osc::lua

namespace osc::app {

struct WorldInterp;

/// Exit code for a test mode run when no game data is available: CTest
/// treats it as "skipped" (SKIP_RETURN_CODE), so data-backed tests pass
/// harmlessly on machines without Forged Alliance.
inline constexpr int kExitSkippedNoData = 77;

bool parse_flag(int argc, char* argv[], const char* flag);
std::string parse_string_arg(int argc, char* argv[], const char* flag,
                             const char* default_val = "");

/// End a test-mode run: fold smoke-harness issues into the tally, print a
/// summary, and return the process exit code (0 = all checks passed).
int finish_test_run(const char* mode, u32 smoke_issues = 0);

/// The UI state reaches the sim through a registry pointer; clear it before
/// the sim is destroyed so UI scripts see "no sim" rather than freed memory.
void detach_ui_from_sim(lua_State* uiL);

/// `count` UI frames: the UI clock, its threads, OnBeat and beat functions.
void pump_ui_frames(lua::LuaState& ui_lua_state, sim::ThreadManager& ui_thread_manager,
                    lua::BeatFunctionRegistry& beat_registry, int count, u32& ui_frame_counter);
/// pump_ui_frames, and the controls' frame update and event dispatch.
void pump_ui_frames_with_controls(lua::LuaState& ui_lua_state,
                                  sim::ThreadManager& ui_thread_manager,
                                  lua::BeatFunctionRegistry& beat_registry,
                                  ui::UIControlRegistry& ui_registry, int count,
                                  u32& ui_frame_counter);

/// One Moho sim beat reaching the user side.
void world_beat(lua::LuaState* sim_lua, sim::SimState* sim, lua_State* uiL, lua::SyncQueue& sync,
                const std::function<void()>& refresh_selection = {});
/// The game has ended: tell the UI once (NoteGameOver).
void note_game_over_if_ended(sim::SimState* sim, GameStateManager& mgr, lua_State* uiL);
void watch_replay(const sim::ReplayPlayback& playback, sim::SimState& sim, lua_State* uiL);
/// FA's game interface: the loading dialog, then the interface itself.
void begin_world_ui(lua_State* uiL, ui::WldUIProvider& wld);
void finish_world_ui(lua_State* uiL, ui::WldUIProvider& wld, bool is_replay, lua::LuaState* sim_lua,
                     sim::SimState* sim, lua::SyncQueue& sync,
                     const sim::SelectionSetLabels* saved_sets = nullptr);

/// The UI's OnSelectionChanged, when the selection changed.
void dispatch_selection_change(lua_State* uL, std::unordered_set<sim::EntityId>& prev,
                               const std::unordered_set<sim::EntityId>& cur, bool action);
/// And when a selected unit's upgrade orders changed (Moho's RequestRefreshUI).
void dispatch_selection_change(lua_State* uL, std::unordered_set<sim::EntityId>& prev,
                               std::vector<std::pair<sim::EntityId, u32>>& prev_upgrades,
                               const sim::SimState& sim,
                               const std::unordered_set<sim::EntityId>& cur, bool action);
/// A beat's CWldSession::CheckForNecessaryUIRefresh: a selected unit gone or dead leaves the
/// selection, and the UI hears of it in that beat.
void refresh_selection(lua_State* uL, renderer::InputHandler& input, const sim::SimState& sim,
                       std::unordered_set<sim::EntityId>& prev,
                       std::vector<std::pair<sim::EntityId, u32>>& prev_upgrades);
/// FA's command mode (commandmode.lua), as world clicks read it.
renderer::CommandMode read_command_mode(lua_State* uiL);
/// A blueprint's footprint (SizeX, SizeZ) from the UI state's blueprint
/// store; 1x1 for one it doesn't hold. A build template's structures.
std::array<f32, 2> ui_blueprint_footprint(lua_State* uiL, const std::string& bp_id);
/// What a unit blueprint in the UI state's blueprint store picks by; the
/// defaults for one it doesn't hold.
renderer::PickBlueprint ui_blueprint_pick(lua_State* uiL, const std::string& bp_id);
/// The UI's SimCallbacks, into the sim.
void submit_sim_callbacks(sim::SimCallbackQueue& queue, sim::SimState& sim);

/// The random seed of a new game: `--seed` when given; else a fixed one when
/// the run must repeat (tests, headless runs, captures); else a fresh one.
u64 new_game_seed(const std::string& seed_arg, bool reproducible);

/// A launch's game: the recorded game's own setup (`replay`), else the
/// lobby's sessionConfig in FrontEndData -- which of the scenario's armies
/// play, who plays each, the options, the mods -- with `scenario` and
/// `seed`.
sim::GameSetup launch_setup(lua_State* uiL, const sim::Replay* replay, const std::string& scenario,
                            u64 seed);

/// What the game in play was launched from, as Moho's session keeps its
/// launch info: RestartSession launches it again.
struct SessionLaunch {
    std::string scenario;
    std::string replay_file; ///< a replay watched (LaunchReplaySession), or ""
    std::string save_file;   ///< a saved game loaded (LoadSavedGame), or ""
    /// A new game's own setup, its seed included: a restart starts from it,
    /// not from the front end's sessionConfig as it stands then (and a
    /// command line's game has none there).
    std::optional<sim::GameSetup> setup;
    /// The UI mods --mod picked for a command line's game, which a restart
    /// keeps (App::command_line_ui_mods); none otherwise.
    std::optional<std::vector<std::string>> ui_mods;
};

/// RestartSession's request (core::kRestartRequestKey), taken from the UI
/// state's registry: `launch` requested again through the keys
/// LaunchSinglePlayerSession, LaunchReplaySession and LoadSavedGame set.
/// False when none was asked for, or there is no launch to repeat.
bool take_restart_request(lua_State* uiL, const std::optional<SessionLaunch>& launch);

/// The player's army in a game it plays alone: the first human one, by its
/// index in the sim -- as InitializeArmyAI decides, one with no
/// ScenarioInfo.ArmySetup entry, or one whose entry is Human; with none (AIs
/// alone), the first.
int human_army(lua_State* simL, sim::SimState& sim);

/// Replace the game with a new one of `launch_scenario` (or `replay`): a
/// fresh sim Lua state and sim, its scenario, its boot and its session, and
/// the renderer's scene. The pointers may be null (headless). The renderer
/// reads blueprints through `ui_store`, whose tables are `ui_lua_state`'s,
/// the state it is given each frame: the sim's store's refs name tables in
/// the sim's state, and the renderer must not touch that one. A `restart`
/// is a new game's own setup, seed included, in place of the launch's
/// (RestartSession). False on a critical failure.
bool execute_reload_sequence(
    std::unique_ptr<lua::LuaState>& sim_lua_state, std::unique_ptr<sim::SimState>& sim_state,
    lua::LuaState& ui_lua_state, vfs::VirtualFileSystem& vfs, blueprints::BlueprintStore& store,
    lua::InitLoader& loader, const lua::InitConfig& config, lua::ScenarioMetadata& scenario_meta,
    GameStateManager& game_state_mgr, renderer::Renderer* renderer,
    blueprints::BlueprintStore* ui_store, renderer::InputHandler* input_handler,
    std::unordered_set<sim::EntityId>* prev_selection, WorldInterp* world_interp, u64 seed,
    double& sim_accumulator, const std::string& launch_scenario,
    const sim::Replay* replay = nullptr, const sim::GameSetup* restart = nullptr);

} // namespace osc::app
