// The session's functions in the user state, as Moho's binders check their
// calls: the argument count first (kLuaExpectedArgsWarning, with each
// function's own usage), then, for those that read the session, that one is
// active (WLD_GetActiveSession), as faf-re's Sim.cpp and SessionStartup.cpp
// show.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <fmt/format.h>

#include "app/app_internal.hpp"
#include "app/support.hpp"
#include "core/fixed_step.hpp"
#include "core/game_state.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "lua/sim_sync.hpp"
#include "lua/user_bindings.hpp"
#include "sim/lua_sim.hpp"
#include "sim/manipulator.hpp"
#include "sim/replay.hpp"
#include "sim/shield.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "ui/ui_control.hpp"

extern "C" {
#include <lua.h>
}

#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

/// A game's user state: the UI's bindings over a sim, as App::init_ui_state
/// registers them, in a session (the game state manager in its registry,
/// playing).
struct UserState {
    osc::lua::LuaState lua;
    osc::sim::SimState sim{lua.raw(), nullptr};
    osc::ui::UIControlRegistry registry;
    osc::GameStateManager mgr;

    UserState() {
        osc::lua::register_moho_bindings(lua, sim);
        osc::lua::register_ui_bindings(lua, registry);
        osc::lua::register_user_bindings(lua);
        osc::app::register_session_ui_globals(lua);
        osc::lua::register_category_bindings(lua);
        lua_State* L = lua.raw();
        lua_pushstring(L, "__osc_game_state_mgr");
        lua_pushlightuserdata(L, &mgr);
        lua_rawset(L, LUA_REGISTRYINDEX);
        mgr.transition_to(osc::GameState::GAME, nullptr);
    }

    /// No sim for the UI, as at the front end or while a game loads.
    void drop_sim() { osc::sim::set_sim(lua.raw(), nullptr); }

    /// The error `code` raises, or "" when it ran.
    std::string error_of(const std::string& code) {
        auto r = lua.do_string(code);
        return r.ok() ? std::string() : r.error().message;
    }
};

} // namespace

TEST_CASE("Zero-argument session queries raise Moho's count error when given an argument",
          "[session][args]") {
    UserState s;
    // Each with the usage Moho registers for it (the retail exe's strings).
    const std::vector<std::pair<std::string, std::string>> queries = {
        {"GameTick", "Get the current game time in ticks. The game time is the simulation time, "
                     "that stops when the game is paused."},
        {"GetGameTimeSeconds", "float GetGameTimeSeconds() - returns game time in seconds"},
        {"GetFocusArmy", "GetFocusArmy()"},
        {"IsObserver", "IsObserver()"},
        {"GetSimRate", "number GetSimRate()"},
        {"GetGameSpeed", "Return the current game speed"},
        {"GetCurrentUIState", "state GetCurrentUIState() - returns 'splash', 'frontend' or 'game' "
                              "depending on the current state of the ui"},
        {"SessionIsActive", "Return true iff there is a session currently running"},
        {"SessionIsReplay", "Return true iff the active session is a replay session."},
        {"SessionIsMultiplayer", "Return true iff the active session is a multiplayer session."},
        {"SessionGetLocalCommandSource",
         "Return the local command source.  Returns 0 if the local client can't issue commands."},
        {"SessionGetCommandSourceNames", "Return a table of  command sources."},
    };
    for (const auto& [name, usage] : queries) {
        INFO(name);
        CHECK(s.error_of(name + "()").empty());
        CHECK(s.error_of(name + "(1)").ends_with(usage + "\n  expected 0 args, but got 1"));
        CHECK(s.error_of(name + "(nil, 2)").ends_with(usage + "\n  expected 0 args, but got 2"));
    }
}

