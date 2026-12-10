#pragma once

// The windowed run (M192 step 2c): what App::run_window's loop keeps, and
// its frame broken into the phases it runs in. It reaches the App's state
// through references named as the App names it, so each phase reads as the
// loop did; its own state is the loop's locals, declared in the order the
// loop made them, so they are destroyed in the reverse of it.

#include "app/app_internal.hpp"
#include "app/lan_game_test.hpp"
#include "app/campaign_flow_test.hpp"
#include "app/loading_screen_test.hpp"
#include "app/mods_flow_test.hpp"
#include "app/self_destruct_flow_test.hpp"
#include "app/restart_flow_test.hpp"
#include "app/render_bench.hpp"
#include "app/scripted_mouse.hpp"
#include "app/sim_thread.hpp"
#include "app/ui_clicks.hpp"
#include "app/window_mode.hpp"
#include "app/world_sounds.hpp"
#include "core/fixed_step.hpp"
#include "core/frame_times.hpp"
#include "lua/factory_queue.hpp"
#include "renderer/input_handler.hpp"
#include "renderer/renderer.hpp"
#include "sim/sim_callback_queue.hpp"

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace osc::app {

class App::Window {
public:
    explicit Window(App& app);
    ~Window();

    /// The window, its frames until one ends the run, and what the run's
    /// checks say. A value ends the run.
    std::optional<int> run();

private:
    // window.cpp: before and after the frames. A value ends the run.
    /// The window, the scene, input and the captures' setup.
    std::optional<int> set_up();
    /// The window's objects in the UI state's registry, again for each new
    /// UI state (M191 step 4).
    void publish_window_objects();
    /// --watch, --replay-flow-test: the replay, through retail's globals.
    std::optional<int> open_replay();
    /// --load, --load-flow-test: the saved game, through retail's globals.
    std::optional<int> open_saved_game();
    /// --lan-game-host/-join and --mods-flow-test: their flows' start.
    std::optional<int> start_flows();
    /// Whether the frames go on: the window open, no capture or scripted
    /// flow done.
    bool running() const;
    /// The scripted flows' and captures' verdicts, once the frames end.
    std::optional<int> finish();
    /// Vulkan failed: a capture fails, anything else runs headless.
    std::optional<int> run_without_renderer();

    // window_frame.cpp: one frame, in its phases.
    /// One frame. False when it ends the run (the UI asked to exit).
    bool frame();
    /// The profiler's frame, a resized root frame, and this frame's time.
    double begin_frame();
    bool fixed_step() const;
    /// A frame while the sim's ticks still run on its thread (a game sped
    /// past what its sim keeps up with): the window's input and the camera,
    /// and the world drawn from its last published ticks; nothing that
    /// reads the live sim or runs the UI's scripts.
    void draw_while_ticking(double dt, std::chrono::high_resolution_clock::time_point started);
    /// The frame's time, counted in the game's frame statistics.
    void count_game_frame();
    /// --play-until-tick: the game reached its tick, or was won.
    bool played_to_the_end() const;
    /// The drawn game time's step this frame, in game_frames.
    void note_drawn_time(const sim::FrameView& view);
    /// --play-for: the rest of a 60 Hz frame, waited out.
    void pace_play_for(std::chrono::high_resolution_clock::time_point started) const;

    /// The camera as the sound's listener.
    void update_audio(double dt);
    /// The world's sounds for this frame: the ticks' one-shots and the
    /// entities' loops, through Moho's filter (M216b).
    void update_world_sounds();
    void count_fps(double dt);
    /// The sim's ticks for this frame: a loaded game catching up, a
    /// lockstep game's rounds, or the local clock's (on this thread).
    void advance_sim(double dt);
    /// Whether this frame's ticks run on the sim's own thread (OE-134): not
    /// under --profile (its profiler is the main thread's), with a test
    /// harness (it reads the sim as frames are drawn), while a loaded game
    /// catches up, or with --no-sim-thread.
    bool sim_threaded() const;
    /// The ticks the last frame started on the sim thread, done: their
    /// world published, the clock told, dropped peers let go. The tick count
    /// the job began at (the beats' base); with none, the sim's tick.
    u32 collect_sim();
    /// This frame's ticks, as advance_sim decides them, started on the sim
    /// thread: the frame draws while they run.
    void start_sim(double dt);
    /// No tick running: the one in flight waited for and published (before
    /// a game is left, replaced or the window closes).
    void quiesce_sim();
    /// The sim's tick count, as of the last tick collected while one runs.
    u32 settled_tick() const;
    /// The sim's beat to the user side, once a tick (paused too).
    void run_beats();
    /// The scripted flows' frame: replay, LAN, GPGNet, mods, load.
    void run_flows();
    void drive_scripted_mouse();
    /// The UI's frame: the camera's input, events, the networks, the UI's
    /// threads and beats.
    void update_ui(double dt, double ui_wall_dt);
    /// Its scripts' part: the UI's clock, its threads, OnBeat and the beat
    /// functions.
    void run_ui_scripts(double dt, double ui_wall_dt);
    /// Clicks and keys on this frame's world: the focus army, selection
    /// and orders.
    void update_input(double dt, const sim::FrameView& frame_view);
    /// This frame drawn, and captured when it is the capture's.
    /// `before_prepare(drawn)` runs before Phase A (`prepare_live_and_ui`),
    /// told whether this frame is drawn at all. `before_snapshot()` runs
    /// immediately after Phase A finishes all live-sim/UI-script reads and
    /// right before Phase B (`render_snapshot`), so `start_sim()` can launch
    /// the sim thread to overlap with GPU fence wait and snapshot rendering.
    void render(const sim::FrameView& frame_view, const std::function<void(bool)>& before_prepare,
                const std::function<void()>& before_snapshot = {});
    void update_title(double dt);

    // window_session.cpp: the UI's requests between games.
    /// The UI asked to exit (ExitApplication).
    bool exit_requested();
    /// A game, replay or saved game launched from the lobby or a dialog, or
    /// the game in play launched again (RestartSession).
    void handle_launch();
    /// A frame while the launched game loads (Moho's WLD_DoLoading, which
    /// returns at once each frame until the loader is done): the loader's
    /// job collected when it is done, and the loading screen's frame drawn.
    /// Nothing reads a sim: there is none yet that is the game's.
    void loading_frame(double dt, std::chrono::high_resolution_clock::time_point started);
    /// The launched game's world, begun here and loaded by the loader.
    void start_world_load();
    /// Run `job` on the loader's thread (or, without one, here, after the
    /// next frame is drawn).
    void start_load_job(std::function<void()> job);
    /// The loader's job is done (what it threw, thrown here).
    bool load_job_done();
    /// What follows a job: a saved game's restore, the world loaded again
    /// after a failed one, or the game in (finish_launch).
    void advance_load();
    /// The launched game in: its replay or catch-up, its network session,
    /// and its interface (or, for a loaded game, its wait for its
    /// post-load).
    void finish_launch();
    /// The run ends while a game loads: the loader's job waited for, and
    /// what it made the App's, to go as a game's does.
    void abandon_load();
    /// Whether the loader has a thread of its own: as the sim's ticks do
    /// (--no-sim-thread, and --profile, whose zones are this thread's, keep
    /// it here).
    bool load_threaded() const;
    /// Back to the front end (the score screen's Continue, ReturnToLobby).
    void handle_return_to_lobby();

    // window_load_flow.cpp: --load-flow-test.
    /// Its globals, into the current UI state.
    void load_flow_globals();
    /// Its frame: each load catches up, plays on, and moves to the next.
    void load_flow_frame();
    /// Once the loaded game has played on: save it again as retail's Save
    /// dialog does, and check what saving refuses.
    void save_again_in_load_flow();
    /// The loads' resume ticks against the plan.
    int finish_load_flow();

    // The App's own work, under the names the loop calls it by.
    void save_last_game() { app.save_last_game(); }
    void reset_ui_state(const std::string* game_mods = nullptr,
                        const std::vector<std::string>* ui_mods = nullptr) {
        app.reset_ui_state(game_mods, ui_mods);
    }
    bool check_catch_up() { return app.check_catch_up(); }
    Restore restore_save(const sim::SavedGame& save, std::string& why) {
        return app.restore_save(save, why);
    }

    static constexpr double kScreenshotFrameDt = 1.0 / 60.0;
    /// --fast-match draws one frame in this many while the game plays: the
    /// renderer keeps taking the sim's events, and the run spends its time
    /// on the sim.
    static constexpr osc::u32 kFastMatchDrawEvery = 50;
    /// --fast-match: in the game (a tick a frame), and done (its ticks run).
    bool fast_match_in_game() const;
    bool fast_match_done() const;
    osc::u32 fast_match_frames = 0;
    osc::u32 fast_match_drawn = 0;
    /// Scripted windowed runs (a test mode's, --replay-flow-test): four
    /// frames per sim tick, on a fixed clock.
    static constexpr double kInterpFrameDt = sim::SimState::SECONDS_PER_TICK / 4.0;
    /// A loaded game catching up ticks for this long each frame.
    static constexpr auto kCatchUpFrameBudget = std::chrono::milliseconds(100);

    App& app;
    // The App's state, as the loop named it.
    int& argc = app.argc;
    char**& argv = app.argv;
    TestModes*& tests = app.tests;
    const lua::InitConfig& config = app.config;
    Options& opt = app.opt;
    std::unique_ptr<lua::LuaState>& sim_lua_state = app.sim_lua_state;
    vfs::VirtualFileSystem& vfs = app.vfs;
    lua::InitLoader& loader = app.loader;
    blueprints::BlueprintStore& store = app.store;
    audio::SoundManager& sound = app.sound;
    WorldInterp& world_interp = app.world_interp;
    std::unique_ptr<sim::SimState>& sim_state = app.sim_state;
    lua::ScenarioMetadata& scenario_meta = app.scenario_meta;
    std::optional<sim::ReplayPlayback>& catch_up = app.catch_up;
    std::optional<u32>& restored_at = app.restored_at;
    lua::LuaState& ui_lua_state = app.ui_lua_state;
    blueprints::BlueprintStore& ui_store = app.ui_store;
    core::Preferences& prefs = app.prefs;
    std::optional<lua::SpecialFiles>& special_files = app.special_files;
    ui::WldUIProvider& wld_provider = app.wld_provider;
    ui::UIControlRegistry& ui_registry = app.ui_registry;
    sim::ThreadManager& ui_thread_manager = app.ui_thread_manager;
    u32& ui_frame_count = app.ui_frame_count;
    lua::BeatFunctionRegistry& beat_registry = app.beat_registry;
    ui::Console& console = app.console;
    GameStateManager& game_state_mgr = app.game_state_mgr;
    Engine& engine = app.engine;
    std::unique_ptr<lua::SmokeTestHarness>& instrument_harness = app.instrument_harness;

    // The loop's own state, in the order it made it.
    osc::renderer::Renderer renderer;
    /// Scripted captures and checks render offscreen: no window to show,
    /// focus to steal, or compositor to wait for.
    const bool offscreen_capture;
    /// A player's window opens as FA's command line and options say
    /// (M217h); captures and scripted checks keep their fixed 1600x900.
    bool adapter_overridden = false;
    bool shown_fullscreen = false;
    /// The UI's root frame: the size the window was asked for, until its
    /// swapchain has it (the resize lands a frame or more later), then the
    /// swapchain's (review: the boot laid the front end out at 1600x900).
    u32 root_width = 0;
    u32 root_height = 0;
    std::vector<Resolution> display_modes;
    /// Player input handler (ARMY_1 = index 0)
    osc::renderer::InputHandler input_handler;
    /// Factory queue display (M140c)
    osc::lua::FactoryQueueDisplay factory_queue;
    /// SimCallback queue (UI→Sim bridge, M138a)
    osc::sim::SimCallbackQueue sim_callback_queue;
    double sim_accumulator = 0.0;
    /// The sim's own thread (OE-134), and its job's state: the tick it began
    /// at, the tick count when last collected, and the peers its lockstep
    /// rounds dropped (let go at the collect).
    std::unique_ptr<SimThread> sim_thread;
    std::optional<renderer::BuildGhost> cached_ghost;
    bool root_resize_pending = false;
    std::optional<bool> tracking_notice;
    bool last_over_ui_valid = false;
    bool last_over_ui_value = false;
    f64 last_over_ui_mx = 0.0;
    f64 last_over_ui_my = 0.0;
    u32 job_tick0 = 0;
    /// --save-at's ticks in this window: the next to save at (an index)
    size_t next_save = 0;
    /// Whether a tick now would pass the next --save-at tick: the ticks stop
    /// there, for the save to be the game at that tick.
    bool at_save_tick() const;
    /// Save the game after each --save-at tick reached (the sim not running).
    void write_due_saves();
    /// The game paused by its players, or over, as the last frame that
    /// collected the sim found it: its beats run at the tick rate and its
    /// drawn time stands (held_dt).
    bool sim_held = false;

    u32 collected_tick = 0;
    std::vector<u32> job_dropped;
    std::vector<std::string> job_disconnected;
    /// The frames' wall times while a game plays: how many, their sum, the
    /// worst, and those over 20, 33 and 50 ms (at 60 fps: one frame dropped,
    /// two, three).
    struct FrameTimes {
        u64 frames = 0;
        double total_ms = 0, worst_ms = 0;
        u64 over_20 = 0, over_33 = 0, over_50 = 0;
        double in_game_s = 0; ///< for --play-for
        /// The drawn game time (note_drawn_time): frames it stood still
        /// while the game ran, and its pace's change from frame to frame,
        /// summed over the frames counted.
        u64 held = 0;
        double uneven = 0, expected = 0, last_drawn = -1.0, last_pace = -1.0;
    } game_frames;
    /// The same over the stretch the match record's next `perf` record
    /// covers (write_perf_sample), with the ticks' own run time.
    struct PerfStretch {
        double wall_s = 0;
        std::vector<float> frame_ms;
        u32 over_33 = 0, held = 0;
        double pace_change = 0;
        u32 paces = 0;
        double tick_ms = 0, tick_ms_worst = 0;
        u32 ticks_timed = 0;
        void clear() { *this = PerfStretch{}; }
    } perf_stretch;
    /// A sim job's run time and ticks (the sim thread's, read once collected).
    double job_ms = 0;
    u32 job_ticks = 0;
    double sim_tick_ms_ema = 0.0;
    osc::SkippedFrameDelta skipped_ui_dt;
    osc::SkippedFrameDelta skipped_ui_wall_dt;
    /// The ticks' run time, into perf_stretch: `ticks` run in `ms`.
    void time_ticks(double ms, u32 ticks);
    /// Every ten seconds of a game's frames, a `perf` record in the match
    /// record; and the moments the player marked.
    void write_perf_sample();
    /// The last frames' times (Moho's RollingFrameRates), whose median the
    /// session runs on: begin_frame's session_dt. The engine loads a game
    /// before its first frame, where Moho's loading screen runs frames, so the
    /// ring starts as if after nine frames that took no time: the first
    /// frames' long renders give the game nothing, as Moho's median drops
    /// them among the loading screen's.
    osc::RollingFrameTimes frame_times = osc::RollingFrameTimes::full_of(0.0);
    /// This frame's time for the session (the sim's ticks and beats, and the
    /// world's interpolation): the median of the last frame times, as Moho's
    /// CScApp::Main gives WLD_Frame, or the fixed step of a capture.
    double session_dt = 0.0;
    /// This frame's time, unclamped, for the UI's clock (CurrentTime and
    /// WaitSeconds), which is Moho's system timer: a hitch counts in full.
    double wall_dt = 0.0;
    /// The frame's time the drawn world moves on by: the wall's, not the
    /// session's median (units then keep pace with the screen), a hitch's
    /// held to a quarter second; a capture's fixed step (its frames repeat).
    double drawn_dt() const;
    /// The entities whose loops the frame's sound plays (update_world_sounds).
    EntityLoopSources loop_sources;
    std::optional<osc::sim::ReplayPlayback> active_playback; // a replay being watched
    /// What the game in play was launched from (Moho's session's launch
    /// info), for RestartSession: none at the front end.
    std::optional<SessionLaunch> session_launch;
    /// A launched game while it loads (handle_launch to finish_launch).
    struct Loading {
        /// (Defined out of line: clang 18 takes a nested class with member
        /// initializers for not default-constructible while the enclosing
        /// class is incomplete, and std::optional<Loading> asks then.)
        Loading();
        std::string scenario;
        std::optional<osc::sim::Replay> launch_replay;
        std::optional<osc::sim::SavedGame> launch_save;
        /// A new game started again (RestartSession): its own setup
        std::optional<osc::sim::GameSetup> restart;
        /// What it is launched from: session_launch once it is in
        SessionLaunch launch;
        /// The world being loaded, then (a saved game's) its snapshot
        /// restoring into the sim the world loaded
        enum class Stage { World, Restore } stage = Stage::World;
        WorldLoad world;
        /// The world loaded with no critical failure
        bool world_ok = false;
        /// The world loaded again after its restore failed (no restore)
        bool reloaded = false;
        Restore restore = Restore::Skipped;
        std::string why; ///< why the save wasn't restored
        std::chrono::steady_clock::time_point restore_started;
        /// The job, without a loader's thread: run once the frame is drawn
        std::function<void()> job_here;
    };
    std::optional<Loading> loading;
    /// The loader's own thread (Moho's CWldSessionLoaderImpl worker): one
    /// job at a time.
    std::unique_ptr<SimThread> load_thread;
    /// FA's command mode drives world clicks (read once per frame).
    osc::renderer::CommandMode current_command_mode;
    bool ghost_from_mode = false;
    std::chrono::high_resolution_clock::time_point prev_time;
    double title_update_timer = 0.0;
    double fps_accum = 0.0;
    int fps_frames = 0;
    double display_fps = 0.0;
    std::unordered_set<osc::sim::EntityId> prev_selection;
    std::vector<std::pair<osc::sim::EntityId, osc::u32>> prev_selection_upgrades;
    /// --screenshot <png> [--screenshot-frame N]: render N frames on a
    /// fixed 60 Hz clock (so frame N is identical run to run), capture the
    /// presented image, write it, and exit. Used for golden-image tests and
    /// documentation shots. --golden <name> [--golden-update]: capture
    /// like --screenshot and compare against <golden dir>/<name>.png
    /// (OSC_GOLDEN_DIR, else the user state dir). Goldens contain game art,
    /// so they live outside the repository; a missing golden exits 77
    /// (CTest "skipped").
    std::string golden_name;
    bool golden_update = false;
    std::filesystem::path golden_path;
    std::string screenshot_path;
    osc::u32 screenshot_frame = 0;
    osc::u32 frames_rendered = 0;
    /// --render-bench (M223b): the scene's frames, recorded once the game is in.
    std::unique_ptr<RenderBench> render_bench;
    bool screenshot_done = false;
    bool screenshot_ok = false;
    bool replay_flow_done = false;
    osc::u32 replay_flow_frames = 0;
    // --load-flow-test, as a player might go (M208a, M191 step 4): see
    // window_load_flow.cpp. Each game starts in a UI state of its own, so
    // what the flow needs (the save's profile and file) is kept here, not
    // in Lua globals.
    bool load_flow_done = false;
    int load_flow_phase = 0;
    bool load_flow_saw_catch_up = false;          // this load began catching up
    std::optional<osc::u32> load_flow_resumed_at; // ...and was the player's from here
    std::vector<osc::u32> load_flow_resumes;      // every load's resume tick
    osc::u32 load_flow_frames = 0;
    osc::u32 load_flow_front_end_frames = 0;
    std::string load_flow_profile;
    std::string load_flow_file;
    /// --lan-game-host / --lan-game-join: retail's LAN lobby, from here to
    /// a game in lockstep with the other process (M218c).
    std::optional<osc::app::LanGameTest> lan_game;
    /// --mods-flow-test: a skirmish with mods (M221b), launched from the
    /// front end, through retail's lobby and its mod manager (M221c), or a
    /// recorded one watched.
    std::optional<osc::app::ModsFlowTest> mods_flow;
    std::optional<osc::app::SelfDestructFlowTest> self_destruct_flow;
    std::optional<osc::app::RestartFlowTest> restart_flow;   ///< (#811)
    std::optional<osc::app::CampaignFlowTest> campaign_flow; ///< (M209b)
    std::optional<osc::app::LoadingScreenTest> loading_screen;
    std::optional<osc::app::UiClicks> ui_clicks;
    std::optional<osc::app::ScriptedMouse> scripted_mouse;
    /// The matchmaking client closed its link while no game plays: without
    /// it the game has nothing to do (M220a).
    bool gpgnet_done = false;
    osc::u32 gpgnet_logged_tick = 0;
    bool command_graph_shown = false;
    /// OnFirstUpdate, once after the game's first tick (each game's).
    bool first_update_fired = false;
    std::optional<osc::u32>& world_ui_after_post_load = app.world_ui_after_post_load;
    /// Build the waiting interface once the post-load has run.
    void finish_world_ui_after_post_load();
};

} // namespace osc::app
