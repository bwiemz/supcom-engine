#include "lua/mp_net_state.hpp"

#include "lua/session_clients.hpp"
#include "sim/lobby_net.hpp"
#include "sim/lockstep_session.hpp"
#include "sim/net_transport.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit_command.hpp"

extern "C" {
#include <lua.h>
}

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <string>
#include <vector>

namespace osc::lua {

void MpNetState::reset() {
    local_source = 0;
    all_sources.clear();
    seed = 0xC0FFEE1234567890ull;
    // The session holds a reference into the lobby's connections: it goes first
    session.reset();
    lobby_game = nullptr;
    lobby_transport.reset();
    source_armies.clear();
    army_sources.clear();
    clients.clear();
    transport_ready = false;
    resume_error.clear();
}

osc::i32 MpNetState::army_of(osc::u32 source) const {
    if (source_armies.empty()) return static_cast<osc::i32>(source);
    return source < source_armies.size() ? source_armies[source] : -1;
}

osc::i32 MpNetState::source_of_army(osc::i32 army) const {
    return army >= 0 && static_cast<size_t>(army) < army_sources.size() ? army_sources[army] : -1;
}

MpNetState& mp_net_state() {
    static MpNetState s;
    return s;
}

void mp_begin_lobby_game(std::unique_ptr<osc::sim::LobbyGameTransport> transport,
                         osc::u32 local_source, std::vector<osc::i32> armies,
                         std::vector<SessionClient> clients, osc::u64 seed,
                         std::vector<osc::i32> army_sources) {
    auto& s = mp_net_state();
    s.reset(); // any game set up before goes
    s.local_source = local_source;
    s.all_sources.clear();
    for (osc::u32 source = 0; source < armies.size(); ++source) s.all_sources.push_back(source);
    s.source_armies = std::move(armies);
    if (army_sources.empty()) {
        for (osc::u32 source = 0; source < s.source_armies.size(); ++source) {
            const osc::i32 army = s.source_armies[source];
            if (army < 0) continue;
            if (static_cast<size_t>(army) >= army_sources.size())
                army_sources.resize(static_cast<size_t>(army) + 1, -1);
            army_sources[static_cast<size_t>(army)] = static_cast<osc::i32>(source);
        }
    }
    s.army_sources = std::move(army_sources);
    s.seed = seed;
    s.clients = std::move(clients);
    s.lobby_game = transport.get();
    s.lobby_transport = std::move(transport);
    s.transport_ready = true;
    spdlog::info("[mp] a lobby's game: {} command sources, this player's {} (army {}), seed "
                 "{:#018x}",
                 s.all_sources.size(), local_source, s.local_army(), seed);
}

namespace {

/// Push the game's option `key` (ScenarioInfo.Options[key]), or nil.
void push_game_option(lua_State* L, const char* key) {
    lua_pushstring(L, "ScenarioInfo"); // raw: the sim's globals are strict
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "Options");
        lua_rawget(L, -2);
        lua_remove(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, key);
            lua_rawget(L, -2);
            lua_remove(L, -2);
            return;
        }
    }
    lua_pop(L, 1);
    lua_pushnil(L);
}

/// The game's Timeouts option (a string in the lobby's): -1 (unlimited)
/// without it.
osc::i32 game_timeouts(osc::sim::SimState& sim) {
    lua_State* L = sim.lua_state();
    if (!L) return -1;
    push_game_option(L, "Timeouts");
    osc::i32 out = -1;
    if (lua_isnumber(L, -1)) { // a number, or a string of one
        const double t = lua_tonumber(L, -1);
        out = t < 0 ? -1 : t > 1000 ? 1000 : static_cast<osc::i32>(t);
    }
    lua_pop(L, 1);
    return out;
}

/// The game's GameSpeed option, as Moho's LaunchGame reads it: 'fast' is
/// +4, 'adjustable' lets the players change it, anything else is 'normal'.
void set_game_speed(osc::sim::SimState& sim, osc::sim::LockstepSession& session) {
    lua_State* L = sim.lua_state();
    osc::i32 rate = 0;
    bool adjustable = false;
    if (L) {
        push_game_option(L, "GameSpeed");
        if (lua_type(L, -1) == LUA_TSTRING) {
            std::string name = lua_tostring(L, -1);
            for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (name == "fast") rate = 4;
            adjustable = name == "adjustable";
        }
        lua_pop(L, 1);
    }
    session.set_speed_option(rate, adjustable);
}

} // namespace