namespace {

/// The user functions Moho refuses with no session, a call each takes, and
/// the error each raises then (faf-re Sim.cpp's kNoActiveSessionText,
/// kNoSessionStartedText and the functions' own texts).
constexpr std::pair<const char*, const char*> kSessionGated[] = {
    {"GameTick()", "No active session"},
    {"GameTime()", "No active session"},
    {"GetGameTimeSeconds()", "No active session"},
    {"GetGameTime()", "No session started."},
    {"GetSimRate()", "No session started."},
    {"FormatTime(61)", "No session started."},
    {"IsObserver()", "No session started."},
    {"GetArmiesTable()", "No session started."},
    {"SetFocusArmy(-1)", "No session started."},
    {"GetMouseWorldPos()", "No session started."},
    {"SessionGetScenarioInfo()", "no active session."},
    {"SessionIsReplay()", "no active session."},
    {"DecreaseBuildCountInQueue(1, 1)", "No active session!"},
    {"IncreaseBuildCountInQueue(1, 1)", "No active session!"},
    {"ParseEntityCategory('ALLUNITS')", "ParseEntityCategory: no session loaded"},
    {"EntityCategoryContains(nil, 'uel0001')", "EntityCategoryContains: no session loaded"},
    {"EntityCategoryFilterDown(nil, {})", "EntityCategoryFilterDown: no session loaded"},
    {"EntityCategoryFilterOut(nil, {})", "EntityCategoryFilterOut: no session loaded"},
};

} // namespace

TEST_CASE("Every Moho-gated user function raises Moho's text with no session",
          "[session][frontend]") {
    UserState s;
    // In a game, each answers.
    for (const auto& [call, error] : kSessionGated) {
        INFO(call);
        CHECK(s.error_of(call).empty());
    }

    // The front end: no game, and no sim for the UI.
    s.mgr.transition_to(osc::GameState::FRONT_END, nullptr);
    s.drop_sim();
    CHECK(s.error_of("assert(SessionIsActive() == false)").empty());
    for (const auto& [call, error] : kSessionGated) {
        INFO(call);
        CHECK(s.error_of(call).ends_with(error));
    }
    // The count is checked first, as Moho's binders do.
    CHECK(s.error_of("GameTick(1)").ends_with("expected 0 args, but got 1"));
    CHECK(s.error_of("FormatTime()").ends_with("expected 1 args, but got 0"));
    CHECK(s.error_of("SetFocusArmy(1, 2)").ends_with("expected 1 args, but got 2"));
    // A script's pcall sees it, as a front-end check of Moho's would.
    CHECK(s.error_of(R"(
        local ok, err = pcall(GameTick)
        assert(not ok and string.find(err, 'No active session', 1, true), tostring(err))
    )")
              .empty());
}

TEST_CASE("A game's session is active while it loads its sim and after its score screen ends it",
          "[session]") {
    UserState s;
    // Loading, before the sim is made (the launch's loading screen): none,
    // as SessionIsActive answers.
    s.mgr.transition_to(osc::GameState::LOADING, nullptr);
    s.drop_sim();
    CHECK(s.error_of("assert(SessionIsActive() == false)").empty());
    CHECK(s.error_of("GameTick()").ends_with("No active session"));

    // With its sim: one.
    UserState loaded;
    loaded.mgr.transition_to(osc::GameState::LOADING, nullptr);
    CHECK(loaded.error_of("assert(SessionIsActive() == true)").empty());
    CHECK(loaded.error_of("assert(GameTick() == 0)").empty());

    // The score screen's SessionEndGame stops the sim, but the session stays
    // active until the game is left (Moho's help: "The session says active"):
    // retail's score.lua reads GetArmiesTable and SessionIsReplay after it.
    UserState ended;
    REQUIRE(ended.error_of("SessionEndGame()").empty());
    CHECK(ended.error_of("assert(SessionIsActive() == false)").empty());
    CHECK(ended.error_of("assert(type(GetArmiesTable().armiesTable) == 'table')").empty());
    CHECK(ended.error_of("assert(SessionIsReplay() == false)").empty());
}

TEST_CASE("GetGameTime and FormatTime give Moho's hours, minutes and seconds", "[session][time]") {
    UserState s;
    CHECK(s.error_of("assert(GetGameTime() == '00:00:00', GetGameTime())").empty());
    for (int i = 0; i < 375; ++i) {
        s.sim.tick();
    }
    CHECK(s.error_of("assert(GetGameTime() == '00:00:37', GetGameTime())").empty());

    constexpr std::pair<const char*, const char*> kFormatted[] = {
        {"3725", "01:02:05"}, {"59.9", "00:00:59"}, {"90061.7", "25:01:01"}, {"-5", "00:00:-5"}};
    for (const auto& [seconds, text] : kFormatted) {
        CHECK(s.error_of(
                   fmt::format("assert(FormatTime({0}) == '{1}', FormatTime({0}))", seconds, text))
                  .empty());
    }
}

