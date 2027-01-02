#include "app/lan_game_test.hpp"

#include "app/self_destruct_flow_test.hpp"
#include "core/test_status.hpp"
#include "lua/lua_state.hpp"
#include "lua/mp_net_state.hpp"
#include "lua/net_lobby.hpp"
#include "lua/special_files.hpp"
#include "sim/army_brain.hpp"
#include "sim/command_scheduler.hpp"
#include "sim/lockstep_session.hpp"
#include "sim/saved_game.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_state.hpp"
#include "sim/socket_platform.hpp"
#include "sim/unit.hpp"

extern "C" {
#include <lua.h>
}

#include <fmt/format.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <variant>

namespace osc::app {

namespace {

using Clock = std::chrono::steady_clock;

/// How long the flow may take in all before it counts as stuck.
constexpr auto kMaxTime = std::chrono::seconds(480);
/// Beats of the host's pause the joiner lets go by before resuming it.
constexpr u32 kResumeAfterBeats = 10;
/// How long the joiner waits for its host to listen, and how often it looks.
constexpr auto kMaxHostWait = std::chrono::seconds(300);
constexpr auto kHostLookInterval = std::chrono::milliseconds(500);
/// Between presses of Launch, while no countdown runs.
constexpr auto kPressInterval = std::chrono::seconds(5);
/// How long after the check a side waits for its next tick up to kEndTick.
constexpr auto kStallTime = std::chrono::seconds(60);
/// Retail's dialog shows a client quiet for 5 s and enables Eject 15 s later.
constexpr auto kEjectWait = std::chrono::seconds(20);

/// __osc_upvalue(fn, name): the upvalue `name` of the Lua function `fn`,
/// or nil. The flow reads lobby.lua's own state (its gameInfo, GUI,
/// launchThread), which the file keeps in locals.
int l_upvalue(lua_State* L) {
    if (!lua_isfunction(L, 1) || lua_type(L, 2) != LUA_TSTRING) {
        lua_pushnil(L);
        return 1;
    }
    const std::string want = lua_tostring(L, 2);
    for (int n = 1;; ++n) {
        const char* name = lua_getupvalue(L, 1, n);
        if (!name) break;
        if (want == name) return 1;
        lua_pop(L, 1);
    }
    lua_pushnil(L);
    return 1;
}

/// A number global of `L` (0 if none).
double number_global(lua_State* L, const char* name) {
    lua_pushstring(L, name);
    lua_rawget(L, LUA_GLOBALSINDEX);
    const double v = lua_type(L, -1) == LUA_TNUMBER ? lua_tonumber(L, -1) : 0.0;
    lua_pop(L, 1);
    return v;
}

/// Whether the host's lobby is up on `port`: retail's LAN lobby is over UDP
/// (M220c), and the host's socket holds the port, so binding it fails.
bool listening(u16 port) {
    namespace net = sim::net;
    net::startup();
    const net::socket_t s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == net::kInvalidSocket) return false;
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_ANY);
    at.sin_port = htons(port);
    const bool taken = bind(s, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) != 0;
    net::close_socket(s);
    return taken;
}

/// This player's slot readied; the humans and how many are ready counted,
/// and whether retail's launch countdown runs. (Spawn and factions stay
/// retail's defaults, random.)
constexpr const char* kLobbyStep = R"(
    local lobby = import('/lua/ui/lobby/lobby.lua')
    local info = __osc_upvalue(lobby.IsLocallyOwned, 'gameInfo')
    local me = __osc_upvalue(lobby.IsLocallyOwned, 'localPlayerID')
    __osc_lan_humans, __osc_lan_ready, __osc_lan_counting = 0, 0, 0
    if not info or not me then return end
    for slot, p in info.PlayerOptions do
        if p.Human then
            __osc_lan_humans = __osc_lan_humans + 1
            if p.Ready then __osc_lan_ready = __osc_lan_ready + 1 end
            if p.OwnerID == me and not p.Ready then lobby.SetPlayerOption(slot, 'Ready', true) end
        end
    end
    if __osc_upvalue(lobby.CancelLaunch, 'launchThread') then __osc_lan_counting = 1 end
)";

/// The host's Launch button, pressed.
constexpr const char* kPressLaunch = R"(
    local gui = __osc_upvalue(import('/lua/ui/lobby/lobby.lua').CreateUI, 'GUI')
    gui.launchGameButton.OnClick(gui.launchGameButton)
)";

