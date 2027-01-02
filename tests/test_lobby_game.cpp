#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "app/support.hpp"
#include "core/front_end_data.hpp"
#include "core/game_state.hpp"
#include "core/preferences.hpp"
#include "log_capture.hpp"
#include "lua/lobby_wire.hpp"
#include "lua/lua_state.hpp"
#include "lua/mp_net_state.hpp"
#include "lua/net_lobby.hpp"
#include "lua/session_clients.hpp"
#include "lua/session_manager.hpp"
#include "sim/command_codec.hpp"
#include "sim/lobby_net.hpp"
#include "sim/lockstep_session.hpp"
#include "sim/net_transport.hpp"
#include "sim/sim_state.hpp"
#include "sim/sim_random.hpp"
#include "support/lobby_world.hpp"
#include "vfs/virtual_file_system.hpp"

extern "C" {
#include <lua.h>
}

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using osc::lua::LuaState;
using osc::test::lobby_world::MpGuard;
using osc::test::lobby_world::World;

namespace {

const char* kScenarios = R"(
    Scenarios = {
        ['/maps/two/two_scenario.lua'] = {
            Configurations = {standard = {teams = {{name = 'ffa', armies = {'ARMY_1', 'ARMY_2', 'ARMY_3'}}}}},
        },
        ['/maps/bare/bare_scenario.lua'] = {Configurations = {}},
    }
    function doscript(path, env)
        if path == '/lua/dataInit.lua' then return end
        if not Scenarios[path] then error('no such file: ' .. path) end
        env.ScenarioInfo = Scenarios[path]
    end
    -- As retail's lobby.lua: the launched game takes over, the lobby goes
    TestComm.GameLaunched = function(self) self.launched = true self:Destroy() end
    function Config(scenario, players, observers)
        return {GameOptions = {ScenarioFile = scenario}, PlayerOptions = players,
                Observers = observers or {}}
    end
)";

std::unique_ptr<osc::sim::INetTransport> take_launched() {
    auto& mp = osc::lua::mp_net_state();
    auto t = std::move(mp.lobby_transport);
    osc::lua::mp_teardown();
    return t;
}

const char* kGameMain = R"(
    __modules = __modules or {}
    got = {}
    __modules['/lua/ui/game/gamemain.lua'] = {
        ReceiveChat = function(sender, data) table.insert(got, {sender = sender, data = data}) end,
    }
)";

} // namespace