TEST_CASE("The user side's game time runs on between ticks, as Moho's", "[session][time]") {
    UserState s;
    lua_State* L = s.lua.raw();
    const auto seconds = [&](const char* function) {
        lua_getglobal(L, function);
        REQUIRE(lua_pcall(L, 0, 1, 0) == 0);
        const double answer = lua_tonumber(L, -1);
        lua_pop(L, 1);
        return answer;
    };
    const auto check_time = [&](double expected) {
        CHECK_THAT(seconds("GameTime"), Catch::Matchers::WithinAbs(expected, 1e-5));
        CHECK_THAT(seconds("GetGameTimeSeconds"), Catch::Matchers::WithinAbs(expected, 1e-5));
        CHECK(seconds("GameTick") == s.sim.tick_count());
    };
    for (int i = 0; i < 9; ++i) {
        s.sim.tick();
    }
    check_time(0.9);
    s.mgr.note_tick_part(9, 0.25, true);
    check_time(0.925);
    s.mgr.note_tick_part(9, 0.75, false);
    check_time(0.975);

    s.sim.tick();
    check_time(1.0);
    s.mgr.note_tick_part(10, 0.05, true);
    check_time(1.005);

    s.mgr.note_tick_part(10, 3.0, false);
    check_time(1.1);
    s.mgr.note_tick_part(10, 0.2, false);
    check_time(1.1);

    s.mgr.transition_to(osc::GameState::SCORE, nullptr);
    s.mgr.transition_to(osc::GameState::GAME, nullptr);
    check_time(1.0);

    for (int i = 10; i < 19; ++i) {
        s.sim.tick();
    }
    s.mgr.note_tick_part(19, 0.5, true);
    CHECK(s.error_of("assert(GetGameTime() == '00:00:01', GetGameTime())").empty());
    s.mgr.note_tick_part(19, 0.1, true);
    CHECK(s.error_of("assert(GetGameTime() == '00:00:02', GetGameTime())").empty());
}

TEST_CASE("Frame by frame the user side's game time follows the loop's clock and never goes back",
          "[session][time]") {
    UserState s;
    constexpr double kStep = osc::sim::SimState::SECONDS_PER_TICK;
    constexpr double kFrame = 1.0 / 60.0;
    const auto now = [&s] {
        lua_State* L = s.lua.raw();
        lua_getglobal(L, "GetGameTimeSeconds");
        REQUIRE(lua_pcall(L, 0, 1, 0) == 0);
        const double answer = lua_tonumber(L, -1);
        lua_pop(L, 1);
        return answer;
    };
    double accumulator = 0.0;
    double last = 0.0;
    bool one_tick = false;
    const auto check_forward = [&] {
        const double time = now();
        CHECK(time >= last);
        CHECK(time >= static_cast<float>(s.sim.tick_count() * kStep));
        CHECK(time <= static_cast<float>((s.sim.tick_count() + 1) * kStep));
        last = time;
    };
    for (int frame = 1; frame <= 60; ++frame) {
        const int ticks = osc::session_ticks(accumulator, one_tick, kFrame, kStep, 8);
        check_forward();
        for (int i = 0; i < ticks; ++i) {
            s.sim.tick();
            check_forward();
        }
        s.mgr.note_tick_part(s.sim.tick_count(), accumulator / kStep, ticks > 0);
        check_forward();
        CHECK_THAT(last, Catch::Matchers::WithinAbs(frame * kFrame, 1e-5));
    }

    const osc::u32 held = s.sim.tick_count();
    for (int frame = 0; frame < 30; ++frame) {
        const int beats = osc::session_ticks(accumulator, one_tick, kFrame, kStep, 8);
        s.mgr.note_tick_part(held, accumulator / kStep, beats > 0);
        check_forward();
    }
    CHECK_THAT(last, Catch::Matchers::WithinAbs((held + 1) * kStep, 1e-5));
    s.sim.tick();
    check_forward();
    s.mgr.note_tick_part(held + 1, accumulator / kStep, true);
    check_forward();
}

