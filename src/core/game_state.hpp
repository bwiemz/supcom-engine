#pragma once

#include "core/types.hpp"
#include "core/test_status.hpp"
#include "core/ui_registry_keys.hpp"
#include "lua/smoke_test.hpp"
#include <spdlog/spdlog.h>

#include <cstring>
#include <string>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

namespace osc {

enum class GameState : u8 {
    INIT,
    FRONT_END,
    LOADING,
    GAME,
    SCORE,
};

const char* game_state_to_string(GameState s);

/// Moho's UI state (EUIState, its process-global sUIState): which of
/// uimain.lua's entry points the user side last started. It is `None` until
/// the first, then Splash, FrontEnd, Game or Lobby, set just before the
/// entry point and the SetupUI that precedes it (StartUIMainEntryWithState),
/// so a new UI state's init scripts still see the last one. It is apart
/// from the GameStateManager's states, which have their own names and
/// transitions. GetCurrentUIState answers its name. User side only: the sim
/// never reads it.
enum class UIState : u8 {
    None,
    Splash,
    FrontEnd,
    Game,
    Lobby,
};

UIState ui_state();
void set_ui_state(UIState s);
/// Moho's lexical names: "none", "splash", "frontend", "game", "lobby".
const char* ui_state_to_string(UIState s);

class GameStateManager {
public:
    GameState current() const { return state_; }
    bool transition_to(GameState new_state, lua_State* ui_L);
    /// The client's pause: a replay's playback held, as Moho's session
    /// holds it (mReplayIsPaused), with no command to the sim. The UI hears
    /// the request that set it (gamemain.OnUserPause, from
    /// SessionRequestPause and SessionResume), not this: gamemain's OnPause
    /// and OnResume are a change of the sim's pause state.
    bool paused() const { return paused_; }
    void set_paused(bool p) { paused_ = p; }
    /// Moho's sim rate: the game speed as an integer (0 is normal). The sim
    /// runs at 10^(rate / 10) times normal.
    i32 sim_rate() const { return sim_rate_; }
    void set_sim_rate(i32 rate);
    /// Moho's GetSimRateRequested; the sim runs at it lowered to `limit` (GetSimRate).
    i32 requested_sim_rate() const { return requested_sim_rate_; }
    void request_sim_rate(i32 rate, i32 limit);
    static constexpr i32 kMinSimRate = -10;
    static constexpr i32 kMaxSimRate = 50;
    /// The original exe's fastest; FAF's patch (DelClampMaxSimRate) makes it kMaxSimRate.
    static constexpr i32 kRetailMaxSimRate = 10;
    /// The sim's speed, from the rate.
    f64 speed() const { return speed_; }
    bool game_over() const { return game_over_; }
    void set_game_over(bool v) {
        game_over_ = v;
        if (!v) sim_stopped_ = false; // a new session
    }
    /// SessionEndGame (the score screen opening): the session is over and
    /// the sim no longer ticks.
    bool sim_stopped() const { return sim_stopped_; }
    void stop_sim() { sim_stopped_ = true; }
    /// Moho's CWldSession::mTimeSinceLastTick, as the frame loop noted it for `tick`.
    f64 tick_part(u32 tick) const { return tick == part_tick_ ? tick_part_ : 0.0; }
    /// As SessionFrame's: within a tick it never goes back, and beats that didn't tick end it.
    void note_tick_part(u32 tick, f64 part, bool beats);

private:
    GameState state_ = GameState::INIT;
    bool paused_ = false;
    bool game_over_ = false;
    bool sim_stopped_ = false;
    i32 sim_rate_ = 0;
    i32 requested_sim_rate_ = 0;
    f64 speed_ = 1.0;
    u32 part_tick_ = 0;
    f64 tick_part_ = 0.0;
    static void call_setup_ui(lua_State* ui_L);
};

} // namespace osc