/// Whether `source`'s part of the game ended by `beat`: a dropped source ends
/// in the beat after its last frame (Moho's CommandSourceTerminated).
bool source_ended_by(const sim::SimState& sim, u32 source, u32 beat) {
    for (const sim::ScheduledCommand& c : sim.recorded_replay().commands) {
        if (c.exec_beat > beat || c.source != sim::kEngineSource || !c.callback ||
            c.callback->func_name != sim::kCommandSourceTerminatedCallback) {
            continue;
        }
        const auto named = c.callback->args.find("Source");
        if (named == c.callback->args.end()) {
            continue;
        }
        const f64* ended = std::get_if<f64>(&named->second);
        if (ended && *ended == static_cast<f64>(source)) {
            return true;
        }
    }
    return false;
}

u32 joiner_source_of(const lua::MpNetState& mp) {
    const auto joiner = std::find_if(mp.clients.begin(), mp.clients.end(),
                                     [](const lua::SessionClient& c) { return c.uid == 1; });
    return static_cast<u32>(joiner - mp.clients.begin());
}

} // namespace

LanGameTest::LanGameTest(bool host, std::string address, u16 port, u32 quit_at,
                         u32 self_destruct_at)
    : host_(host), address_(std::move(address)), port_(port), quit_at_(quit_at),
      self_destruct_at_(self_destruct_at) {}

bool LanGameTest::start(lua::LuaState& ui) {
    spdlog::info("=== LAN game test ({}): retail's lobby to a game on port {} ===",
                 host_ ? "host" : "joiner", port_);
    started_at_ = Clock::now();
    // Nothing on the LAN finds this game, nor another run's
    lua::set_lan_discovery("127.0.0.1", 0);
    lua_State* L = ui.raw();
    lua_pushstring(L, "__osc_upvalue");
    lua_pushcfunction(L, l_upvalue);
    lua_rawset(L, LUA_GLOBALSINDEX);
    if (!host_) return true; // it joins once the host listens
    auto r = ui.do_string(fmt::format(R"(
        local lobby = import('/lua/ui/lobby/lobby.lua')
        lobby.CreateLobby('UDP', {}, 'LanHost', nil, nil, GetFrame(0), function() end)
        lobby.HostGame('LAN Game Test', '/maps/SCMP_009/SCMP_009_scenario.lua', false)
    )",
                                      port_));
    if (!r) {
        fail("hosting: " + r.error().message);
        return false;
    }
    return true;
}

