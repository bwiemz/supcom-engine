#include "lua/session_clients.hpp"

#include "core/game_state.hpp"
#include "core/localization.hpp"
#include "lua/lobby_wire.hpp"
#include "lua/mp_net_state.hpp"
#include "lua/net_lobby.hpp"
#include "sim/army_brain.hpp"
#include "sim/lobby_net.hpp"
#include "sim/lockstep_session.hpp"
#include "sim/lua_sim.hpp"
#include "sim/sim_state.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <spdlog/spdlog.h>

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace osc::lua {

namespace {

/// Moho's limit on a chat message, serialized.
constexpr size_t kMaxChatBytes = 1024;

constexpr const char* kLocalSpeedChanges = "__osc_local_speed_changes";

/// A chat message for the local client: who sent it, and its bytes.
struct Chat {
    std::string sender;
    std::vector<u8> bytes;
};

std::vector<Chat>& local_chat() {
    static std::vector<Chat> queue;
    return queue;
}

/// A single-player game's one client's name: its player's army's.
std::string single_player_name(lua_State* L) {
    lua_pushstring(L, "__osc_focus_army");
    lua_rawget(L, LUA_REGISTRYINDEX);
    const int focus = lua_isnumber(L, -1) ? static_cast<int>(lua_tonumber(L, -1)) : 0;
    lua_pop(L, 1);
    const sim::SimState* sim = sim::get_sim(L);
    const sim::ArmyBrain* brain =
        sim && focus >= 0 ? sim->army_at(static_cast<size_t>(focus)) : nullptr;
    return brain && !brain->nickname().empty() ? brain->nickname() : "Player";
}

/// The name of client `index` (0-based).
std::string client_name(lua_State* L, size_t index) {
    const auto& mp = mp_net_state();
    if (index < mp.clients.size()) return mp.clients[index].name;
    if (mp.active()) return "Player " + std::to_string(index + 1);
    return single_player_name(L);
}

bool is_local(size_t index) {
    const auto& mp = mp_net_state();
    return !session_is_multiplayer() || index == mp.local_source;
}

void set_number(lua_State* L, const char* key, double v) {
    lua_pushstring(L, key);
    lua_pushnumber(L, v);
    lua_rawset(L, -3);
}

void set_bool(lua_State* L, const char* key, bool v) {
    lua_pushstring(L, key);
    lua_pushboolean(L, v ? 1 : 0);
    lua_rawset(L, -3);
}

/// The 0-based clients `SessionSendChatMessage`'s selector at `idx` names
/// (1-based indices, one or a table): Lua errors as Moho's for others.
std::vector<size_t> chosen_clients(lua_State* L, int idx, size_t count) {
    std::vector<size_t> out;
    const auto add = [&](int value_idx) {
        if (!lua_isnumber(L, value_idx))
            luaL_error(L, "Invalid value for client-or-clients: must be an integer or a table of "
                          "integers");
        const double k = lua_tonumber(L, value_idx);
        if (!(k >= 1 && k <= static_cast<double>(count))) {
            // (shown clamped: casting a huge or NaN index to int is undefined)
            const int shown = !(k == k)  ? 0
                              : k > 1e9  ? 1000000000
                              : k < -1e9 ? -1000000000
                                         : static_cast<int>(k);
            luaL_error(L, "Invalid client index. Must be between 1 and %d inclusive, not %d.",
                       static_cast<int>(count), shown);
        }
        const auto index = static_cast<size_t>(k) - 1;
        if (std::find(out.begin(), out.end(), index) == out.end()) out.push_back(index);
    };
    if (lua_istable(L, idx)) {
        lua_pushnil(L);
        while (lua_next(L, idx) != 0) {
            add(lua_gettop(L));
            lua_pop(L, 1);
        }
    } else {
        add(idx);
    }
    return out;
}

} // namespace

bool session_is_multiplayer() {
    return mp_net_state().lobby_transport != nullptr;
}

size_t session_client_count(lua_State* L) {
    const auto& mp = mp_net_state();
    if (!mp.clients.empty()) return mp.clients.size();
    if (mp.active()) return mp.all_sources.size();
    return sim::get_sim(L) ? 1 : 0;
}

int push_session_clients(lua_State* L) {
    const size_t count = session_client_count(L);
    if (count == 0) {
        lua_pushnil(L);
        return 1;
    }
    const auto& mp = mp_net_state();
    const i64 now = net_lobby_clock_ms();
    lua_newtable(L);
    for (size_t i = 0; i < count; ++i) {
        const bool local = is_local(i);
        // A player over the lobby's connections: its peer, while it has one
        const sim::LobbyPeer* peer = nullptr;
        u32 uid = static_cast<u32>(i);
        if (i < mp.clients.size()) {
            uid = mp.clients[i].uid;
            if (!local && mp.lobby_game) peer = mp.lobby_game->net().peer(uid);
        }
        // Moho's connected is NoEjectionPending, its ejectedBy CollectEjecters
        const sim::LockstepSession* session = mp.session.get();
        const auto source = static_cast<u32>(i);
        const std::vector<u32> ejectors = session ? session->ejectors(source) : std::vector<u32>{};
        const bool dropped = session && session->has_dropped(source);
        const bool ejected_here =
            std::find(ejectors.begin(), ejectors.end(), mp.local_source) != ejectors.end();
        const bool connected =
            !dropped && !ejected_here &&
            (local ? !(session && session->ejected()) : peer || mp.clients.empty());
        lua_newtable(L);
        lua_pushstring(L, "name");
        lua_pushstring(L, client_name(L, i).c_str());
        lua_rawset(L, -3);
        lua_pushstring(L, "uid");
        lua_pushstring(L, std::to_string(uid).c_str());
        lua_rawset(L, -3);
        set_bool(L, "connected", connected);
        set_bool(L, "local", local);
        // ms since anything came (-1: nothing yet, or no connection: Moho
        // closes an ejected client's); the local client's 0
        const bool heard = connected && peer && peer->last_heard_ms >= 0;
        set_number(L, "ping", heard ? static_cast<double>(peer->ping_ms) : 0.0);
        set_number(L, "quiet",
                   local   ? 0.0
                   : heard ? static_cast<double>(now - peer->last_heard_ms)
                           : -1.0);
        // The greatest speed it can run the game at (a game alone: Moho's 50)
        set_number(L, "maxSP",
                   session ? session->max_speed(source) : sim::LockstepSession::kMaxSpeed);
        lua_pushstring(L, "authorizedCommandSources");
        lua_newtable(L);
        if (!dropped) {
            lua_pushnumber(L, static_cast<double>(i + 1));
            lua_rawseti(L, -2, 1);
        }
        lua_rawset(L, -3);
        lua_pushstring(L, "ejectedBy");
        lua_newtable(L);
        for (size_t k = 0; k < ejectors.size(); ++k) {
            lua_pushnumber(L, static_cast<double>(ejectors[k] + 1));
            lua_rawseti(L, -2, static_cast<int>(k + 1));
        }
        lua_rawset(L, -3);
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    return 1;
}

bool push_network_source_names(lua_State* L) {
    const auto& mp = mp_net_state();
    if (mp.clients.empty()) return false;
    lua_newtable(L);
    for (size_t i = 0; i < mp.clients.size(); ++i) {
        lua_pushstring(L, mp.clients[i].name.c_str());
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    return true;
}

void send_session_chat(lua_State* L) {
    const int args = lua_gettop(L);
    const size_t count = session_client_count(L);
    if (args < 1 || count == 0) return;
    const int msg = args >= 2 ? 2 : 1;
    std::vector<size_t> to;
    if (args < 2 || lua_isnil(L, 1)) {
        for (size_t i = 0; i < count; ++i) to.push_back(i);
    } else {
        to = chosen_clients(L, 1, count);
    }
    const std::vector<u8> bytes = encode_lobby_value(L, msg);
    if (bytes.size() > kMaxChatBytes) luaL_error(L, "Message too long.");
    const auto& mp = mp_net_state();
    for (const size_t i : to) {
        if (is_local(i)) {
            local_chat().push_back({client_name(L, i), bytes});
        } else if (i < mp.clients.size() && mp.lobby_game) {
            mp.lobby_game->send_data(mp.clients[i].uid, bytes);
        }
    }
}

void eject_session_client(lua_State* L) {
    const size_t count = session_client_count(L);
    const double k = luaL_checknumber(L, 1);
    if (!(k >= 1 && k <= static_cast<double>(count))) {
        const int shown = !(k == k)  ? 0
                          : k > 1e9  ? 1000000000
                          : k < -1e9 ? -1000000000
                                     : static_cast<int>(k);
        luaL_error(L, "Invalid client index %d, must be >= 1 and <= %d", shown,
                   static_cast<int>(count));
    }
    const auto index = static_cast<size_t>(k) - 1;
    if (is_local(index)) luaL_error(L, "Can't eject ourselves!");
    auto& mp = mp_net_state();
    if (mp.session) mp.session->eject(static_cast<u32>(index));
}

EjectByUid eject_session_uid(u32 uid) {
    auto& mp = mp_net_state();
    if (!mp.session) return EjectByUid::NoGame;
    for (size_t i = 0; i < mp.clients.size(); ++i) {
        if (mp.clients[i].uid != uid) continue;
        if (i == mp.local_source) return EjectByUid::Local;
        mp.session->eject(static_cast<u32>(i));
        return EjectByUid::Ejected;
    }
    return EjectByUid::NoSuchClient;
}

void pump_disconnect_dialog(lua_State* L) {
    if (!session_is_multiplayer()) return; // one local client: never shown
    const int top = lua_gettop(L);
    lua_pushstring(L, "__modules");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "/lua/ui/uimain.lua");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "UpdateDisconnectDialog");
            lua_gettable(L, -2);
            if (lua_isfunction(L, -1) && lua_pcall(L, 0, 0, 0) != 0)
                spdlog::warn("UpdateDisconnectDialog: {}", lua_tostring(L, -1));
        }
    }
    lua_settop(L, top);
}