namespace {
MpSaveHandler& save_handler() {
    static MpSaveHandler handler;
    return handler;
}
} // namespace

void mp_set_save_handler(MpSaveHandler handler) {
    save_handler() = std::move(handler);
}

namespace {
// Host metadata: persisted with the Lua heap, never exposed as gameplay
// ArmySetup fields (main does not record player names in GameSetup).
constexpr const char* kSourceNames = "__osc_network_source_names";

void remember_players(osc::sim::SimState& sim, const std::vector<SessionClient>& clients) {
    lua_State* L = sim.lua_state();
    if (!L) return;
    lua_pushstring(L, kSourceNames);
    lua_newtable(L);
    for (size_t source = 0; source < clients.size(); ++source) {
        lua_pushstring(L, clients[source].name.c_str());
        lua_rawseti(L, -2, static_cast<int>(source + 1));
    }
    lua_rawset(L, LUA_REGISTRYINDEX);
}

std::string player_of(const osc::sim::SimState& sim, u32 source) {
    lua_State* L = sim.lua_state();
    if (!L) return {};
    const int top = lua_gettop(L);
    std::string name;
    lua_pushstring(L, kSourceNames);
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_istable(L, -1)) {
        lua_rawgeti(L, -1, static_cast<int>(source + 1));
        if (lua_type(L, -1) == LUA_TSTRING) name = lua_tostring(L, -1);
    }
    lua_settop(L, top);
    return name;
}

void end_at_next_beat(osc::sim::SimState& sim, u32 source) {
    osc::sim::ScheduledCommand end;
    end.exec_beat = sim.beat_count() + 1;
    end.source = osc::sim::kEngineSource;
    end.callback = osc::sim::SimCallbackEntry{};
    end.callback->func_name = osc::sim::kCommandSourceTerminatedCallback;
    end.callback->args["Source"] = static_cast<f64>(source);
    sim.command_scheduler().submit(std::move(end));
}
} // namespace