void LanGameTest::frame(lua::LuaState& ui, const sim::SimState* sim) {
    if (done_) return;
    ++frames_;
    if (Clock::now() - started_at_ > kMaxTime) {
        const auto waited = std::chrono::round<std::chrono::seconds>(Clock::now() - started_at_);
        fail(fmt::format("stuck after {} s ({}, tick {})", waited.count(),
                         sim ? "in the game" : "in the lobby", sim ? sim->tick_count() : 0));
        done_ = true;
        return;
    }
    if (!sim) {
        lobby_frame(ui);
        return;
    }
    // (the beats this frame ran past kEndTick were ticks)
    if (!end_beat_ && sim->tick_count() >= kEndTick)
        end_beat_ = sim->beat_count() - (sim->tick_count() - kEndTick);
    if (!first_tick_) {
        first_tick_ = sim->tick_count();
        if (host_ && !resume_.empty()) {
            check_no_saved_sync(ui);
        }
    }
    if (!listening_ && sim->tick_count() >= 1) listen_for_chat(ui);
    if (!host_ && self_destruct_at_ > 0 && !self_destructed_ && !self_destruct_failed_ &&
        sim->tick_count() >= self_destruct_at_) {
        std::string why;
        self_destructed_ = self_destruct_commander(ui, *sim, lua::mp_net_state().local_army(), why);
        self_destruct_failed_ = !self_destructed_;
        if (self_destruct_failed_) fail(why);
        else
            spdlog::info("[lan-game] the joiner's commander {} self-destructs at tick {}",
                         self_destructed_, sim->tick_count());
    }
    if (!save_as_.empty() && !grouped_ && sim->tick_count() + 10 >= kSaveTick) {
        grouped_ = true;
        if (auto g = ui.do_string(R"(
                local commander = GetArmyAvatars()[1]
                import('/lua/ui/game/selection.lua').AddSelectionSet('1', {commander})
                __osc_lan_group = commander:GetEntityId()
            )");
            !g) {
            fail("grouping: " + g.error().message);
        }
    }
    // --lan-game-save: the host saves the game, as the in-game save does
    if (host_ && !save_as_.empty() && !save_sent_ && sim->tick_count() >= kSaveTick && !pinged_) {
        // (a SimCallback reaches the lockstep a frame after it is made, the save at once)
        pinged_ = true;
        if (auto p = ui.do_string(R"(
                SimCallback({Func = 'SpawnPing', Args = table.merged(
                    {Owner = GetFocusArmy() - 1, Type = 'alert', Location = {256, 30, 256}},
                    import('/lua/ui/game/ping.lua').PingTypes.alert)})
            )");
            !p) {
            fail("pinging: " + p.error().message);
        }
    } else if (host_ && !save_as_.empty() && !save_sent_ && pinged_) {
        save_sent_ = true;
        lua_pushstring(ui.raw(), "__osc_lan_save");
        lua_pushstring(ui.raw(), save_as_.c_str());
        lua_rawset(ui.raw(), LUA_GLOBALSINDEX);
        spdlog::info("[lan-game] the host saves the game as '{}' at tick {}", save_as_,
                     sim->tick_count());
        if (auto s = ui.do_string(R"(
                InternalSaveGame(GetSpecialFilePath('test', __osc_lan_save, 'SaveGame'),
                                 __osc_lan_save, function(worked, err)
                    assert(worked, 'InternalSaveGame: ' .. tostring(err))
                end)
            )");
            !s)
            fail("saving: " + s.error().message);
    }
    // --lan-game-quit-at: the joiner's process ends here, with no goodbye
    const bool resumed = saw_pause_ && number_global(ui.raw(), "__osc_lan_resumed") >= 1;
    if (!host_ && quit_at_ > 0 && checked_at_ && resumed && sim->tick_count() >= quit_at_) {
        spdlog::info("[lan-game] the joiner leaves at tick {}", sim->tick_count());
        check_chat(ui);
        check_pause(ui);
        check_speed(ui);
        left_ = true;
        finish(sim);
        spdlog::default_logger()->flush();
        std::fflush(nullptr);
        std::_Exit(test_status::failure_count() == 0 ? 0 : 1);
    }
    if (host_ && quit_at_ > 0 && checked_at_ && disconnect_dialog_open(ui)) {
        dialog_seen_ = true;
        if (!eject_pressed_at_ && press_enabled_eject(ui)) {
            spdlog::info("[lan-game] the host ejects the joiner at tick {}", sim->tick_count());
            eject_pressed_at_ = frames_;
        }
    }
    if (checked_at_ && plays_session_checks()) pause_frame(ui, *sim);
    if (!checked_at_ && sim->tick_count() >= kCheckTick) {
        check(ui, *sim);
        checked_at_ = frames_;
    }
    if (const u32 tick = std::min(sim->tick_count(), kEndTick); tick != last_tick_) {
        last_tick_ = tick;
        last_tick_at_ = Clock::now();
    }
    const bool alone = !host_ || quit_at_ == 0 || joiner_defeated(*sim);
    const auto stall = host_ && quit_at_ > 0 ? kStallTime + kEjectWait : kStallTime;
    const bool over = checked_at_ && ((alone && sim->tick_count() >= kEndTick) ||
                                      Clock::now() - last_tick_at_ > stall);
    if (over && !over_at_) over_at_ = frames_;
    // A frame or two more, so the frame's pumps (the disconnect dialog's
    // update) see what the lockstep did this frame
    if (over && frames_ >= *over_at_ + 2) {
        // Both play to the end together: the lockstep lets neither stop
        // short (a player who paused alone would stall the other)
        if (sim->tick_count() < kEndTick)
            fail(fmt::format("stalled at tick {}, short of {}", sim->tick_count(), kEndTick));
        if (self_destructed_) {
            const auto* acu = sim->entity_registry().find(self_destructed_);
            if (acu && !acu->destroyed() && !static_cast<const sim::Unit*>(acu)->is_dying())
                fail("the joiner's commander never died");
            // Defeated, it observes (retail's DoGameResult; the game allows
            // observers)
            if (auto r = ui.do_string("__osc_lan_focus = GetFocusArmy()"); !r)
                fail("GetFocusArmy: " + r.error().message);
            else if (number_global(ui.raw(), "__osc_lan_focus") != -1)
                fail(fmt::format("the defeated joiner's focus army is {}, not -1 (observing)",
                                 number_global(ui.raw(), "__osc_lan_focus")));
        }
        // No one dropped before the end; or, the joiner having left, it
        // alone: its army defeated, and retail's disconnect dialog shown and
        // closed
        const auto& mp = lua::mp_net_state();
        const u32 joiner_source = joiner_source_of(mp);
        for (const u32 source : mp.all_sources) {
            const bool left = quit_at_ > 0 && source == joiner_source;
            const bool dropped = mp.session && mp.session->has_dropped(source) &&
                                 (left || !end_beat_ || source_ended_by(*sim, source, *end_beat_));
            if (dropped != left)
                fail(dropped ? fmt::format("the lockstep dropped source {}", source)
                             : fmt::format("source {}, which left, wasn't dropped", source));
        }
        if (host_ && quit_at_ > 0) {
            if (!joiner_defeated(*sim)) {
                fail(
                    fmt::format("the joiner's army {} wasn't defeated", mp.army_of(joiner_source)));
            }
            if (!dialog_seen_) {
                fail("retail's disconnect dialog never opened");
            } else if (!eject_pressed_at_) {
                fail("retail's disconnect dialog never offered its Eject");
            }
            if (disconnect_dialog_open(ui)) fail("retail's disconnect dialog stayed open");
        }
        if (plays_session_checks()) {
            check_chat(ui);
            check_pause(ui);
            check_speed(ui);
        }
        check_save(ui, *sim);
        done_ = true;
    }
}