void note_disconnected(lua_State* L, const std::vector<std::string>& names) {
    lua_pushstring(L, "__osc_loc_cache");
    lua_rawget(L, LUA_REGISTRYINDEX);
    const auto* loc = static_cast<const core::Localization*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    for (const std::string& name : names) {
        std::string line = loc ? loc->format("<LOC Engine0002>", {name}) : std::string{};
        if (line.empty() || line.rfind("<LOC", 0) == 0) {
            line = name + " disconnected.";
        }
        spdlog::info("{}", line);
    }
}

void call_on_user_pause(lua_State* L, bool pause) {
    lua_pushboolean(L, pause ? 1 : 0);
    core::call_ui_callback(L, core::kGameMainModule, "OnUserPause", 1);
}

namespace {

/// A single-player game's sim, which takes its pause as a command; a replay
/// pauses the client instead.
sim::SimState* commanded_sim(lua_State* L) {
    sim::SimState* sim = sim::get_sim(L);
    return sim && !sim->playback() ? sim : nullptr;
}

u32 submit_engine_callback(sim::SimState& sim, const char* name) {
    sim::SimCallbackEntry callback;
    callback.func_name = name;
    return sim.schedule_callback(0, std::move(callback));
}

/// Moho's CWldSession::mRequestingPause: SessionIsPaused answers this
/// player's last pause or resume until the beat its command runs in.
struct PauseRequest {
    u32 game = 0;
    u32 beat = 0;
    bool paused = false;
};

PauseRequest& pause_request() {
    static PauseRequest request;
    return request;
}

std::optional<u32> send_pause_command(lua_State* L, const char* name,
                                      u32 (sim::LockstepSession::*send)()) {
    if (session_is_multiplayer()) {
        auto* session = mp_net_state().session.get();
        return session ? (session->*send)() : 0;
    }
    if (sim::SimState* sim = commanded_sim(L)) {
        return submit_engine_callback(*sim, name);
    }
    return std::nullopt;
}

bool ask_pause(lua_State* L, bool pause) {
    const auto beat =
        pause ? send_pause_command(L, sim::kRequestPauseCallback,
                                   &sim::LockstepSession::request_pause)
              : send_pause_command(L, sim::kResumeCallback, &sim::LockstepSession::request_resume);
    if (!beat) {
        return false;
    }
    pause_request() = {sim::SimState::sim_generation(), *beat, pause};
    call_on_user_pause(L, pause);
    return true;
}

} // namespace