// Legacy helpers in osc::core namespace (used by existing main.cpp call sites)
namespace osc::core {

inline void call_lua_global(lua_State* L, const char* name) {
    lua_pushstring(L, name);
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_isfunction(L, -1)) {
        if (lua_pcall(L, 0, 0, 0) != 0) {
            const char* raw = lua_tostring(L, -1);
            std::string err = raw ? raw : "(unknown error)";
            spdlog::warn("{} error: {}", name, err);
            auto* harness = osc::lua::SmokeTestHarness::active_instance();
            if (harness) {
                harness->record(osc::lua::SmokeCategory::PcallError, err, name);
            }
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
    }
}

inline void push_imported_function(lua_State* L, const char* module, const char* name) {
    // A chunk returning a function of the name (LuaPlus main chunks get no
    // `arg`, and config.lua makes reading it an error).
    static const char* kImport = "return function(module, name)\n"
                                 "  local ok, m = pcall(import, module)\n"
                                 "  if ok and type(m) == 'table' then return m[name] end\n"
                                 "end\n";
    if (luaL_loadbuffer(L, kImport, std::strlen(kImport), "=import") != 0 ||
        lua_pcall(L, 0, 1, 0) != 0) {
        spdlog::warn("module loader error: {}", lua_tostring(L, -1));
        lua_pop(L, 1);
        lua_pushnil(L);
        return;
    }
    lua_pushstring(L, module);
    lua_pushstring(L, name);
    if (lua_pcall(L, 2, 1, 0) != 0) {
        spdlog::warn("{} import error: {}", module, lua_tostring(L, -1));
        lua_pop(L, 1);
        lua_pushnil(L);
    }
}

/// Push uimain's function `name` (SetupUI, StartGameUI): the global if a
/// script defined one (FAF's doscript'ed uimain), else
/// import('/lua/ui/uimain.lua')[name] as Moho calls it -- retail uimain
/// imports module-relatively ('uiutil.lua') and only works loaded as a
/// module. Pushes nil when neither exists.
inline void push_uimain_function(lua_State* L, const char* name) {
    lua_pushstring(L, name);
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_isfunction(L, -1)) return;
    lua_pop(L, 1);
    push_imported_function(L, "/lua/ui/uimain.lua", name);
}

inline void push_setup_ui(lua_State* L) { push_uimain_function(L, "SetupUI"); }

inline void call_setup_ui(lua_State* L) {
    push_setup_ui(L);
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
    if (lua_pcall(L, 0, 0, 0) != 0) {
        spdlog::warn("SetupUI error: {}", lua_tostring(L, -1));
        lua_pop(L, 1);
    }
}
/// uimain.StartGameUI: Moho calls it when a world session starts; it
/// creates the Lua WldUIProvider (gamemain.CreateWldUIProvider), which the
/// engine then drives (loading dialog, CreateGameInterface). The UI state is
/// the game's from then on, as Moho's UI_StartGameUI sets it.
inline void call_start_game_ui(lua_State* L) {
    set_ui_state(UIState::Game);
    push_uimain_function(L, "StartGameUI");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
    if (lua_pcall(L, 0, 0, 0) != 0) {
        spdlog::warn("StartGameUI error: {}", lua_tostring(L, -1));
        lua_pop(L, 1);
    }
}
inline void call_on_first_update(lua_State* L) { call_lua_global(L, "OnFirstUpdate"); }
/// uimain.OnApplicationResize(head, width, height): Moho's MAUI_OnApplicationResize (faf-re
/// 0x0083D9C0), which CUIManager::OnResize calls once a head's frame has its new size. Retail's
/// clears the selection ("resize can cause odd ui behavior in construction manager").
inline void call_on_application_resize(lua_State* L, int head, u32 width, u32 height) {
    push_uimain_function(L, "OnApplicationResize");
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        return;
    }
    lua_pushnumber(L, head);
    lua_pushnumber(L, width);
    lua_pushnumber(L, height);
    if (lua_pcall(L, 3, 0, 0) != 0) {
        spdlog::warn("OnApplicationResize error: {}", lua_tostring(L, -1));
        lua_pop(L, 1);
    }
}

/// Moho's FindMapScenario: a map's name is its /maps/<map>/<map>_scenario.lua;
/// one with a '/' or '\' in it is a path already, and stays as it is.
inline std::string find_map_scenario(const std::string& map) {
    if (map.empty() || map.find_first_of("/\\") != std::string::npos) return map;
    return "/maps/" + map + "/" + map + "_scenario.lua";
}