void LanGameTest::check_save(lua::LuaState& ui, const sim::SimState& sim) {
    // Where the game arrived, for the two runs to compare
    const auto& replay = sim.recorded_replay();
    if (end_beat_ && *end_beat_ >= replay.checksum_from &&
        *end_beat_ - replay.checksum_from < replay.checksums.size())
        spdlog::info("[lan-game] checksum at tick {}: {:08x}", kEndTick,
                     replay.checksums[*end_beat_ - replay.checksum_from]);
    else fail(fmt::format("no checksum recorded for tick {}", kEndTick));
    // Each side's own copy of the host's save
    if (!save_as_.empty()) {
        const auto path = lua::network_save_path(ui.raw(), save_as_);
        sim::SavedGame save;
        if (lua::read_saved_game(path, save) != sim::SaveLoadError::None)
            fail("no copy of the saved game here: " + path.string());
        else spdlog::info("[lan-game] this side's copy of '{}': tick {}", save_as_, save.beat);
        lua_State* L = ui.raw();
        lua_pushstring(L, "__osc_lan_group");
        lua_rawget(L, LUA_GLOBALSINDEX);
        const std::string commander = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
        lua_pop(L, 1);
        const auto& sets = save.selection_sets;
        if (sets.size() != 1 || std::to_string(sets[0].first.moho()) != commander ||
            sets[0].second != "1") {
            fail(fmt::format("this side's copy holds {} selection-set names, not its commander {} "
                             "in group 1",
                             sets.size(), commander));
        }
    }
    if (!resume_.empty()) {
        if (auto r = ui.do_string(R"(
                local group = import('/lua/ui/game/selection.lua').selectionSets['1']
                local commander = GetArmyAvatars()[1]
                assert(group and table.getn(group) == 1 and
                       group[1]:GetEntityId() == commander:GetEntityId(),
                       'group 1 is not this side\'s commander')
            )");
            !r) {
            fail("the resumed game's groups: " + r.error().message);
        }
    }
    // The resumed game took up where the save was, not at its start
    if (!resume_.empty() && (!first_tick_ || *first_tick_ < kSaveTick))
        fail(fmt::format("the resumed game began at tick {}", first_tick_ ? *first_tick_ : 0));
}

void LanGameTest::check_no_saved_sync(lua::LuaState& ui) {
    auto r = ui.do_string(R"(
        __osc_lan_saved_sync = 0
        for _, sync in {Sync, PreviousSync} do
            if type(sync) == 'table' and sync.Ping then __osc_lan_saved_sync = 1 end
        end
    )");
    if (!r) {
        fail("reading the interface's Sync: " + r.error().message);
    } else if (number_global(ui.raw(), "__osc_lan_saved_sync") != 0) {
        fail("the resumed game's interface was given the saved game's last Sync (the host's ping)");
    }
}