TEST_CASE("LaunchGame starts the game over the lobby's connections (M218c)", "[lobby][lua]") {
    MpGuard guard;
    World w;
    REQUIRE(w.run(kScenarios));
    REQUIRE(w.run("host = NewLobby('Host') host:HostGame()"));
    REQUIRE(w.until("host.hosted"));
    REQUIRE(w.run(R"(
        port = host:GetLocalPort()
        a = NewLobby('Alice') a:JoinGame('127.0.0.1:' .. port, 'Alice', nil)
    )"));
    REQUIRE(w.until("a.me == '1'"));
    REQUIRE(w.run("b = NewLobby('Bob') b:JoinGame('127.0.0.1:' .. port, 'Bob', nil)"));
    REQUIRE(w.until("b.me == '2'"));

    // What can't launch: the lobby stays
    REQUIRE(w.run(R"(
        two = '/maps/two/two_scenario.lua'
        local both = {{Human = true, OwnerID = '0'}, {Human = true, OwnerID = '1'}}
        a:LaunchGame(Config('/maps/none_scenario.lua', both))
        assert(a.launch_failed == '', 'no such scenario')
        a:LaunchGame(Config('/maps/bare/bare_scenario.lua', both))
        assert(a.launch_failed == 'NoConfig', a.launch_failed)
        local four = {{Human = true, OwnerID = '0'}, {Human = true, OwnerID = '1'},
                      {Human = false}, {Human = false}}
        a:LaunchGame(Config(two, four))
        assert(a.launch_failed == 'StartSpots', a.launch_failed)
        a.launch_failed = nil
        a:LaunchGame(Config(two, {{Human = true, OwnerID = '0'}}))
        assert(a.launch_failed == '', 'Alice is neither playing nor watching')
        assert(not a.launched and a:GetLocalPlayerID() == '1')
    )"));
    CHECK_FALSE(osc::lua::mp_net_state().transport_ready);

    // The game: Alice in slot 1, an AI in 2, the host in 3 (built out of
    // order), Bob watching
    REQUIRE(w.run(R"(
        function GameInfo()
            local players = {}
            players[3] = {Human = true, OwnerID = '0', PlayerName = 'Host'}
            players[2] = {Human = false, AIPersonality = 'adaptive'}
            players[1] = {Human = true, OwnerID = 1, PlayerName = 'Alice'}
            return Config(two, players, {{OwnerID = '2', PlayerName = 'Bob'}})
        end
        -- From a thread, as retail's keepalive and launch countdown call
        -- them: the networked lobby still (not the single-player loopback's)
        a.launch_failed = nil
        local co = coroutine.create(function()
            local hostPeer = a:GetPeer('0')
            assert(hostPeer and hostPeer.name == 'Host' and type(hostPeer.quiet) == 'number')
            a:LaunchGame(GameInfo())
        end)
        local ok, err = coroutine.resume(co)
        assert(ok, err)
        assert(a.launched and a.launch_failed == nil)
    )"));
    // Sources: Alice's (army 0), the host's (army 2), then Bob's (none)
    auto& mp = osc::lua::mp_net_state();
    REQUIRE(mp.transport_ready);
    REQUIRE(mp.lobby_transport);
    CHECK_FALSE(mp.lobby_game->net().hosting());
    CHECK(mp.local_source == 0);
    CHECK(mp.all_sources == std::vector<osc::u32>{0, 1, 2});
    CHECK(mp.source_armies == std::vector<osc::i32>{0, 2, -1});
    // and the armies' sources: Alice's, none for the AI's, the host's
    CHECK(mp.army_sources == std::vector<osc::i32>{0, -1, 1});
    CHECK(mp.local_army() == 0);
    // Seeded by the host's time, which the welcome brought
    const auto* alice_net = static_cast<osc::sim::LobbyGameTransport*>(mp.lobby_transport.get());
    CHECK(mp.seed == alice_net->net().hosted_time());
    CHECK(mp.seed != 0);
    // The session starts as single-player's does, with the frame loop
    lua_pushstring(w.state.raw(), "__osc_launch_requested");
    lua_rawget(w.state.raw(), LUA_REGISTRYINDEX);
    CHECK(lua_toboolean(w.state.raw(), -1) != 0);
    lua_pop(w.state.raw(), 1);
    auto alice = take_launched();

    REQUIRE(w.run("b:LaunchGame(GameInfo()) assert(b.launched)"));
    CHECK(osc::lua::mp_net_state().local_source == 2);
    CHECK(osc::lua::mp_net_state().local_army() == -1); // watching
    auto bob = take_launched();

    REQUIRE(w.run("host:LaunchGame(GameInfo()) assert(host.launched)"));
    CHECK(osc::lua::mp_net_state().lobby_game->net().hosting());
    CHECK(osc::lua::mp_net_state().local_source == 1);
    CHECK(osc::lua::mp_net_state().local_army() == 2);
    CHECK(osc::lua::mp_net_state().seed == alice_net->net().hosted_time());
    auto host = take_launched();

    // Slots 2, 5 and 7 taken, the rest empty (random spawn leaves gaps):
    // the armies are the slots taken, in order, as Moho packs them, however
    // the table iterates (these keys sit in its hash part). Gap plays slots
    // 2 and 5: one source, which both its armies take.
    {
        auto transport = std::move(host);
        REQUIRE(w.run(R"(
            gap = NewLobby('Gap') gap:HostGame()
            Scenarios['/maps/eight/eight_scenario.lua'] = {Configurations = {standard = {teams = {
                {name = 'FFA', armies = {'ARMY_1', 'ARMY_2', 'ARMY_3', 'ARMY_4', 'ARMY_5',
                                         'ARMY_6', 'ARMY_7', 'ARMY_8'}}}}}}
        )"));
        REQUIRE(w.until("gap.hosted"));
        REQUIRE(w.run(R"(
            local players = {}
            players[7] = {Human = false, AIPersonality = 'adaptive'}
            players[5] = {Human = true, OwnerID = '0', PlayerName = 'Gap'}
            players[2] = {Human = true, OwnerID = '0', PlayerName = 'Gap'}
            local order = {}
            for slot in players do table.insert(order, tostring(slot)) end
            __osc_gap_order = table.concat(order, ',')
            gap:LaunchGame(Config('/maps/eight/eight_scenario.lua', players))
            assert(gap.launched)
        )"));
        lua_getglobal(w.state.raw(), "__osc_gap_order");
        UNSCOPED_INFO("the table iterates its slots as " << lua_tostring(w.state.raw(), -1));
        lua_pop(w.state.raw(), 1);
        CHECK(osc::lua::mp_net_state().source_armies == std::vector<osc::i32>{0});
        CHECK(osc::lua::mp_net_state().army_sources == std::vector<osc::i32>{0, 0, -1});
        take_launched();
        host = std::move(transport);
    }
    // The lobbies are gone (GameLaunched destroyed them); their pump is quiet
    osc::lua::pump_net_lobbies(w.state.raw(), osc::lua::net_lobby_clock_ms());

    // The connections carry the game: Alice's frame reaches both others
    alice->broadcast({1, 2, 3});
    std::vector<std::vector<osc::u8>> at_host;
    std::vector<std::vector<osc::u8>> at_bob;
    std::vector<osc::u32> senders;
    const auto take = [&](osc::sim::INetTransport& at, std::vector<std::vector<osc::u8>>& frames) {
        for (auto& m : at.receive()) {
            senders.push_back(m.sender);
            frames.push_back(std::move(m.bytes));
        }
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline && (at_host.empty() || at_bob.empty())) {
        take(*host, at_host);
        take(*bob, at_bob);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(at_host == std::vector<std::vector<osc::u8>>{{1, 2, 3}});
    CHECK(at_bob == std::vector<std::vector<osc::u8>>{{1, 2, 3}});
    // Each hears it as Alice's, the host by her connection and Bob by its word
    REQUIRE(senders.size() == 2);
    CHECK(senders[0] == senders[1]);
    CHECK(senders[0] != 0); // the host's
}

TEST_CASE("A network game's option gives the right to cheat, not a player's debug preference",
          "[lobby][lua][cheat]") {
    MpGuard guard;
    World w;
    osc::FrontEndData front_end_data;
    osc::core::Preferences prefs;
    lua_State* L = w.state.raw();
    lua_pushstring(L, "__osc_front_end_data");
    lua_pushlightuserdata(L, &front_end_data);
    lua_rawset(L, LUA_REGISTRYINDEX);
    lua_pushstring(L, "__osc_preferences");
    lua_pushlightuserdata(L, &prefs);
    lua_rawset(L, LUA_REGISTRYINDEX);
    prefs.set_bool("debug.enable_debug_facilities", true);
    REQUIRE(w.run(kScenarios));
    REQUIRE(w.run("host = NewLobby('Host') host:HostGame()"));
    REQUIRE(w.until("host.hosted"));
    REQUIRE(w.run(R"(
        config = Config('/maps/two/two_scenario.lua', {{Human = true, OwnerID = '0'}})
        config.GameOptions.CheatsEnabled = 'false'
        host:LaunchGame(config)
        assert(host.launched)
    )"));
    LuaState lua;
    osc::sim::SimState game(lua.raw(), nullptr);
    game.add_army("ARMY_1", "ARMY_1");
    osc::lua::ScenarioMetadata meta;
    meta.armies = {"ARMY_1"};
    osc::lua::SessionManager session;
    session.configure(osc::app::launch_setup(L, nullptr, "/maps/two/two_scenario.lua", 1));
    REQUIRE(lua.do_string("ScenarioInfo = {}").ok());
    REQUIRE(session.start_session(lua, osc::vfs::VirtualFileSystem{}, game, meta).ok());
    CHECK_FALSE(game.cheats_option());
}

TEST_CASE("A network game's console and cheat warnings name the player by their lobby name",
          "[lobby][lua][cheat]") {
    MpGuard guard;
    World w;
    REQUIRE(w.run(kScenarios));
    REQUIRE(w.run("host = NewLobby('Hosting Player') host:HostGame()"));
    REQUIRE(w.until("host.hosted"));
    REQUIRE(w.run("host:LaunchGame(Config('/maps/two/two_scenario.lua',"
                  " {{Human = true, OwnerID = '0'}}))"));
    w.sim.add_army("ARMY_1", "ARMY_1");
    REQUIRE(osc::lua::mp_attach_session(w.sim));
    osc::sim::SimCallbackEntry command;
    command.func_name = osc::sim::kDebugCommandCallback;
    command.args["Command"] = std::string("NoDamage");
    const osc::test::LogCapture log;
    w.sim.schedule_callback(0, command);
    w.sim.tick();
    CHECK(log.count("Hosting Player is trying to cheat!") == 1);
}

TEST_CASE("A network lobby answers its local player's id inside GameLaunched, as Moho's CLobby "
          "does",
          "[lobby][lua]") {
    MpGuard guard;
    World w;
    REQUIRE(w.run(kScenarios));
    REQUIRE(w.run(R"(
        -- As FAF's lobby.lua: GameLaunched finds this player by its id (the
        -- loading screen's faction), then the lobby goes
        TestComm.GameLaunched = function(self)
            self.at_launch = {
                id = self:GetLocalPlayerID(), host = self:IsHost(),
                name = self:GetLocalPlayerName(), port = self:GetLocalPort(),
                peer = self:GetPeer('0'), peers = table.getn(self:GetPeers()),
                own = self:MakeValidPlayerName(self:GetLocalPlayerID(), 'HOST1'),
                mine = self:MakeValidPlayerName('7', 'HOST1'),
                theirs = self:MakeValidPlayerName('7', 'Host'),
            }
            self:Destroy()
        end
        host = NewLobby('Host') host:HostGame()
    )"));
    REQUIRE(w.until("host.hosted"));
    // The host's name, case aside: the host's welcome renames the joiner
    REQUIRE(
        w.run("a = NewLobby('host') a:JoinGame('127.0.0.1:' .. host:GetLocalPort(), 'Host', nil)"));
    REQUIRE(w.until("a.me == '1'"));
    REQUIRE(w.run(R"(
        assert(a.myname == 'host1', a.myname)
        function GameInfo()
            return Config('/maps/two/two_scenario.lua', {
                {Human = true, OwnerID = '0', PlayerName = 'Host'},
                {Human = true, OwnerID = '1', PlayerName = 'host1'},
            })
        end
        a:LaunchGame(GameInfo())
    )"));
    auto joiner = take_launched();
    REQUIRE(w.run("host:LaunchGame(GameInfo())"));
    auto hosted = take_launched();
    // Each its uid and name from before the launch, and a joiner still no
    // host (Moho's CLobby keeps its host connection). No port and no peers:
    // Moho's LaunchGame gave its connector to the game and deleted its
    // peers, so only the local player's own name is taken
    CHECK(w.run(R"(
        local h, j = host.at_launch, a.at_launch
        assert(h and j, 'GameLaunched ran')
        assert(h.id == '0' and j.id == '1', h.id .. ', ' .. j.id)
        assert(h.host == true and j.host == false)
        assert(h.name == 'Host' and j.name == 'host1', j.name)
        assert(h.port == nil and j.port == nil and h.peer == nil and j.peer == nil)
        assert(h.peers == 0 and j.peers == 0)
        assert(j.own == 'HOST1' and j.mine == 'HOST11' and j.theirs == 'Host',
               j.own .. ', ' .. j.mine .. ', ' .. j.theirs)
        assert(h.mine == 'HOST1' and h.theirs == 'Host1', h.mine .. ', ' .. h.theirs)
    )"));
}

TEST_CASE("A single-player game has one client, and chat comes back (M218d)", "[lobby][lua]") {
    MpGuard guard;
    World w;
    REQUIRE(w.run(kGameMain));
    REQUIRE(w.run(R"(
        assert(SessionIsMultiplayer() == false)
        local clients = GetSessionClients()
        assert(table.getn(clients) == 1, 'one client')
        local me = clients[1]
        assert(me['local'] and me.connected and me.uid == '0', 'the local one')
        assert(me.ping == 0 and me.quiet == 0 and me.maxSP == 50)
        assert(me.authorizedCommandSources[1] == 1 and table.getn(me.ejectedBy) == 0)
        assert(type(me.name) == 'string' and me.name ~= '')
        __name = me.name

        -- To everyone (the one client), and to client 1: next frame's
        SessionSendChatMessage({Chat = true, text = 'all'})
        SessionSendChatMessage(1, {Chat = true, text = 'one'})
        SessionSendChatMessage({}, {Chat = true, text = 'nobody'})
        assert(table.getn(got) == 0, 'not at once')
        -- Moho's refusals
        local ok, err = pcall(SessionSendChatMessage, 2, {text = 'x'})
        assert(not ok and string.find(err, 'Invalid client index'), err)
        ok, err = pcall(SessionSendChatMessage, {1e20, 0/0}, {text = 'x'})
        assert(not ok and string.find(err, 'Invalid client index'), err)
        ok, err = pcall(SessionSendChatMessage, {'one'}, {text = 'x'})
        assert(not ok and string.find(err, 'Invalid value'), err)
        ok, err = pcall(SessionSendChatMessage, {text = string.rep('x', 2000)})
        assert(not ok and string.find(err, 'Message too long'), err)
    )"));
    osc::lua::pump_session_chat(w.state.raw());
    REQUIRE(w.run(R"(
        assert(table.getn(got) == 2, table.getn(got))
        assert(got[1].sender == __name and got[1].data.text == 'all')
        assert(got[2].data.text == 'one')
        -- Sent as the game ends: never delivered to the next
        SessionSendChatMessage({Chat = true, text = 'gg'})
    )"));
    osc::lua::reset_session_chat();
    osc::lua::pump_session_chat(w.state.raw());
    REQUIRE(w.run("assert(table.getn(got) == 2, 'chat from the game before came')"));
}

TEST_CASE("A player's pause and resume answer SessionIsPaused at once, and both reach the sim",
          "[lobby][lua]") {
    MpGuard guard;
    World w;
    w.sim.set_victory_condition("sandbox");
    w.sim.tick();
    REQUIRE(w.run("before = SessionIsPaused()"
                  " SessionRequestPause() asked = SessionIsPaused()"
                  " SessionResume() resumed = SessionIsPaused()"));
    CHECK(w.run("assert(before == false and asked == true and resumed == false)"));
    w.sim.tick();
    CHECK_FALSE(w.sim.paused());
    CHECK(w.sim.tick_count() == 2);
    REQUIRE(w.run("SessionRequestPause()"));
    w.sim.tick();
    CHECK(w.sim.paused());
    CHECK(w.sim.tick_count() == 2);
    CHECK(w.run("assert(SessionIsPaused())"));
    const osc::u32 serial = w.sim.pause_serial();
    REQUIRE(w.run("SessionResume() SessionRequestPause()"));
    w.sim.tick();
    CHECK(w.sim.paused());
    CHECK(w.sim.pause_serial() == serial + 1);
}

TEST_CASE("A replay's pause and resume reach gamemain.OnUserPause", "[lobby][lua]") {
    // Moho's CWldSession::RequestPause and Resume in a replay hold its
    // playback (mReplayIsPaused) and send the sim nothing; every request
    // then reaches gamemain.OnUserPause (PauseListener). OnPause and
    // OnResume are the sim's pause state's, which a replay's request leaves.
    MpGuard guard;
    World w;
    osc::GameStateManager mgr;
    lua_State* L = w.state.raw();
    lua_pushstring(L, "__osc_game_state_mgr");
    lua_pushlightuserdata(L, &mgr);
    lua_rawset(L, LUA_REGISTRYINDEX);
    w.sim.set_victory_condition("sandbox");
    w.sim.set_playback(true);
    REQUIRE(w.run(R"(
        heard = {}
        function OnUserPause(pause) table.insert(heard, 'OnUserPause ' .. tostring(pause)) end
        function OnPause(by, timeouts) table.insert(heard, 'OnPause') end
        function OnResume() table.insert(heard, 'OnResume') end
        SessionRequestPause()
    )"));
    CHECK(mgr.paused()); // the playback holds
    w.sim.tick();
    CHECK_FALSE(w.sim.paused()); // the sim was sent nothing
    REQUIRE(w.run("SessionResume()"));
    CHECK_FALSE(mgr.paused());
    CHECK(w.run(R"(
        assert(table.getn(heard) == 2, table.getn(heard))
        assert(heard[1] == 'OnUserPause true', heard[1])
        assert(heard[2] == 'OnUserPause false', heard[2])
    )"));
}

TEST_CASE("A lobby's game has its clients, and chat crosses to them (M218d)", "[lobby][lua]") {
    MpGuard guard;
    World w;
    REQUIRE(w.run(kScenarios));
    REQUIRE(w.run("host = NewLobby('Host') host:HostGame()"));
    REQUIRE(w.until("host.hosted"));
    REQUIRE(w.run(R"(
        a = NewLobby('Alice') a:JoinGame('127.0.0.1:' .. host:GetLocalPort(), 'Alice', nil)
    )"));
    REQUIRE(w.until("a.me == '1'"));
    REQUIRE(w.run(R"(
        function GameInfo()
            return Config('/maps/two/two_scenario.lua', {
                {Human = true, OwnerID = '0', PlayerName = 'Host'},
                {Human = true, OwnerID = '1', PlayerName = 'Alice'},
            })
        end
        a:LaunchGame(GameInfo())
    )"));
    auto alice = take_launched();
    REQUIRE(w.run("host:LaunchGame(GameInfo())"));
    REQUIRE(w.run(kGameMain));

    // The host's view: two clients, by source
    REQUIRE(w.run(R"(
        assert(SessionIsMultiplayer() == true)
        local clients = GetSessionClients()
        assert(table.getn(clients) == 2)
        assert(clients[1].name == 'Host' and clients[1].uid == '0' and clients[1]['local'])
        assert(clients[2].name == 'Alice' and clients[2].uid == '1' and not clients[2]['local'])
        assert(clients[2].connected and clients[2].authorizedCommandSources[1] == 2)
        assert(type(clients[2].ping) == 'number' and type(clients[2].quiet) == 'number')
        local names = SessionGetCommandSourceNames()
        assert(names[1] == 'Host' and names[2] == 'Alice')
        -- A network game pauses through the lockstep (M218f): with no
        -- session attached here, the ask goes nowhere
        SessionRequestPause()
        -- To Alice alone, and to everyone (the host too)
        SessionSendChatMessage({2}, {Chat = true, text = 'to alice'})
        SessionSendChatMessage({Chat = true, text = 'to all'})
    )"));
    // Alice has both, over the lobby's connections
    auto* alice_game = static_cast<osc::sim::LobbyGameTransport*>(alice.get());
    std::vector<std::string> texts;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline && texts.size() < 2) {
        alice->receive();
        for (auto& e : alice_game->take_data()) {
            CHECK(e.uid == 0);
            REQUIRE(osc::lua::push_lobby_value(w.state.raw(), e.payload));
            lua_pushstring(w.state.raw(), "text");
            lua_gettable(w.state.raw(), -2);
            texts.emplace_back(lua_tostring(w.state.raw(), -1));
            lua_pop(w.state.raw(), 2);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(texts == std::vector<std::string>{"to alice", "to all"});

    // Alice's to the host: its ReceiveChat, from her
    lua_newtable(w.state.raw());
    lua_pushstring(w.state.raw(), "text");
    lua_pushstring(w.state.raw(), "hi host");
    lua_rawset(w.state.raw(), -3);
    alice_game->send_data(0, osc::lua::encode_lobby_value(w.state.raw(), -1));
    lua_pop(w.state.raw(), 1);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    bool heard = false;
    while (std::chrono::steady_clock::now() < until && !heard) {
        osc::lua::mp_net_state().lobby_game->receive();
        osc::lua::pump_session_chat(w.state.raw());
        REQUIRE(w.run("__heard = false for _, g in got do if g.sender == 'Alice' then __heard = "
                      "true end end"));
        lua_getglobal(w.state.raw(), "__heard");
        heard = lua_toboolean(w.state.raw(), -1) != 0;
        lua_pop(w.state.raw(), 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(heard);
    // The host's own 'to all' came back to it, and Alice's to it
    REQUIRE(w.run(R"(
        local texts = {}
        for _, g in got do texts[g.data.text] = g.sender end
        assert(texts['to all'] == 'Host', 'its own, from itself')
        assert(texts['hi host'] == 'Alice')
        assert(texts['to alice'] == nil, 'not for the host')
    )"));
}

TEST_CASE("Ejecting a client: Moho's refusals, and the lockstep drops it (M218e)", "[lobby][lua]") {
    MpGuard guard;
    World w;
    REQUIRE(w.run(kScenarios));
    // Single-player: the one client is this one
    REQUIRE(w.run(R"(
        local ok, err = pcall(EjectSessionClient, 1)
        assert(not ok and string.find(err, "Can't eject ourselves"), err)
        ok, err = pcall(EjectSessionClient, 2)
        assert(not ok and string.find(err, 'Invalid client index 2, must be >= 1 and <= 1'), err)
        ok, err = pcall(EjectSessionClient, 0/0)
        assert(not ok and string.find(err, 'Invalid client index'), err)
        -- The disconnect dialog is a network game's
        __dialog = 0
        __modules = __modules or {}
        __modules['/lua/ui/uimain.lua'] = {UpdateDisconnectDialog = function() __dialog = __dialog + 1 end}
    )"));
    osc::lua::pump_disconnect_dialog(w.state.raw());
    REQUIRE(w.run("assert(__dialog == 0, 'not in single-player')"));

    // A lobby's game: the host ejects Alice
    REQUIRE(w.run("host = NewLobby('Host') host:HostGame()"));
    REQUIRE(w.until("host.hosted"));
    REQUIRE(w.run(R"(
        a = NewLobby('Alice') a:JoinGame('127.0.0.1:' .. host:GetLocalPort(), 'Alice', nil)
    )"));
    REQUIRE(w.until("a.me == '1'"));
    REQUIRE(w.run(R"(
        function GameInfo()
            return Config('/maps/two/two_scenario.lua', {
                {Human = true, OwnerID = '0', PlayerName = 'Host'},
                {Human = true, OwnerID = '1', PlayerName = 'Alice'},
            })
        end
        a:LaunchGame(GameInfo())
    )"));
    auto alice = take_launched();
    CHECK(osc::lua::eject_session_uid(1) == osc::lua::EjectByUid::NoGame);
    REQUIRE(w.run("host:LaunchGame(GameInfo())"));
    REQUIRE(osc::lua::mp_attach_session(w.sim));
    // A matchmaking client's EjectPlayer names the client by uid (M220b):
    // none has 99; the host's own (0) is this one's
    CHECK(osc::lua::eject_session_uid(99) == osc::lua::EjectByUid::NoSuchClient);
    CHECK(osc::lua::eject_session_uid(0) == osc::lua::EjectByUid::Local);
    CHECK(osc::lua::mp_net_state().session->ejectors(1).empty());
    osc::lua::pump_disconnect_dialog(w.state.raw());
    REQUIRE(w.run(R"(
        assert(__dialog == 1, 'a network game updates it each frame')
        local ok, err = pcall(EjectSessionClient, 1)
        assert(not ok and string.find(err, "Can't eject ourselves"), err)
        local clients = GetSessionClients()
        assert(clients[2].connected and table.getn(clients[2].ejectedBy) == 0)
        EjectSessionClient(2)
        clients = GetSessionClients()
        -- Dropped (the host its only survivor), by the host
        assert(not clients[2].connected, 'Alice is gone')
        assert(table.getn(clients[2].ejectedBy) == 1 and clients[2].ejectedBy[1] == 1, 'by the host')
        assert(table.getn(clients[2].authorizedCommandSources) == 0, 'her source goes')
        assert(clients[2].quiet == -1 and clients[2].ping == 0, 'no connection, as Moho closes it')
        assert(clients[1].connected and table.getn(clients[1].ejectedBy) == 0, 'the host stays')
    )"));
    CHECK(osc::lua::mp_net_state().session->has_dropped(1));

    // The game over, the next is single-player: nothing of this one stays
    osc::lua::mp_teardown();
    osc::lua::pump_disconnect_dialog(w.state.raw());
    REQUIRE(w.run(R"(
        assert(SessionIsMultiplayer() == false, 'single-player again')
        local clients = GetSessionClients()
        assert(table.getn(clients) == 1 and clients[1]['local'], 'one client, the local one')
        local ok, err = pcall(EjectSessionClient, 2)
        assert(not ok and string.find(err, 'must be >= 1 and <= 1'), err)
        assert(__dialog == 1, "the dialog is a network game's")
    )"));
}

TEST_CASE("A client whose connection closes is ejected and named on the console, as Moho's",
          "[lobby][lua]") {
    MpGuard guard;
    World w;
    REQUIRE(w.run(kScenarios));
    REQUIRE(w.run("host = NewLobby('Host') host:HostGame()"));
    REQUIRE(w.until("host.hosted"));
    REQUIRE(w.run(R"(
        a = NewLobby('Alice') a:JoinGame('127.0.0.1:' .. host:GetLocalPort(), 'Alice', nil)
    )"));
    REQUIRE(w.until("a.me == '1'"));
    REQUIRE(w.run(R"(
        function GameInfo()
            return Config('/maps/two/two_scenario.lua', {
                {Human = true, OwnerID = '0', PlayerName = 'Host'},
                {Human = true, OwnerID = '1', PlayerName = 'Alice'},
            })
        end
        a:LaunchGame(GameInfo())
    )"));
    auto alice = take_launched();
    REQUIRE(w.run("host:LaunchGame(GameInfo())"));
    REQUIRE(osc::lua::mp_attach_session(w.sim));
    auto& mp = osc::lua::mp_net_state();
    CHECK(osc::lua::mp_eject_lost().empty());

    // Alice's game ends, and her connection with it: a goodbye
    alice.reset();
    std::vector<std::string> lost;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline && lost.empty()) {
        mp.session->receive_and_advance();
        lost = osc::lua::mp_eject_lost();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(lost == std::vector<std::string>{"Alice"});
    CHECK(mp.session->has_dropped(1));
    REQUIRE(w.run(R"(
        local clients = GetSessionClients()
        assert(not clients[2].connected, 'Alice is gone')
        assert(table.getn(clients[2].ejectedBy) == 1 and clients[2].ejectedBy[1] == 1, 'by the host')
    )"));
    osc::test::LogCapture log;
    osc::lua::note_disconnected(w.state.raw(), lost);
    CHECK(log.count("Alice disconnected.") == 1);
    CHECK(osc::lua::mp_eject_lost().empty());
}

TEST_CASE("Another player's eject shows in ejectedBy; this one ejects for itself, as Moho's",
          "[lobby][lua]") {
    MpGuard guard;
    World w;
    REQUIRE(w.run(kScenarios));
    REQUIRE(w.run("host = NewLobby('Host') host:HostGame()"));
    REQUIRE(w.until("host.hosted"));
    REQUIRE(w.run(R"(
        port = host:GetLocalPort()
        a = NewLobby('Alice') a:JoinGame('127.0.0.1:' .. port, 'Alice', nil)
    )"));
    REQUIRE(w.until("a.me == '1'"));
    REQUIRE(w.run("b = NewLobby('Bob') b:JoinGame('127.0.0.1:' .. port, 'Bob', nil)"));
    REQUIRE(w.until("b.me == '2'"));
    REQUIRE(w.run(R"(
        function GameInfo()
            return Config('/maps/two/two_scenario.lua', {
                {Human = true, OwnerID = '0', PlayerName = 'Host'},
                {Human = true, OwnerID = '1', PlayerName = 'Alice'},
            }, {{OwnerID = '2', PlayerName = 'Bob'}})
        end
        a:LaunchGame(GameInfo())
    )"));
    auto alice = take_launched();
    REQUIRE(w.run("b:LaunchGame(GameInfo())"));
    auto bob = take_launched();
    REQUIRE(w.run("host:LaunchGame(GameInfo())"));
    REQUIRE(osc::lua::mp_attach_session(w.sim));
    auto& mp = osc::lua::mp_net_state();
    REQUIRE(mp.all_sources == std::vector<osc::u32>{0, 1, 2});
    REQUIRE(mp.local_source == 0);

    // Alice's eject of Bob, as her session reports it
    std::vector<osc::u8> report;
    osc::sim::ByteWriter wr(report);
    wr.u8v(1);  // a drop report
    wr.u32v(1); // from Alice
    wr.u32v(2); // about Bob
    wr.u32v(0); // his last frame she holds
    wr.u32v(0); // no frames relayed
    alice->broadcast(report);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline && mp.session->ejectors(2).empty()) {
        mp.session->receive_and_advance();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(mp.session->ejectors(2) == std::vector<osc::u32>{1});
    CHECK_FALSE(mp.session->has_dropped(2));
    REQUIRE(w.run(R"(
        local clients = GetSessionClients()
        assert(clients[3].connected, 'the host has not ejected Bob')
        assert(table.getn(clients[3].ejectedBy) == 1 and clients[3].ejectedBy[1] == 2, 'Alice has')
        EjectSessionClient(3)
        clients = GetSessionClients()
        assert(not clients[3].connected, 'Bob is gone')
        local by = clients[3].ejectedBy
        assert(table.getn(by) == 2 and by[1] == 1 and by[2] == 2, 'by both')
    )"));
    CHECK(mp.session->has_dropped(2));
}

TEST_CASE("A lobby's game has the speed its lobby set; players change it, observers can't (M218i)",
          "[lobby][lua]") {
    MpGuard guard;
    osc::GameStateManager game_state; // the game's, once it plays
    World w;
    REQUIRE(w.run(kScenarios));
    REQUIRE(w.run("host = NewLobby('Host') host:HostGame()"));
    REQUIRE(w.until("host.hosted"));
    REQUIRE(w.run(R"(
        a = NewLobby('Alice') a:JoinGame('127.0.0.1:' .. host:GetLocalPort(), 'Alice', nil)
    )"));
    REQUIRE(w.until("a.me == '1'"));
    REQUIRE(w.run(R"(
        function GameInfo()
            return Config('/maps/two/two_scenario.lua', {
                {Human = true, OwnerID = '0', PlayerName = 'Host'},
                {Human = true, OwnerID = '1', PlayerName = 'Alice'},
            })
        end
        a:LaunchGame(GameInfo())
    )"));
    auto alice = take_launched();
    REQUIRE(w.run(R"(
        host:LaunchGame(GameInfo())
        __heard = {}
        __modules = __modules or {}
        __modules['/lua/ui/uimain.lua'] = {NoteGameSpeedChanged = function(client, speed)
            table.insert(__heard, client .. ':' .. speed)
        end}
        -- The lobby's GameSpeed, as the game's options have it
        rawset(_G, 'ScenarioInfo', {Options = {GameSpeed = 'fast'}})
    )"));

    // 'fast': fixed at +4
    REQUIRE(osc::lua::mp_attach_session(w.sim));
    // In the game, where GetSimRate answers
    game_state.transition_to(osc::GameState::GAME, nullptr);
    lua_pushstring(w.state.raw(), "__osc_game_state_mgr");
    lua_pushlightuserdata(w.state.raw(), &game_state);
    lua_rawset(w.state.raw(), LUA_REGISTRYINDEX);
    REQUIRE(w.run(R"(
        assert(GetGameSpeed() == 4, GetGameSpeed())
        assert(GetSimRate() == 4, 'the sim runs at the lockstep\'s speed')
        SetGameSpeed(7)
        assert(GetGameSpeed() == 4, 'fixed')
    )"));
    osc::lua::pump_speed_changes(w.state.raw());
    REQUIRE(w.run("assert(table.getn(__heard) == 0, 'nothing changed')"));

    // 'adjustable': a player's is taken, and heard as Moho's client
    // manager tells it
    REQUIRE(w.run("ScenarioInfo.Options.GameSpeed = 'Adjustable'"));
    REQUIRE(osc::lua::mp_attach_session(w.sim));
    REQUIRE(w.run(R"(
        assert(GetGameSpeed() == 0, GetGameSpeed())
        SetGameSpeed(3)
        assert(GetGameSpeed() == 3, GetGameSpeed())
        assert(GetSimRate() == 3, GetSimRate())
    )"));
    osc::lua::pump_speed_changes(w.state.raw());
    REQUIRE(w.run("assert(table.getn(__heard) == 1 and __heard[1] == '1:3', __heard[1])"));

    // An observer's isn't while another client plays a human army (Moho's WLD_CanAdjustSimRate)
    osc::lua::mp_net_state().source_armies[osc::lua::mp_net_state().local_source] = -1;
    REQUIRE(w.run(R"(
        SetGameSpeed(8)
        assert(GetGameSpeed() == 3, 'an observer asked')
    )"));

    // When no client controls an army (an all-AI match watched by observers),
    // adjustable speed works for the observer too.
    for (osc::i32& army : osc::lua::mp_net_state().source_armies) army = -1;
    REQUIRE(w.run(R"(
        SetGameSpeed(8)
        assert(GetGameSpeed() == 8, GetGameSpeed())
        assert(GetSimRate() == 8, GetSimRate())
    )"));
}

TEST_CASE("A desync shows uimain's dialog naming the players", "[lobby][lua]") {
    MpGuard guard;
    World w;
    auto& mp = osc::lua::mp_net_state();
    mp.clients = {{0, "Host"}, {1, "Alice"}, {2, "Bob"}};
    REQUIRE(w.run(R"(
        __modules = __modules or {}
        __modules['/lua/ui/uimain.lua'] = {ShowDesyncDialog = function(beat, names)
            __beat = beat
            __names = names
        end}
    )"));
    osc::lua::show_desyncs(w.state.raw(), 42, {2, 1});
    REQUIRE(w.run(R"(
        assert(__beat == 42, tostring(__beat))
        assert(table.getn(__names) == 2 and __names[1] == 'Bob' and __names[2] == 'Alice')
    )"));
}

TEST_CASE("A matchmaking client's EjectPlayer ejects the client with that uid (M220b)",
          "[lobby][lua]") {
    MpGuard guard;
    World w;
    // A lobby's game of two: this client (uid 10) and one with uid 42
    osc::lua::mp_begin_lobby_game(
        std::make_unique<osc::sim::LobbyGameTransport>(
            std::make_unique<osc::sim::LobbyNet>("Host", 1), osc::lua::net_lobby_clock_ms),
        0, {0, 1}, {{10, "Host"}, {42, "Alice"}}, 1);
    REQUIRE(osc::lua::mp_attach_session(w.sim));
    CHECK(osc::lua::eject_session_uid(10) == osc::lua::EjectByUid::Local);
    CHECK(osc::lua::eject_session_uid(7) == osc::lua::EjectByUid::NoSuchClient);
    CHECK(osc::lua::eject_session_uid(42) == osc::lua::EjectByUid::Ejected);
    // This client reports Alice's source dropped, as EjectSessionClient does
    CHECK(osc::lua::mp_net_state().session->ejectors(1) == std::vector<osc::u32>{0});
}

TEST_CASE("A lobby's session keeps the draws of a sim its seed booted, and seeds one booted with "
          "another",
          "[lobby][lua][rng]") {
    const bool same_seed = GENERATE(true, false);
    CAPTURE(same_seed);
    MpGuard guard;
    World w;
    w.sim.set_seed(same_seed ? 5 : 6);
    w.sim.add_army("ARMY_1", "ARMY_1");
    w.sim.add_army("ARMY_2", "ARMY_2");
    osc::sim::SimRandom expect(5);
    for (int i = 0; i < 4; ++i) {
        w.sim.random().next_u32();
        if (same_seed) {
            expect.next_u32();
        }
    }
    osc::lua::mp_begin_lobby_game(
        std::make_unique<osc::sim::LobbyGameTransport>(
            std::make_unique<osc::sim::LobbyNet>("Host", 1), osc::lua::net_lobby_clock_ms),
        0, {0, 1}, {{10, "Host"}, {42, "Alice"}}, 5);
    REQUIRE(osc::lua::mp_attach_session(w.sim));
    CHECK(w.sim.seed() == 5);
    CHECK(w.sim.random().next_u32() == expect.next_u32());
}