/// /hostgame's and /joingame's lobby (Moho's UI_StartHostLobbyUI and
/// UI_StartJoinLobbyUI): the lobby's UI state, then uimain's
/// StartHostLobbyUI(protocol, port, playerName, gameName, map) or
/// StartJoinLobbyUI(protocol, address, playerName). The caller runs SetupUI
/// first, as for the other entry points.
inline void call_start_host_lobby_ui(lua_State* L, const std::string& protocol, int port,
                                     const std::string& player, const std::string& game,
                                     const std::string& map) {
    set_ui_state(UIState::Lobby);
    push_uimain_function(L, "StartHostLobbyUI");
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        return;
    }
    lua_pushstring(L, protocol.c_str());
    lua_pushnumber(L, port);
    lua_pushstring(L, player.c_str());
    lua_pushstring(L, game.c_str());
    lua_pushstring(L, map.c_str());
    if (lua_pcall(L, 5, 0, 0) != 0) {
        spdlog::warn("Error running '/lua/ui/uimain.lua:StartHostLobbyUI': {}",
                     lua_tostring(L, -1));
        lua_pop(L, 1);
    }
}
inline void call_start_join_lobby_ui(lua_State* L, const std::string& protocol,
                                     const std::string& address, const std::string& player) {
    set_ui_state(UIState::Lobby);
    push_uimain_function(L, "StartJoinLobbyUI");
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        return;
    }
    lua_pushstring(L, protocol.c_str());
    lua_pushstring(L, address.c_str());
    lua_pushstring(L, player.c_str());
    if (lua_pcall(L, 3, 0, 0) != 0) {
        spdlog::warn("Error running '/lua/ui/uimain.lua:StartJoinLobbyUI': {}",
                     lua_tostring(L, -1));
        lua_pop(L, 1);
    }
}

/// Engine -> game UI callbacks. Moho calls them in UI modules:
inline constexpr const char* kGameMainModule = "/lua/ui/game/gamemain.lua";
inline constexpr const char* kUiMainModule = "/lua/ui/uimain.lua";


/// Push module[name] if `module` is already imported (retail import.lua's
/// __modules), else nil. Never imports: the engine calls into the game UI
/// only once it exists; importing gamemain from the front end would load
/// half the game UI.
inline void push_loaded_module_function(lua_State* L, const char* module,
                                        const char* name) {
    lua_pushstring(L, "__modules");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, module);
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, name);
            lua_rawget(L, -2);
            lua_remove(L, -2); // module
        }
        lua_remove(L, -2); // __modules
    }
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        lua_pushnil(L);
    }
}

/// Call an engine -> UI callback with the nargs arguments on top of the
/// stack (consumed): module[name] when the module is loaded, as Moho calls
/// it (a null module skips this), and also a global `name` when a script
/// defined one (the engine's own UI scripts and tests). Errors are logged,
/// reported to the smoke harness, and count as failures in test modes.
inline void call_ui_callback(lua_State* L, const char* module, const char* name,
                             int nargs) {
    const int base = lua_gettop(L) - nargs;
    for (int pass = 0; pass < 2; ++pass) {
        if (pass == 0) {
            if (!module) continue;
            push_loaded_module_function(L, module, name);
        } else {
            lua_pushstring(L, name);
            lua_rawget(L, LUA_GLOBALSINDEX);
        }
        if (!lua_isfunction(L, -1)) { lua_pop(L, 1); continue; }
        for (int i = 1; i <= nargs; ++i) lua_pushvalue(L, base + i);
        if (lua_pcall(L, nargs, 0, 0) != 0) {
            const char* raw = lua_tostring(L, -1);
            std::string err = fmt::format("{} error: {}", name,
                                          raw ? raw : "(unknown error)");
            spdlog::warn("{}", err);
            if (auto* harness = osc::lua::SmokeTestHarness::active_instance())
                harness->record(osc::lua::SmokeCategory::PcallError, err, name);
            if (osc::test_status::count_lua_failures())
                osc::test_status::record_failure("Lua UI callback error: " + err);
            lua_pop(L, 1);
        }
    }
    lua_settop(L, base);
}