bool session_request_pause(lua_State* L) {
    return ask_pause(L, true);
}

bool session_resume(lua_State* L) {
    return ask_pause(L, false);
}

bool session_single_step(lua_State* L) {
    return send_pause_command(L, sim::kSingleStepCallback,
                              &sim::LockstepSession::request_single_step)
        .has_value();
}

bool session_is_paused(lua_State* L, bool& paused) {
    const sim::SimState* sim = session_is_multiplayer() ? sim::get_sim(L) : commanded_sim(L);
    if (!session_is_multiplayer() && !sim) {
        return false;
    }
    const PauseRequest& asked = pause_request();
    if (sim && asked.game == sim::SimState::sim_generation() && sim->beat_count() < asked.beat) {
        paused = asked.paused;
    } else {
        paused = sim && sim->paused();
    }
    return true;
}

bool session_request_speed(i32 rate) {
    if (!session_is_multiplayer()) return false;
    // A player may, an observer in a game with human players may not
    // (Moho's WLD_CanAdjustSimRate). When no client controls an army (an
    // all-AI match watched by observers), let observers adjust speed; the
    // lockstep still takes it only if the lobby made the speed adjustable.
    const auto& mp = mp_net_state();
    if (!mp.session) return true;
    const bool any_human_player = std::any_of(mp.source_armies.begin(), mp.source_armies.end(),
                                              [](i32 army) { return army >= 0; });
    if (mp.local_army() >= 0 || !any_human_player) mp.session->request_speed(rate);
    return true;
}