namespace {

/// A sim of a player and a civilian army, its own state with its own
/// bindings, and a game's UI state bound to it.
struct ArmyWorld {
    osc::lua::LuaState sim_lua;
    osc::sim::SimState sim{sim_lua.raw(), nullptr};
    osc::lua::LuaState ui;
    osc::ui::UIControlRegistry registry;
    osc::GameStateManager mgr;
    osc::lua::SyncQueue sync;

    ArmyWorld() {
        osc::lua::register_moho_bindings(sim_lua, sim);
        osc::lua::register_sim_bindings(sim_lua, sim);
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("NEUTRAL_CIVILIAN", "NEUTRAL_CIVILIAN");
        sim.get_army(1)->set_civilian(true);
        osc::lua::register_moho_bindings(ui, sim);
        osc::lua::register_ui_bindings(ui, registry);
        osc::lua::register_user_bindings(ui);
        osc::app::register_session_ui_globals(ui);
        lua_State* L = ui.raw();
        lua_pushstring(L, "__osc_game_state_mgr");
        lua_pushlightuserdata(L, &mgr);
        lua_rawset(L, LUA_REGISTRYINDEX);
        mgr.transition_to(osc::GameState::GAME, nullptr);
        osc::lua::set_focus_army(sim_lua.raw(), L, 0);
        REQUIRE(run(sim_lua, "function ResetSyncTable() Sync = {} end ResetSyncTable()").empty());
    }

    static std::string run(osc::lua::LuaState& state, const std::string& code) {
        auto r = state.do_string(code);
        return r.ok() ? std::string() : r.error().message;
    }

    void deliver() { sync.deliver(sim_lua.raw(), ui.raw()); }

    void tick_on_thread(const std::string& change, const std::string& meanwhile = {}) {
        sync.prepare_threaded(sim_lua.raw(), ui.raw());
        sim.set_ticking_elsewhere(true);
        std::string error;
        std::thread worker([&] {
            error = run(sim_lua, change);
            sync.queue(sim_lua.raw(), nullptr);
        });
        const std::string seen = meanwhile.empty() ? std::string() : run(ui, meanwhile);
        worker.join();
        CHECK(error.empty());
        CHECK(seen.empty());
    }
    void collect() { sim.set_ticking_elsewhere(false); }
};

} // namespace

TEST_CASE("Every army's score is shown, a civilian's too, until SetArmyShowScore hides it",
          "[session]") {
    ArmyWorld w;
    const auto& run = ArmyWorld::run;
    osc::sim::SimState& sim = w.sim;
    osc::lua::LuaState& sim_lua = w.sim_lua;
    osc::lua::LuaState& ui = w.ui;
    w.deliver();

    // Moho's mShowScore starts on for every army: the score screens leave
    // civilians out by `civilian`, and the unit view names their units.
    CHECK(run(ui, "local t = GetArmiesTable().armiesTable\n"
                  "assert(t[1].showScore == true and t[2].showScore == true)\n"
                  "assert(t[2].civilian == true)\n")
              .empty());
    // SetArmyShowScore takes the army by number or name.
    CHECK(run(sim_lua, "SetArmyShowScore(2, false)").empty());
    CHECK_FALSE(sim.get_army(1)->show_score());
    CHECK(run(ui, "assert(GetArmiesTable().armiesTable[2].showScore == true)").empty());
    w.deliver();
    CHECK(run(ui, "assert(GetArmiesTable().armiesTable[2].showScore == false)").empty());
    CHECK(run(sim_lua, "SetArmyShowScore('ARMY_1', false)\nSetArmyShowScore('ARMY_1', true)")
              .empty());
    CHECK(sim.get_army(0)->show_score());
    CHECK(run(sim_lua, "SetArmyShowScore(1)")
              .ends_with("SetArmyColor(army, bool) - determines if the user should be able to "
                         "see the army score\n  expected 2 args, but got 1"));
}