void LanGameTest::check_pause(lua::LuaState& ui) {
    lua_State* L = ui.raw();
    lua_pushstring(L, "__osc_lan_paused");
    lua_rawget(L, LUA_GLOBALSINDEX);
    const std::string heard = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    // The host's source (its client's place, by slot) with 2 of the lobby's
    // 3 timeouts left
    const std::string want = fmt::format("{}/2", number_global(L, "__osc_lan_host_source"));
    if (!saw_pause_) fail("the host's pause never held here");
    if (heard != want)
        fail(fmt::format("OnPause heard '{}', not '{}'", heard.empty() ? "nothing" : heard, want));
    if (const auto pauses = number_global(L, "__osc_lan_pauses"); pauses != 1) {
        fail(fmt::format("OnPause came {} times for one pause", pauses));
    }
    if (const auto resumes = number_global(L, "__osc_lan_resumed"); resumes != 1) {
        fail(resumes < 1 ? std::string("OnResume never came")
                         : fmt::format("OnResume came {} times for one resume", resumes));
    }
}

void LanGameTest::check_speed(lua::LuaState& ui) {
    lua_State* L = ui.raw();
    lua_pushstring(L, "__osc_lan_speed");
    lua_rawget(L, LUA_GLOBALSINDEX);
    const std::string heard = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    // The joiner's client (its source's place, by slot) asked for +2
    const auto& mp = lua::mp_net_state();
    const auto joiner = std::find_if(mp.clients.begin(), mp.clients.end(),
                                     [](const lua::SessionClient& c) { return c.uid == 1; });
    const std::string want = fmt::format("{}:2", joiner - mp.clients.begin() + 1);
    if (heard != want)
        fail(fmt::format("NoteGameSpeedChanged heard '{}', not '{}'",
                         heard.empty() ? "nothing" : heard, want));
    auto r = ui.do_string("__osc_lan_game_speed = GetGameSpeed()");
    if (!r || number_global(L, "__osc_lan_game_speed") != 2)
        fail(fmt::format("the game's speed is {}, not +2",
                         number_global(L, "__osc_lan_game_speed")));
}

void LanGameTest::pause_frame(lua::LuaState& ui, const sim::SimState& sim) {
    // The host paused at the check: while it holds, no tick runs here; the
    // joiner resumes it after a while (any player may)
    if (!sim.paused()) {
        paused_tick_.reset();
        return;
    }
    if (!paused_tick_) {
        paused_tick_ = sim.tick_count();
        paused_beat_ = sim.beat_count();
        saw_pause_ = true;
    } else if (sim.tick_count() != *paused_tick_) {
        fail(fmt::format("ticked from {} to {} while paused", *paused_tick_, sim.tick_count()));
    }
    if (!host_ && !resume_sent_ && sim.beat_count() - paused_beat_ >= kResumeAfterBeats) {
        resume_sent_ = true;
        if (auto s = ui.do_string("SessionResume() SetGameSpeed(2)"); !s)
            fail("resuming: " + s.error().message);
    }
}

bool LanGameTest::joiner_defeated(const sim::SimState& sim) {
    const auto& mp = lua::mp_net_state();
    const i32 army = mp.army_of(joiner_source_of(mp));
    const sim::ArmyBrain* gone = army >= 0 ? sim.army_at(static_cast<size_t>(army)) : nullptr;
    return gone && gone->is_defeated();
}

bool LanGameTest::disconnect_dialog_open(lua::LuaState& ui) {
    auto r = ui.do_string(R"(
        local module = __modules and __modules['/lua/ui/dialogs/disconnect.lua']
        __osc_lan_dialog = module and __osc_upvalue(module.Update, 'parent') and 1 or 0
    )");
    return r && number_global(ui.raw(), "__osc_lan_dialog") != 0;
}