bool mp_attach_session(osc::sim::SimState& sim) {
    auto& s = mp_net_state();
    if (!s.transport_ready || !s.lobby_transport) return false;
    // Keep the saved source ids, so commands recorded after resuming still
    // replay under the original setup's authority. The transport carries
    // opaque messages; clients and their lobby UIDs can be reordered here.
    std::vector<u32> gone;
    if (sim.beat_count() > 0) {
        const auto refuse = [&](const std::string& why) {
            s.resume_error = "Cannot resume this network save: " + why;
            spdlog::error("{}", s.resume_error);
            return false;
        };
        const std::map<u32, i32>& saved = sim.source_armies();
        if (saved.empty()) {
            return refuse("the saved player mapping is missing");
        }
        std::vector<SessionClient> clients;
        for (u32 source = 0; source <= saved.rbegin()->first; ++source) {
            const std::string name = player_of(sim, source);
            if (name.empty()) {
                return refuse("a saved player has no name");
            }
            clients.push_back({SessionClient::kGone, name});
        }
        std::vector<i32> armies(clients.size(), -1);
        std::vector<bool> assigned(s.clients.size(), false);
        std::vector<u32> mapped(s.clients.size(), 0);
        std::vector<u32> observers;
        for (const auto& [source, army] : saved) {
            if (army < 0) {
                observers.push_back(source);
                continue;
            }
            size_t match = s.clients.size();
            for (size_t now = 0; now < s.clients.size(); ++now) {
                if (s.clients[now].name != clients[source].name) {
                    continue;
                }
                if (match != s.clients.size()) return refuse("player names must be unique");
                match = now;
            }
            if (match == s.clients.size()) {
                gone.push_back(source);
                continue;
            }
            if (assigned[match]) {
                return refuse("player names must be unique");
            }
            assigned[match] = true;
            mapped[match] = source;
            clients[source] = s.clients[match];
            armies[source] = army;
        }
        if (gone.size() + observers.size() == saved.size()) {
            return refuse("no saved player has returned");
        }
        auto observer = observers.begin();
        for (size_t now = 0; now < s.clients.size(); ++now) {
            if (assigned[now]) {
                continue;
            }
            if (s.army_of(static_cast<u32>(now)) >= 0) {
                return refuse("additional participants must join as observers");
            }
            if (observer == observers.end()) {
                return refuse("no more observers may join than the save had");
            }
            clients[*observer] = s.clients[now];
            mapped[now] = *observer++;
        }
        gone.insert(gone.end(), observer, observers.end());
        std::sort(gone.begin(), gone.end());
        s.local_source = mapped[s.local_source];
        for (u32& source : s.all_sources) source = mapped[source];
        std::sort(s.all_sources.begin(), s.all_sources.end());
        s.clients = std::move(clients);
        s.source_armies = std::move(armies);
        s.army_sources.assign(sim.army_count(), -1);
        for (u32 source = 0; source < s.source_armies.size(); ++source) {
            if (s.source_armies[source] >= 0) {
                s.army_sources[static_cast<size_t>(s.source_armies[source])] =
                    static_cast<i32>(source);
            }
        }
    }
    if (sim.beat_count() == 0) remember_players(sim, s.clients);
    for (u32 source = 0; source < s.clients.size(); ++source) {
        sim.set_command_source_name(source, s.clients[source].name);
    }
    // Each client's messages are its own source's (a resume may have reordered them)
    if (s.lobby_game) {
        std::map<u32, u32> sources;
        for (const u32 source : s.all_sources) {
            sources.emplace(s.clients[source].uid, source);
        }
        s.lobby_game->set_sources(std::move(sources));
    }
    s.session = std::make_unique<osc::sim::LockstepSession>(sim, *s.lobby_transport, s.local_source,
                                                            s.all_sources);
    for (const u32 source : gone) {
        end_at_next_beat(sim, source);
    }
    // Each source plays its army (the focus army it starts with). What it may
    // command the session gave each army as it began (its command sources,
    // numbered as the lobby numbers them): say so if they disagree.
    for (const osc::u32 source : s.all_sources) {
        const osc::i32 army = s.army_of(source);
        sim.set_source_army(source, army);
        if (army >= 0 && sim.command_sources_known() && !sim.army_has_command_source(army, source))
            spdlog::error("[mp] source {} plays army {}, which doesn't take its commands", source,
                          army);
    }
    // Each source's pause timeouts, as Moho's: a player the game's Timeouts
    // ('0', '3', '-1': unlimited), an observer none
    const osc::i32 timeouts = game_timeouts(sim);
    if (sim.beat_count() == 0) {
        for (const osc::u32 source : s.all_sources)
            sim.set_pause_timeouts(source, s.army_of(source) >= 0 ? timeouts : 0);
    } // a resume keeps the timeouts each player has left
    sim.set_source_army(s.local_source, s.local_army());
    auto* session = s.session.get();
    set_game_speed(sim, *session);
    // Route local human orders through the session (broadcast + schedule).
    sim.set_local_command_sink([session](const std::vector<osc::sim::EntityId>& ids,
                                         const osc::sim::UnitCommand& cmd,
                                         bool clear) { session->submit_local(ids, cmd, clear); });
    // And the UI's SimCallbacks, so every peer runs them in the same beat.
    sim.set_local_callback_sink([session](osc::sim::SimCallbackEntry cb) {
        session->submit_local_callback(std::move(cb));
    });
    // Every client seeds its sim from the host's shared seed so RNG matches;
    // a resumed game's random numbers are its save's.
    if (sim.tick_count() == 0 && sim.seed() != s.seed) {
        sim.set_seed(s.seed);
    }
    // Each player's copy of a save they all agreed to (OE-128)
    session->set_save_handler([&sim](const std::string& name) {
        if (save_handler()) save_handler()(sim, name);
    });
    spdlog::info("[mp] LockstepSession attached (local source {}, seed {:#018x})",
                 s.local_source, s.seed);
    return true;
}

void mp_disconnect_source(osc::u32 source) {
    auto& s = mp_net_state();
    if (s.lobby_game && source < s.clients.size()) s.lobby_game->disconnect(s.clients[source].uid);
}

std::vector<std::string> mp_eject_lost() {
    auto& s = mp_net_state();
    std::vector<std::string> names;
    if (!s.lobby_game || !s.session) {
        return names;
    }
    for (const osc::u32 uid : s.lobby_game->take_lost()) {
        for (osc::u32 source = 0; source < s.clients.size(); ++source) {
            if (s.clients[source].uid == uid && s.session->eject(source)) {
                names.push_back(s.clients[source].name);
            }
        }
    }
    return names;
}

void mp_teardown() {
    reset_session_chat(); // the game's chat not yet delivered goes with it
    mp_net_state().reset();
}

} // namespace osc::lua