namespace {

constexpr const char* kChangeArmy = R"(
    SetArmyShowScore(1, false)
    SetArmyOutOfGame(1)
    SetArmyColor(1, 1, 2, 3)
    SetArmyFactionIndex(1, 2)
    SetCommandSource(0, 4, true)
)";
constexpr const char* kArmyBefore = R"(
    local t = GetArmiesTable()
    local army = t.armiesTable[1]
    assert(t.numArmies == 2 and table.getn(t.armiesTable) == 2, 'armies')
    assert(army.showScore == true, 'showScore')
    assert(army.outOfGame == false, 'outOfGame')
    assert(army.color == 'ffFFFFFF', army.color)
    assert(army.faction == faction_before, 'faction')
    assert(table.getn(army.authorizedCommandSources) == 0, 'sources')
)";
constexpr const char* kArmyAfter = R"(
    local army = GetArmiesTable().armiesTable[1]
    assert(army.showScore == false, 'showScore')
    assert(army.outOfGame == true, 'outOfGame')
    assert(army.color == 'ff010203', army.color)
    assert(army.faction == 2, 'faction')
    assert(army.authorizedCommandSources[1] == 5, 'sources')
    assert(army.nickname == 'ARMY_1' and army.ArmyName == 'ARMY_1' and army.armyIndex == 0, 'name')
    assert(army.human == true and army.civilian == false, 'human')
)";

} // namespace

TEST_CASE("GetArmiesTable gives the armies as the last beat delivered left them",
          "[session][sync]") {
    ArmyWorld w;
    w.sim.begin_command_sources();
    REQUIRE(ArmyWorld::run(w.ui, "faction_before = GetArmiesTable().armiesTable[1].faction\n"
                                 "assert(faction_before ~= 2)")
                .empty());
    SECTION("ticks on the main thread") {
        w.deliver();
        CHECK(ArmyWorld::run(w.sim_lua, kChangeArmy).empty());
        CHECK(ArmyWorld::run(w.ui, kArmyBefore).empty());
        w.sync.queue(w.sim_lua.raw(), w.ui.raw());
        CHECK(ArmyWorld::run(w.ui, kArmyBefore).empty());
    }
    SECTION("ticks on the sim's thread") {
        w.deliver();
        w.tick_on_thread(kChangeArmy, kArmyBefore);
        CHECK(ArmyWorld::run(w.ui, kArmyBefore).empty());
        w.collect();
        CHECK(ArmyWorld::run(w.ui, kArmyBefore).empty());
    }
    SECTION("a first tick on the sim's thread, before any beat came") {
        w.tick_on_thread(kChangeArmy, kArmyBefore);
        CHECK(ArmyWorld::run(w.ui, kArmyBefore).empty());
        w.collect();
        CHECK(ArmyWorld::run(w.ui, kArmyBefore).empty());
    }
    w.deliver();
    CHECK(ArmyWorld::run(w.ui, kArmyAfter).empty());
}

TEST_CASE("GetResourceSharing answers as the last beat delivered left the focus army",
          "[session][sync]") {
    ArmyWorld w;
    w.deliver();
    const char* const shares = "assert(GetResourceSharing() == true)";
    REQUIRE(ArmyWorld::run(w.ui, shares).empty());
    lua_State* S = w.sim_lua.raw();
    lua_newtable(S);
    lua_pushstring(S, "_c_object");
    lua_pushlightuserdata(S, w.sim.get_army(0));
    lua_rawset(S, -3);
    lua_setglobal(S, "brain");
    const char* const stop = "moho.aibrain_methods.SetResourceSharing(brain, false)";
    SECTION("ticks on the main thread") {
        CHECK(ArmyWorld::run(w.sim_lua, stop).empty());
        w.sync.queue(S, w.ui.raw());
        CHECK(ArmyWorld::run(w.ui, shares).empty());
    }
    SECTION("ticks on the sim's thread") {
        w.tick_on_thread(stop, shares);
        CHECK(ArmyWorld::run(w.ui, shares).empty());
        w.collect();
        CHECK(ArmyWorld::run(w.ui, shares).empty());
    }
    w.deliver();
    CHECK(ArmyWorld::run(w.ui, "assert(GetResourceSharing() == false)").empty());
}