bool session_speed(i32& rate) {
    if (!session_is_multiplayer()) return false;
    const auto& mp = mp_net_state();
    rate = mp.session ? mp.session->speed() : 0;
    return true;
}

bool session_pace(i32& rate) {
    if (!session_is_multiplayer()) return false;
    const auto& mp = mp_net_state();
    rate = mp.session ? mp.session->pace() : 0;
    return true;
}

void note_local_speed_change(lua_State* L, i32 rate) {
    lua_pushstring(L, kLocalSpeedChanges);
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushstring(L, kLocalSpeedChanges);
        lua_pushvalue(L, -2);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }
    int next = 1;
    for (lua_rawgeti(L, -1, next); !lua_isnil(L, -1); lua_rawgeti(L, -1, next)) {
        lua_pop(L, 1);
        ++next;
    }
    lua_pop(L, 1);
    lua_pushnumber(L, static_cast<double>(rate));
    lua_rawseti(L, -2, next);
    lua_pop(L, 1);
}

void pump_speed_changes(lua_State* L) {
    lua_pushstring(L, kLocalSpeedChanges);
    lua_rawget(L, LUA_REGISTRYINDEX);
    std::vector<double> rates;
    if (lua_istable(L, -1)) {
        for (int i = 1;; ++i) {
            lua_rawgeti(L, -1, i);
            if (!lua_isnumber(L, -1)) {
                lua_pop(L, 1);
                break;
            }
            rates.push_back(lua_tonumber(L, -1));
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);
    lua_pushstring(L, kLocalSpeedChanges);
    lua_pushnil(L);
    lua_rawset(L, LUA_REGISTRYINDEX);
    for (const double rate : rates) {
        lua_pushnumber(L, 1);
        lua_pushnumber(L, rate);
        core::call_ui_callback(L, core::kUiMainModule, "NoteGameSpeedChanged", 2);
    }
    auto* session = mp_net_state().session.get();
    if (!session_is_multiplayer() || !session) return;
    for (const sim::LockstepSession::SpeedChange& change : session->take_speed_changes()) {
        lua_pushnumber(L, static_cast<double>(change.source + 1)); // its client
        lua_pushnumber(L, static_cast<double>(change.rate));
        core::call_ui_callback(L, core::kUiMainModule, "NoteGameSpeedChanged", 2);
    }
}

void show_desyncs(lua_State* L, u32 beat, const std::vector<u32>& sources) {
    lua_pushnumber(L, static_cast<double>(beat));
    lua_newtable(L);
    for (size_t i = 0; i < sources.size(); ++i) {
        lua_pushnumber(L, static_cast<double>(i + 1));
        lua_pushstring(L, client_name(L, sources[i]).c_str());
        lua_settable(L, -3);
    }
    core::call_ui_callback(L, core::kUiMainModule, "ShowDesyncDialog", 2);
}

void pump_desyncs(lua_State* L) {
    auto* session = mp_net_state().session.get();
    if (!session_is_multiplayer() || !session) {
        return;
    }
    std::vector<u32> sources;
    for (const sim::LockstepSession::Desync& desync : session->take_desyncs()) {
        sources.push_back(desync.source);
    }
    if (sources.empty()) {
        return;
    }
    const sim::SimState* sim = sim::get_sim(L);
    show_desyncs(L, sim ? sim->beat_count() : 0, sources);
}

void pump_pause_state(lua_State* L) {
    // What the UI was last told, for the game it was told of: known by the
    // sim's generation (each new game's sim has its own), not its address,
    // which the next game's may reuse
    static u32 game = 0;
    static bool shown = false;
    static u32 shown_serial = 0;
    const sim::SimState* sim = session_is_multiplayer() ? sim::get_sim(L) : commanded_sim(L);
    if (!sim) {
        return;
    }
    if (game != sim::SimState::sim_generation()) {
        game = sim::SimState::sim_generation();
        shown = false;
        shown_serial = 0;
    }
    const bool paused = sim->paused();
    // Resumed, or resumed and paused again since the last frame
    if (shown && (!paused || sim->pause_serial() != shown_serial)) {
        shown = false;
        core::call_ui_callback(L, core::kGameMainModule, "OnResume", 0);
    }
    if (paused && !shown) {
        shown = true;
        shown_serial = sim->pause_serial();
        const i32 by = sim->paused_by();
        lua_pushnumber(L, static_cast<double>(by + 1));
        lua_pushnumber(L, static_cast<double>(sim->pause_timeouts(static_cast<u32>(by))));
        core::call_ui_callback(L, core::kGameMainModule, "OnPause", 2);
    }
}

void reset_session_chat() {
    local_chat().clear();
}

void pump_session_chat(lua_State* L) {
    // gamemain.lua's ReceiveChat, once the game's interface has loaded it
    const int top = lua_gettop(L);
    lua_pushstring(L, "__modules");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "/lua/ui/game/gamemain.lua");
        lua_rawget(L, -2);
    }
    if (!lua_istable(L, -1)) {
        lua_settop(L, top);
        return;
    }
    const int gamemain = lua_gettop(L);

    std::vector<Chat> arrived;
    std::swap(arrived, local_chat());
    auto& mp = mp_net_state();
    if (mp.lobby_game) {
        for (sim::LobbyEvent& e : mp.lobby_game->take_data()) {
            // Its client's name, as Moho's sender is
            const auto client =
                std::find_if(mp.clients.begin(), mp.clients.end(),
                             [&](const SessionClient& c) { return c.uid == e.uid; });
            arrived.push_back(
                {client != mp.clients.end() ? client->name : e.name, std::move(e.payload)});
        }
    }
    for (const Chat& chat : arrived) {
        if (chat.bytes.size() > kMaxChatBytes) {
            spdlog::warn("chat from {}: oversized ({} bytes, limit {}) — dropped", chat.sender,
                         chat.bytes.size(), kMaxChatBytes);
            continue;
        }
        lua_pushstring(L, "ReceiveChat");
        lua_gettable(L, gamemain);
        if (!lua_isfunction(L, -1)) {
            lua_settop(L, top);
            return;
        }
        lua_pushstring(L, chat.sender.c_str());
        if (!push_lobby_value(L, chat.bytes)) {
            spdlog::warn("chat from {}: not a message", chat.sender);
            lua_pop(L, 3);
            continue;
        }
        if (lua_pcall(L, 2, 0, 0) != 0) {
            spdlog::warn("ReceiveChat: {}", lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    }
    lua_settop(L, top);
}

} // namespace osc::lua