bool LanGameTest::press_enabled_eject(lua::LuaState& ui) {
    auto r = ui.do_string(R"(
        local module = __modules['/lua/ui/dialogs/disconnect.lua']
        local parent = __osc_upvalue(module.Update, 'parent')
        __osc_lan_ejected = 0
        for _, slot in __osc_upvalue(parent.Update, 'slots') or {} do
            if not slot.eject:IsHidden() and not slot.eject:IsDisabled() then
                slot.eject.OnClick(slot.eject)
                __osc_lan_ejected = 1
            end
        end
    )");
    if (!r) {
        fail("pressing Eject: " + r.error().message);
        return false;
    }
    return number_global(ui.raw(), "__osc_lan_ejected") != 0;
}

void LanGameTest::listen_for_chat(lua::LuaState& ui) {
    listening_ = true;
    // The game's UI state is a fresh one: the upvalue reader again
    lua_State* L = ui.raw();
    lua_pushstring(L, "__osc_upvalue");
    lua_pushcfunction(L, l_upvalue);
    lua_rawset(L, LUA_GLOBALSINDEX);
    // The chat, and what the UI hears of pauses (M218f)
    auto r = ui.do_string(R"(
        local gamemain = import('/lua/ui/game/gamemain.lua')
        gamemain.RegisterChatFunc(function(sender, data)
            __osc_lan_chat = sender .. ': ' .. tostring(data.text)
        end, 'LanGameTest')
        __osc_lan_resumed = 0 -- (the UI's globals are strict: set before read)
        __osc_lan_pauses = 0
        local onPause, onResume = gamemain.OnPause, gamemain.OnResume
        gamemain.OnPause = function(pausedBy, timeouts)
            __osc_lan_paused = tostring(pausedBy) .. '/' .. tostring(timeouts)
            __osc_lan_pauses = __osc_lan_pauses + 1
            return onPause(pausedBy, timeouts)
        end
        gamemain.OnResume = function()
            __osc_lan_resumed = __osc_lan_resumed + 1
            return onResume()
        end
        -- And of the game's speed (M218i)
        local uimain = import('/lua/ui/uimain.lua')
        local noteSpeed = uimain.NoteGameSpeedChanged
        uimain.NoteGameSpeedChanged = function(client, speed)
            __osc_lan_speed = tostring(client) .. ':' .. tostring(speed)
            return noteSpeed(client, speed)
        end
    )");
    if (!r) fail("hearing chat, pauses and speed: " + r.error().message);
}

void LanGameTest::check_chat(lua::LuaState& ui) {
    lua_State* L = ui.raw();
    lua_pushstring(L, "__osc_lan_chat");
    lua_rawget(L, LUA_GLOBALSINDEX);
    const std::string heard = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    if (heard != "LanHost: glhf")
        fail(fmt::format("the host's chat to everyone came as '{}'",
                         heard.empty() ? "nothing" : heard));
}

void LanGameTest::lobby_frame(lua::LuaState& ui) {
    if (!host_ && !joined_) {
        if (Clock::now() - started_at_ > kMaxHostWait) {
            fail(fmt::format("no host listened on port {}", port_));
            done_ = true;
            return;
        }
        if (Clock::now() - last_look_ < kHostLookInterval) {
            return;
        }
        last_look_ = Clock::now();
        if (!listening(port_)) {
            return;
        }
        auto r = ui.do_string(fmt::format(R"(
            local lobby = import('/lua/ui/lobby/lobby.lua')
            lobby.CreateLobby('UDP', 0, 'LanJoiner', nil, nil, GetFrame(0), function() end)
            lobby.JoinGame('{}:{}', false)
        )",
                                          address_, port_));
        joined_ = true;
        if (!r) {
            fail("joining: " + r.error().message);
            done_ = true;
        }
        return;
    }
    auto r = ui.do_string(kLobbyStep);
    if (!r) {
        fail("in the lobby: " + r.error().message);
        done_ = true;
        return;
    }
    if (!host_) return;
    // The game's speed, adjustable (M218i): retail's lobby option
    if (auto o = ui.do_string(R"(
            local lobby = import('/lua/ui/lobby/lobby.lua')
            local info = __osc_upvalue(lobby.IsLocallyOwned, 'gameInfo')
            if info and info.GameOptions.GameSpeed ~= 'adjustable' then
                lobby.SetGameOption('GameSpeed', 'adjustable')
            end
        )");
        !o) {
        fail("making the speed adjustable: " + o.error().message);
        done_ = true;
        return;
    }
    lua_State* L = ui.raw();
    const bool everyone_ready =
        number_global(L, "__osc_lan_humans") == 2 && number_global(L, "__osc_lan_ready") == 2;
    const bool counting = number_global(L, "__osc_lan_counting") != 0;
    if (everyone_ready && !counting &&
        (!last_press_ || Clock::now() - *last_press_ > kPressInterval)) {
        last_press_ = Clock::now();
        spdlog::info("[lan-game] everyone is ready: Launch");
        if (!resume_.empty()) {
            // The saved game, as a host resuming one picks it: the save's
            // name and tick, from the host's own copy
            sim::SavedGame save;
            if (lua::read_saved_game(lua::network_save_path(L, resume_), save) !=
                sim::SaveLoadError::None) {
                fail("the host has no saved game '" + resume_ + "'");
                done_ = true;
                return;
            }
            lua_pushstring(L, "__osc_lan_resume");
            lua_pushstring(L, resume_.c_str());
            lua_rawset(L, LUA_GLOBALSINDEX);
            lua_pushstring(L, "__osc_lan_resume_beat");
            lua_pushnumber(L, save.beat);
            lua_rawset(L, LUA_GLOBALSINDEX);
            if (auto r = ui.do_string(R"(
                    local info = __osc_upvalue(import('/lua/ui/lobby/lobby.lua').IsLocallyOwned, 'gameInfo')
                    info.GameOptions.ResumeSave = __osc_lan_resume
                    info.GameOptions.ResumeBeat = __osc_lan_resume_beat
                )");
                !r) {
                fail("choosing the saved game: " + r.error().message);
                done_ = true;
                return;
            }
        }
        if (auto p = ui.do_string(kPressLaunch); !p) {
            fail("pressing Launch: " + p.error().message);
            done_ = true;
        }
    }
}