TEST_CASE("Sync.PausedBy and TimeoutsRemaining tell of the pause in each beat's Sync",
          "[session][sync]") {
    ArmyWorld w;
    w.sim.set_pause_timeouts(1, 3);
    REQUIRE(ArmyWorld::run(w.sim_lua, R"(
        sim_saw = false
        function ResetSyncTable()
            if Sync.PausedBy or Sync.TimeoutsRemaining then sim_saw = true end
            Sync = {}
        end
    )")
                .empty());
    const char* const unpaused =
        "assert(Sync.PausedBy == nil and Sync.TimeoutsRemaining == nil, tostring(Sync.PausedBy))";
    const char* const paused = "assert(Sync.PausedBy == 2, tostring(Sync.PausedBy))\n"
                               "assert(Sync.TimeoutsRemaining == 2, 'timeouts')";
    const auto play = [&](const auto& beat) {
        beat();
        CHECK(ArmyWorld::run(w.ui, unpaused).empty());
        w.sim.request_pause(1);
        for (int i = 0; i < 2; ++i) {
            beat();
            CHECK(ArmyWorld::run(w.ui, paused).empty());
        }
        w.sim.resume(0);
        beat();
        CHECK(ArmyWorld::run(w.ui, unpaused).empty());
        // A source without a limit has -1, as the original's
        w.sim.request_pause(0);
        beat();
        CHECK(ArmyWorld::run(w.ui, "assert(Sync.PausedBy == 1 and Sync.TimeoutsRemaining == -1)")
                  .empty());
    };
    SECTION("queued beats") {
        play([&] {
            w.tick_on_thread("");
            w.collect();
            w.deliver();
        });
    }
    SECTION("no beat queued") {
        play([&] { w.deliver(); });
    }
    CHECK(ArmyWorld::run(w.sim_lua, "assert(sim_saw == false)").empty());
}

TEST_CASE("Retail's and FAF's UserSync hear a pause once, from Sync.PausedBy", "[session][sync]") {
    ArmyWorld w;
    // schook/lua/UserSync.lua:100-108, as FAF's lua/UserSync.lua:388-395
    REQUIRE(ArmyWorld::run(w.ui, R"(
        heard = {}
        gamemain = {
            OnPause = function(by, left) table.insert(heard, 'pause ' .. by .. ' ' .. left) end,
            OnResume = function() table.insert(heard, 'resume') end,
        }
        __modules = {['/lua/ui/game/gamemain.lua'] = gamemain}
        Sync, PreviousSync = {}, {}
        function OnSync()
            if Sync.PausedBy then
                if not PreviousSync.PausedBy then
                    gamemain.OnPause(Sync.PausedBy, Sync.TimeoutsRemaining)
                end
            elseif PreviousSync.PausedBy then
                gamemain.OnResume()
            end
        end
    )")
                .empty());
    SECTION("retail's data") {}
    SECTION("FAF's data") {
        w.sim.set_faf_exe(true);
    }
    w.sim.set_pause_timeouts(0, 3);
    const auto beat = [&] {
        w.sync.queue(w.sim_lua.raw(), w.ui.raw());
        w.deliver();
    };
    beat();
    w.sim.request_pause(0);
    beat();
    beat();
    w.sim.resume(0);
    beat();
    beat();
    const std::string error = ArmyWorld::run(
        w.ui,
        "assert(table.concat(heard, ', ') == 'pause 1 2, resume', table.concat(heard, ', '))");
    INFO(error);
    CHECK(error.empty());
}

TEST_CASE("SessionGetLocalCommandSource is 0 in a replay, whose viewer commands nothing",
          "[session]") {
    UserState s;
    CHECK(s.error_of("assert(SessionGetLocalCommandSource() == 1)").empty());
    s.sim.set_playback(true);
    CHECK(s.error_of("assert(SessionIsReplay() and SessionGetLocalCommandSource() == 0)").empty());

    UserState loaded;
    osc::sim::Replay history;
    history.final_beat = 5;
    osc::sim::ReplayPlayback(history).resume(loaded.sim);
    REQUIRE(loaded.sim.playback());
    CHECK(loaded.error_of("assert(SessionGetLocalCommandSource() == 1)").empty());
}