inline bool call_imported_ui_callback(lua_State* L, const char* module, const char* name,
                                      int nargs) {
    const int base = lua_gettop(L) - nargs;
    push_imported_function(L, module, name);
    if (!lua_isfunction(L, -1)) {
        lua_settop(L, base);
        return false;
    }
    lua_insert(L, base + 1);
    if (lua_pcall(L, nargs, 0, 0) != 0) {
        const char* raw = lua_tostring(L, -1);
        spdlog::warn("Error running '{}:{}': {}", module, name, raw ? raw : "(unknown error)");
    }
    lua_settop(L, base);
    return true;
}

/// Moho's WSupComFrame::OnCloseWindow asks this instead of quitting.
inline bool call_show_escape_dialog(lua_State* L) {
    const int top = lua_gettop(L);
    push_uimain_function(L, "ShowEscapeDialog");
    if (!lua_isfunction(L, -1)) {
        lua_settop(L, top);
        return false;
    }
    lua_pushboolean(L, 1);
    if (lua_pcall(L, 1, 0, 0) != 0) {
        const char* raw = lua_tostring(L, -1);
        spdlog::warn("Error running '/lua/ui/uimain.lua:ShowEscapeDialog': {}",
                     raw ? raw : "(unknown error)");
    }
    lua_settop(L, top);
    return true;
}

inline void call_on_track_unit(lua_State* L, bool tracking) {
    lua_pushstring(L, "WorldCamera");
    lua_pushboolean(L, tracking ? 1 : 0);
    call_imported_ui_callback(L, "/lua/ui/game/tracking.lua", "OnTrackUnit", 2);
}

inline void call_on_command_graph_show(lua_State* L, bool show) {
    lua_pushboolean(L, show ? 1 : 0);
    call_imported_ui_callback(L, "/lua/ui/game/commandgraph.lua", "OnCommandGraphShow", 1);
}

inline void call_start_cursor_text(lua_State* L, f32 x, f32 y, const char* text, const char* color,
                                   f32 seconds, bool flash) {
    lua_pushnumber(L, x);
    lua_pushnumber(L, y);
    lua_pushstring(L, text);
    lua_pushstring(L, color);
    lua_pushnumber(L, seconds);
    lua_pushboolean(L, flash ? 1 : 0);
    call_imported_ui_callback(L, kUiMainModule, "StartCursorText", 6);
}

inline void call_stop_cursor_text(lua_State* L) {
    call_imported_ui_callback(L, kUiMainModule, "StopCursorText", 0);
}

/// The engine's own per-UI-frame heartbeat: a global OnBeat(dt) if a
/// script defined one. (Retail has none; its beat is call_game_beat.)
inline void call_on_beat(lua_State* L, f64 dt) {
    lua_pushnumber(L, dt);
    call_ui_callback(L, nullptr, "OnBeat", 1);
}

/// gamemain.IsNISMode(): a campaign's scripted cinematic (an NIS) runs. Moho's
/// camera drag doesn't pan then, and its formation drag ends (faf-re
/// CameraImpl::CameraPan, CFormation::UpdateOrientation). False without FA's
/// game interface (gamemain isn't loaded at the front end).
inline bool ui_nis_mode(lua_State* L) {
    lua_pushstring(L, kWorldUiActiveKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    const bool world_ui = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    if (!world_ui) return false;
    push_loaded_module_function(L, kGameMainModule, "IsNISMode");
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        return false;
    }
    if (lua_pcall(L, 0, 1, 0) != 0) {
        spdlog::warn("gamemain.IsNISMode error: {}", lua_tostring(L, -1));
        lua_pop(L, 1);
        return false;
    }
    const bool nis = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return nis;
}

/// gamemain.OnBeat(), once per sim beat while FA's game interface exists:
/// runs the game UI's beat functions (economy, score, avatars, objectives).
inline void call_game_beat(lua_State* L) {
    lua_pushstring(L, kWorldUiActiveKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    const bool world_ui = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    if (!world_ui) return;
    push_loaded_module_function(L, kGameMainModule, "OnBeat");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
    lua_pop(L, 1);
    call_ui_callback(L, kGameMainModule, "OnBeat", 0);
}

/// uimain.NoteGameOver: the session ended (score screen follows).
inline void call_note_game_over(lua_State* L) {
    call_ui_callback(L, kUiMainModule, "NoteGameOver", 0);
}

} // namespace osc::core