void LanGameTest::check(lua::LuaState& ui, const sim::SimState& sim) {
    const auto& mp = lua::mp_net_state();
    if (!mp.session) {
        fail("the game isn't a lockstep game");
        return;
    }
    if (mp.session->desynced()) {
        std::string domains;
        for (const std::string& d : mp.session->desync_domains()) domains += " " + d;
        fail(fmt::format("desynced at beat {} (domains:{})", mp.session->desync_beat(), domains));
    }
    // Random spawn: the two slots taken, in order, are armies 0 and 1 (each
    // side's by where retail's shuffle put it), both human, each starting at
    // the marker of its slot's army, apart; after them the scenario's two
    // civilian armies (Moho's LaunchGame)
    const i32 want = mp.local_army();
    if (want != 0 && want != 1) fail(fmt::format("plays army {}, not 0 or 1", want));
    const auto human = [&](size_t i) {
        const sim::ArmyBrain* brain = sim.army_at(i);
        return brain && brain->is_human();
    };
    const auto civilian = [&](size_t i, const char* name) {
        const sim::ArmyBrain* brain = sim.army_at(i);
        return brain && brain->is_civilian() && brain->name() == name;
    };
    if (sim.army_count() != 4 || !human(0) || !human(1) || !civilian(2, "ARMY_9") ||
        !civilian(3, "NEUTRAL_CIVILIAN")) {
        fail(fmt::format("{} armies, not the lobby's two humans and the scenario's two civilians",
                         sim.army_count()));
    } else {
        const sim::ArmyBrain& a = *sim.army_at(0);
        const sim::ArmyBrain& b = *sim.army_at(1);
        if (a.name() == b.name() || a.name().rfind("ARMY_", 0) != 0 ||
            b.name().rfind("ARMY_", 0) != 0)
            fail(fmt::format("the armies are {} and {}", a.name(), b.name()));
        if (a.start_position().x == b.start_position().x &&
            a.start_position().z == b.start_position().z)
            fail(fmt::format("{} and {} start at the same place", a.name(), b.name()));
    }
    // The session (M218d): its two clients, by source -- in slot order,
    // whoever hosted, since spawn is random -- and their sources; the host
    // pauses (M218f: the joiner resumes it) and chats to everyone
    lua_State* L = ui.raw();
    lua_pushstring(L, "__osc_lan_me");
    lua_pushstring(L, host_ ? "LanHost" : "LanJoiner");
    lua_rawset(L, LUA_GLOBALSINDEX);
    lua_pushstring(L, "__osc_lan_quiet");
    lua_pushboolean(L, plays_session_checks() ? 0 : 1);
    lua_rawset(L, LUA_GLOBALSINDEX);
    // A joiner whose commander self-destructed is defeated about now, and
    // retail's DoGameResult makes a defeated player an observer where the game
    // allows observers (SessionIsObservingAllowed): the lobby's game does. Its
    // focus is its own army's until the UI's sync has the result, then none;
    // the end's check asks for none
    const bool observing = !host_ && self_destructed_;
    lua_pushstring(L, "__osc_lan_observing");
    lua_pushboolean(L, observing ? 1 : 0);
    lua_rawset(L, LUA_GLOBALSINDEX);
    auto session = ui.do_string(R"(
        assert(SessionIsMultiplayer(), 'not a network game')
        local clients = GetSessionClients()
        assert(table.getn(clients) == 2, 'clients: ' .. table.getn(clients))
        local uids, mine = {LanHost = '0', LanJoiner = '1'}, nil
        for i, c in clients do
            assert(uids[c.name] == c.uid, 'client ' .. i .. ': ' .. tostring(c.name) .. ', ' .. tostring(c.uid))
            assert(c.connected, 'client ' .. i .. ' connected')
            if c['local'] then
                assert(not mine, 'one local client')
                mine = i
            end
        end
        assert(clients[1].name ~= clients[2].name, 'two players')
        __osc_lan_host_source = clients[1].name == 'LanHost' and 1 or 2
        assert(mine and clients[mine].name == __osc_lan_me, 'the local client')
        local names = SessionGetCommandSourceNames()
        assert(names[1] == clients[1].name and names[2] == clients[2].name, 'source names')
        assert(SessionGetLocalCommandSource() == mine, 'the local source')
        local armies = GetArmiesTable().armiesTable
        local a, b = armies[1].authorizedCommandSources[1], armies[2].authorizedCommandSources[1]
        assert(a and b and a ~= b and a >= 1 and a <= 2 and b >= 1 and b <= 2, 'the armies\' sources')
        local focus = armies[GetFocusArmy()]
        assert(focus and focus.authorizedCommandSources[1] == mine or
                   __osc_lan_observing and GetFocusArmy() == -1,
               'this player\'s army, focus ' .. GetFocusArmy())
        if __osc_lan_me == 'LanHost' and not __osc_lan_quiet then
            SessionRequestPause()
            SessionSendChatMessage({LanGameTest = true, text = 'glhf'})
        end
    )");
    if (!session) fail("the session: " + session.error().message);

    // The UI watches its own army (1-based), or none once observing
    if (auto r = ui.do_string("__osc_lan_focus = GetFocusArmy()"); !r)
        fail("GetFocusArmy: " + r.error().message);
    else if (const double focus = number_global(ui.raw(), "__osc_lan_focus");
             focus != want + 1 && !(observing && focus == -1))
        fail(fmt::format("the UI's focus army is {}, not {}", focus, want + 1));
    spdlog::info("[lan-game] tick {}: frame {} of the lockstep, army {}", sim.tick_count(),
                 mp.session->current_frame(), mp.local_army());
}

void LanGameTest::fail(std::string why) {
    if (failure_.empty()) failure_ = std::move(why);
}

void LanGameTest::finish(const sim::SimState* sim) const {
    if (!failure_.empty()) {
        test_status::fail("[FAIL] lan-game ({}): {}", host_ ? "host" : "joiner", failure_);
    } else if (!checked_at_) {
        test_status::fail("[FAIL] lan-game ({}): the window closed at tick {}, before the check",
                          host_ ? "host" : "joiner", sim ? sim->tick_count() : 0);
    } else if (test_status::failure_count() == 0 && left_) {
        spdlog::info("[PASS] lan-game (joiner): played in lockstep, then left at tick {}",
                     sim ? sim->tick_count() : 0);
    } else if (test_status::failure_count() == 0) {
        spdlog::info("[PASS] lan-game ({}): retail's lobby launched a game played in lockstep to "
                     "tick {}, as army {}{}",
                     host_ ? "host" : "joiner", sim ? sim->tick_count() : 0,
                     lua::mp_net_state().local_army() + 1,
                     quit_at_ > 0       ? ", the joiner dropped when it left"
                     : self_destructed_ ? ", its commander self-destructed"
                                        : "");
    }
}

} // namespace osc::app