TEST_CASE("A replay's viewer is an observer to the sim's scripts, whichever thread runs the ticks",
          "[session][sync]") {
    ArmyWorld w;
    const char* const note_focus = "Sync.Focus = GetFocusArmy()";
    osc::app::watch_replay(osc::sim::ReplayPlayback(osc::sim::Replay{}), w.sim, w.ui.raw());
    CHECK(w.sim.playback());
    SECTION("ticks on the main thread") {
        CHECK(ArmyWorld::run(w.sim_lua, note_focus).empty());
        w.sync.queue(w.sim_lua.raw(), w.ui.raw());
    }
    SECTION("ticks on the sim's thread") {
        w.tick_on_thread(note_focus);
        w.collect();
    }
    w.deliver();
    CHECK(ArmyWorld::run(w.ui, "assert(Sync.Focus == -1 and GetFocusArmy() == -1, Sync.Focus)")
              .empty());
}

TEST_CASE("GetArmiesTable's focusArmy is 1-based, and -1 for an observer", "[session]") {
    ArmyWorld w;
    CHECK(ArmyWorld::run(w.ui, "assert(GetArmiesTable().focusArmy == 1)").empty());
    osc::lua::set_focus_army(nullptr, w.ui.raw(), 1);
    CHECK(ArmyWorld::run(w.ui, "assert(GetArmiesTable().focusArmy == 2)").empty());
    osc::lua::set_focus_army(nullptr, w.ui.raw(), -1);
    CHECK(ArmyWorld::run(w.ui, "assert(GetArmiesTable().focusArmy == -1)").empty());
}

TEST_CASE("ShouldCreateInitialArmyUnits is false with /noinitialunits on the command line",
          "[session][scenario]") {
    osc::lua::LuaState sim_lua;
    osc::sim::SimState sim(sim_lua.raw(), nullptr);
    osc::lua::register_moho_bindings(sim_lua, sim);
    osc::lua::register_sim_bindings(sim_lua, sim);
    const auto answer = [&sim_lua] {
        auto r = sim_lua.do_string("__answer = ShouldCreateInitialArmyUnits()");
        REQUIRE(r.ok());
        lua_State* L = sim_lua.raw();
        lua_pushstring(L, "__answer");
        lua_rawget(L, LUA_GLOBALSINDEX);
        const bool yes = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        return yes;
    };

    // No command line known: the starting units are made.
    osc::lua::set_process_command_line(nullptr);
    CHECK(answer());

    // Moho's reads the process's command line (CFG_GetArgOption), case aside.
    const std::vector<std::string> with{"/map", "/maps/x/x_scenario.lua", "/NoInitialUnits"};
    const std::vector<std::string> without{"/map", "/maps/x/x_scenario.lua", "/nomovie"};
    osc::lua::set_process_command_line(&with);
    CHECK_FALSE(answer());
    // Scripts don't get it from the process: HasCommandLineArg answers from
    // a state's own copy, which only the UI state is given.
    osc::lua::LuaState ui;
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(ui, sim);
    osc::lua::register_ui_bindings(ui, registry);
    CHECK(ui.do_string("assert(HasCommandLineArg('/noinitialunits') == false)").ok());
    osc::lua::set_process_command_line(&without);
    CHECK(answer());

    // Its usage is empty in Moho, so its count error is the bare count.
    auto r = sim_lua.do_string("ShouldCreateInitialArmyUnits(1)");
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().message.find("expected 0 args, but got 1") != std::string::npos);
    osc::lua::set_process_command_line(nullptr);
}

TEST_CASE("ReturnToLobby is available from UI bindings", "[score][lua]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry ui_registry;

    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, ui_registry);

    auto result = lua.do_string("ReturnToLobby()");
    REQUIRE(result.ok());

    lua_State* L = lua.raw();
    lua_pushstring(L, "__osc_return_to_lobby");
    lua_rawget(L, LUA_REGISTRYINDEX);
    bool return_requested = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);

    REQUIRE(return_requested);
}

TEST_CASE("UI GetFocusArmy answers the focus army, 1-based", "[frontend][lua]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry ui_registry;

    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, ui_registry);

    lua_State* L = lua.raw();
    lua_pushstring(L, "__osc_focus_army");
    lua_pushnumber(L, 1);
    lua_rawset(L, LUA_REGISTRYINDEX);

    auto result = lua.do_string("focus_army = GetFocusArmy()");
    REQUIRE(result.ok());

    lua_getglobal(L, "focus_army");
    double focus_army = lua_isnumber(L, -1) ? lua_tonumber(L, -1) : 0.0;
    lua_pop(L, 1);
    CHECK(focus_army == 2.0);
}

TEST_CASE("UI unit handles stop resolving once the unit is unregistered", "[ui][lua]") {
    // UI scripts keep unit objects across beats (avatars, idle lists,
    // selections). They must resolve through the registry, never hold a
    // pointer: an unregistered entity waits in the graveyard and is freed at
    // the beat's end, while the script's handle lives on.
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry ui_registry;
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, ui_registry);

    auto acu = std::make_unique<osc::sim::Unit>();
    acu->set_army(0);
    acu->add_category("COMMAND");
    const auto id = sim.entity_registry().register_entity(std::move(acu));

    auto result = lua.do_string(R"(
        kept = GetArmyAvatars()[1]
        alive_idle = kept:IsIdle() and 1 or 0
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    lua_State* L = lua.raw();
    lua_getglobal(L, "alive_idle");
    CHECK(lua_tonumber(L, -1) == 1.0); // resolves: an idle unit
    lua_pop(L, 1);

    sim.entity_registry().unregister_entity(id); // into the graveyard
    sim.tick(); // the UI sees the world a tick at a time (M191 step 3)
    result = lua.do_string(R"(
        dead_idle = kept:IsIdle() and 1 or 0
        dead_avatars = GetArmyAvatars() == nil and 0 or 1 -- none: nil, as retail tests
    )");
    REQUIRE(result.ok());
    lua_getglobal(L, "dead_idle");
    CHECK(lua_tonumber(L, -1) == 0.0); // no longer resolves to the old unit
    lua_pop(L, 1);
    lua_getglobal(L, "dead_avatars");
    CHECK(lua_tonumber(L, -1) == 0.0);
    lua_pop(L, 1);
    sim.entity_registry().collect_garbage();
}

TEST_CASE("UI SetFocusArmy updates focus army registry state", "[frontend][lua]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry ui_registry;

    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, ui_registry);
    // A game loading: a session (with none, Moho's SetFocusArmy raises), but
    // no game interface yet, so the focus changes at once.
    osc::GameStateManager game_state;
    game_state.transition_to(osc::GameState::LOADING, nullptr);
    lua_pushstring(lua.raw(), "__osc_game_state_mgr");
    lua_pushlightuserdata(lua.raw(), &game_state);
    lua_rawset(lua.raw(), LUA_REGISTRYINDEX);

    auto result = lua.do_string(R"(
        SetFocusArmy(2)
        focus_army = GetFocusArmy()
    )");
    REQUIRE(result.ok());

    lua_State* L = lua.raw();
    lua_getglobal(L, "focus_army");
    double focus_army = lua_isnumber(L, -1) ? lua_tonumber(L, -1) : 0.0;
    lua_pop(L, 1);

    REQUIRE(focus_army == 2.0);
}

TEST_CASE("UI focus army preserves observer mode", "[frontend][lua]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry ui_registry;

    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, ui_registry);
    osc::GameStateManager game_state; // a game loading, as above
    game_state.transition_to(osc::GameState::LOADING, nullptr);
    lua_pushstring(lua.raw(), "__osc_game_state_mgr");
    lua_pushlightuserdata(lua.raw(), &game_state);
    lua_rawset(lua.raw(), LUA_REGISTRYINDEX);

    auto result = lua.do_string(R"(
        SetFocusArmy(-1)
        focus_army = GetFocusArmy()
    )");
    REQUIRE(result.ok());

    lua_State* L = lua.raw();
    lua_getglobal(L, "focus_army");
    double focus_army = lua_isnumber(L, -1) ? lua_tonumber(L, -1) : 0.0;
    lua_pop(L, 1);

    REQUIRE(focus_army == -1.0);
}
