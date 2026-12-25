// Networked lobby objects (M218a): what FA's lobby scripts see of Moho's
// CLobby, over the localhost loopback. InternalCreateLobby with "UDP"; the
// methods; the callbacks the frame's pump brings.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "app/support.hpp"
#include "core/front_end_data.hpp"
#include "core/game_state.hpp"
#include "core/preferences.hpp"
#include "log_capture.hpp"
#include "lua/lobby_wire.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/mp_net_state.hpp"
#include "lua/net_lobby.hpp"
#include "lua/session_clients.hpp"
#include "lua/session_manager.hpp"
#include "sim/command_codec.hpp"
#include "sim/lan_discovery.hpp"
#include "sim/lobby_net.hpp"
#include "sim/lockstep_session.hpp"
#include "sim/net_transport.hpp"
#include "sim/sim_state.hpp"
#include "sim/replay.hpp"
#include "sim/sim_random.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/unit.hpp"
#include "sim/manipulator.hpp"
#include "sim/shield.hpp"
#include "ui/ui_control.hpp"
#include "vfs/virtual_file_system.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using osc::lua::LuaState;

namespace {

/// The scripts' side: a lobby class recording its callbacks, as retail's
/// lobbyComm.lua subclasses moho.lobby_methods.
const char* kTestComm = R"(
    TestComm = {
        Hosting = function(self) self.hosted = true end,
        ConnectionToHostEstablished = function(self, me, name, host)
            self.me, self.myname, self.host = me, name, host
        end,
        EstablishedPeers = function(self, uid, peers)
            self.established = self.established or {}
            self.established[uid] = peers
        end,
        DataReceived = function(self, data)
            self.got = self.got or {}
            table.insert(self.got, data)
        end,
        PeerDisconnected = function(self, name, id) self.left = {name, id} end,
        Ejected = function(self, reason) self.ejected = reason end,
        ConnectionFailed = function(self, reason) self.failed = reason end,
        LaunchFailed = function(self, reason) self.launch_failed = reason end,
    }
    -- As a class is: its objects find their methods through it
    TestComm.__index = TestComm
    setmetatable(TestComm, {__index = moho.lobby_methods})
    function NewLobby(name) return InternalCreateLobby(TestComm, 'UDP', 0, 8, name, nil, nil) end
    function Has(list, value)
        for _, v in list or {} do if v == value then return true end end
        return false
    end
)";

struct World {
    LuaState state;
    osc::sim::SimState sim{state.raw(), nullptr};
    osc::ui::UIControlRegistry ui_registry;
    World() {
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_ui_bindings(state, ui_registry);
        REQUIRE(state.do_string(kTestComm));
    }
    ~World() { osc::lua::close_net_lobbies(state.raw()); }
    bool run(const std::string& code) {
        auto r = state.do_string(code);
        UNSCOPED_INFO(code << (r.ok() ? std::string() : "\n" + r.error().message));
        return r.ok();
    }
    /// Pump the lobbies until `condition` (Lua) holds, or three seconds pass.
    bool until(const std::string& condition) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline) {
            osc::lua::pump_net_lobbies(state.raw(), osc::lua::net_lobby_clock_ms());
            if (!run("__done = (" + condition + ") and true or false")) return false;
            lua_getglobal(state.raw(), "__done");
            const bool done = lua_toboolean(state.raw(), -1) != 0;
            lua_pop(state.raw(), 1);
            if (done) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        UNSCOPED_INFO("timed out waiting for: " << condition);
        return false;
    }
};

} // namespace

TEST_CASE("A LAN lobby hosts and is joined, as the lobby scripts see it (M218a)", "[lobby][lua]") {
    World w;
    REQUIRE(w.run("host = NewLobby('Host') host:HostGame()"));
    // Hosting comes with the next frame's pump
    REQUIRE(w.until("host.hosted"));
    REQUIRE(w.run(R"(
        assert(host:IsHost() and host:GetLocalPlayerID() == '0')
        assert(host:GetLocalPlayerName() == 'Host')
        port = host:GetLocalPort()
        assert(type(port) == 'number' and port > 0)
        a = NewLobby('Alice')
        assert(a:IsHost(), 'no host joined yet: Moho says it is one')
        a:JoinGame('127.0.0.1:' .. port, 'Alice', nil)
    )"));
    REQUIRE(w.until("a.me ~= nil"));
    REQUIRE(w.run(R"(
        assert(a.me == '1' and a.myname == 'Alice' and a.host == '0')
        assert(not a:IsHost() and a:GetLocalPlayerID() == '1')
        local peers = host:GetPeers()
        assert(table.getn(peers) == 1, 'the host sees one player')
        local p = peers[1]
        assert(p.name == 'Alice' and p.id == '1' and p.status == 'Established')
        assert(type(p.ping) == 'number' and type(p.quiet) == 'number')
        assert(Has(p.establishedPeers, '0'), 'Alice reaches the host')
        assert(host:GetPeer('1').name == 'Alice' and host:GetPeer('7') == nil)
        -- A second Alice is made unique (JoinGame's name is the host's)
        b = NewLobby('alice')
        b:JoinGame('localhost:' .. port, 'Host', nil)
    )"));
    REQUIRE(w.until("b.me ~= nil and a.established and a.established['2'] ~= nil"));
    REQUIRE(w.run(R"(
        assert(b.me == '2' and b.myname == 'alice1', b.myname)
        -- Everyone reaches everyone (through the host)
        assert(Has(a.established['2'], '0') and Has(a.established['2'], '1'))
        assert(Has(b.established['1'], '2'))
        assert(table.getn(b:GetPeers()) == 2)
        assert(host:MakeValidPlayerName('9', 'ALICE') == 'ALICE2')
        assert(host:MakeValidGameName(string.rep('x', 40)) == string.rep('x', 32))
        -- Ids no u32 holds are no one's (a peer's data can carry any string)
        assert(host:GetPeer('99999999999999999999') == nil and host:GetPeer('4294967296') == nil)
        assert(host:GetPeer(-1) == nil and host:GetPeer('1x') == nil)
        -- (a client lists the host, uid 0: a u32 wrapped round would find it)
        assert(a:GetPeer('0').name == 'Host' and a:GetPeer('4294967296') == nil)
        host:SendData('123456789012345', {Type = 'Nobody'})
        host:EjectPeer('99999999999999999999', 'nobody')
    )"));
}

TEST_CASE("LAN lobby data, ejection, departures and failures (M218a)", "[lobby][lua]") {
    World w;
    REQUIRE(w.run("host = NewLobby('Host') host:HostGame()"));
    REQUIRE(w.until("host.hosted"));
    REQUIRE(w.run(R"(
        port = host:GetLocalPort()
        a = NewLobby('Alice') a:JoinGame('127.0.0.1:' .. port, 'Alice', nil)
        b = NewLobby('Bob') b:JoinGame('127.0.0.1:' .. port, 'Bob', nil)
    )"));
    REQUIRE(w.until("a.me ~= nil and b.me ~= nil and table.getn(a:GetPeers()) == 2"));
    REQUIRE(w.run(R"(
        assert((a.me == '1' and b.me == '2') or (a.me == '2' and b.me == '1'), a.me .. ', ' .. b.me)
    )"));

    // Data to one player, and to all: tables whole, the sender named
    REQUIRE(w.run(R"(
        a:SendData(b.me, {Type = 'SetPlayerOption', Slot = 2, Options = {Faction = 3}})
        host:BroadcastData({Type = 'Chat', Text = 'hello'})
    )"));
    REQUIRE(w.until("b.got and table.getn(b.got) == 2 and a.got and table.getn(a.got) == 1"));
    REQUIRE(w.run(R"(
        local fromA, fromHost = b.got[1], b.got[2]
        if fromA.Type ~= 'SetPlayerOption' then fromA, fromHost = fromHost, fromA end
        assert(fromA.Slot == 2 and fromA.Options.Faction == 3)
        assert(fromA.SenderID == a.me and fromA.SenderName == 'Alice')
        assert(fromHost.Text == 'hello' and fromHost.SenderID == '0' and fromHost.SenderName == 'Host')
        assert(a.got[1].Text == 'hello')
        assert(host.got == nil, 'the host sent it: not to itself')
    )"));

    // Ejected: told why; the others lose them
    REQUIRE(w.run("host:EjectPeer(b.me, 'KickedByHost')"));
    REQUIRE(w.until("b.ejected ~= nil and a.left ~= nil"));
    REQUIRE(w.run(R"(
        assert(b.ejected == 'KickedByHost')
        assert(a.left[1] == 'Bob' and a.left[2] == b.me)
        assert(table.getn(host:GetPeers()) == 1)
    )"));

    // A player leaves; then the host
    REQUIRE(w.run("a:Destroy()"));
    REQUIRE(w.until("host.left ~= nil and host.left[2] == a.me"));
    REQUIRE(w.run(R"(
        c = NewLobby('Carol') c:JoinGame('127.0.0.1:' .. port, 'Carol', nil)
    )"));
    REQUIRE(w.until("c.me ~= nil"));
    REQUIRE(w.run("host:Destroy()"));
    REQUIRE(w.until("c.failed ~= nil"));
    REQUIRE(w.run("assert(c.failed == 'HostLeft')"));

    // No address, no host: failed at the next pump
    REQUIRE(w.run("d = NewLobby('Dave') d:JoinGame('nowhere', 'Dave', nil)"));
    REQUIRE(w.until("d.failed ~= nil"));
    REQUIRE(w.run("assert(d.failed == 'HostLeft')"));

    // A config naming no scenario can't be launched: the scripts hear so
    REQUIRE(w.run(R"(
        e = NewLobby('Eve') e:HostGame() e:LaunchGame({})
        assert(e.launch_failed == '')
    )"));
}

TEST_CASE("The single-player lobby stays a loopback (M218a)", "[lobby][lua]") {
    World w;
    REQUIRE(w.run(R"(
        local sp = InternalCreateLobby(TestComm, 'None', 0, 8, 'Solo', nil, nil)
        sp:SendData('1', {Type = 'Echo'})
        assert(sp.got and sp.got[1].Type == 'Echo', 'SendData calls back at once')
        assert(sp:IsHost())
    )"));
}

TEST_CASE("The single-player lobby's launch tells its script, as a network lobby's does",
          "[lobby][lua]") {
    World w;
    REQUIRE(w.run(R"(
        local calls = {}
        LaunchSinglePlayerSession = function(config) table.insert(calls, config.tag) end
        local comm = setmetatable({GameLaunched = function(self)
            table.insert(calls, 'launched')
        end}, {__index = TestComm})
        comm.__index = comm
        local sp = InternalCreateLobby(comm, 'None', 0, 8, 'Solo', nil, nil)
        sp:LaunchGame({tag = 'session'})
        assert(calls[1] == 'session' and calls[2] == 'launched',
               'calls: ' .. tostring(calls[1]) .. ', ' .. tostring(calls[2]))
    )"));
}

TEST_CASE("The LAN's discovery finds a hosted lobby, as the LAN screen sees it (M218b)",
          "[lobby][lua][discovery]") {
    // Discovery asks the loopback, on a port no other test holds
    osc::u16 port = 0;
    {
        osc::sim::DiscoveryResponder probe;
        REQUIRE(probe.open(0));
        port = probe.port();
    }
    osc::lua::set_lan_discovery("127.0.0.1", port);
    World w;
    REQUIRE(w.run(R"(
        TestComm.GameConfigRequested = function(self)
            return {GameName = 'Test Game', HostedBy = 'Host', PlayerCount = 1,
                    Options = {ScenarioFile = '/maps/SCMP_009/SCMP_009_scenario.lua'}}
        end
        host = NewLobby('Host') host:HostGame()
        Finder = {
            GameFound = function(self, index, config) self.found = {index, config} end,
            GameUpdated = function(self, index, config) self.updated = {index, config} end,
            RemoveGame = function(self, index) self.removed = index end,
        }
        setmetatable(Finder, {__index = moho.discovery_service_methods})
        finder = InternalCreateDiscoveryService(Finder)
    )"));
    REQUIRE(w.until("finder.found ~= nil"));
    REQUIRE(w.run(R"(
        local index, config = finder.found[1], finder.found[2]
        assert(index == 0, 'the first game, at 0 (gameselect keeps games[index + 1])')
        assert(config.GameName == 'Test Game' and config.HostedBy == 'Host')
        assert(config.Options.ScenarioFile == '/maps/SCMP_009/SCMP_009_scenario.lua')
        assert(config.Address == '127.0.0.1:' .. host:GetLocalPort(), config.Address)
        assert(config.Hostname == '127.0.0.1' and config.Protocol == 'UDP')
        assert(finder:GetGameCount() == 1)
        -- Reset: each game goes, RemoveGame
        finder:Reset()
        assert(finder.removed == 0 and finder:GetGameCount() == 0)
        -- A second host on this machine can't answer (it still hosts)
        second = NewLobby('Second') second:HostGame()
        assert(second:GetLocalPort() > 0)
    )"));
    osc::lua::set_lan_discovery("255.255.255.255", osc::sim::kLanDiscoveryPort);
}

TEST_CASE("The Steam build's calls, with no Steam; ValidateIPAddress (M218b)", "[lobby][lua]") {
    World w;
    REQUIRE(w.run(R"(
        assert(IsSignedInToSteam() == false)
        InternalStartSteamDiscoveryService()
        RefreshSteamGames(false)
        assert(type(moho.steam_discovery_service_methods) == 'table')
        local S = {} setmetatable(S, {__index = moho.steam_discovery_service_methods})
        local steam = InternalCreateSteamDiscoveryService(S)
        assert(steam:GetGameCount() == 0)
        -- The LAN screen's direct connect
        assert(ValidateIPAddress('192.168.1.20:15000') == '192.168.1.20:15000')
        assert(ValidateIPAddress('localhost:6112') == '127.0.0.1:6112')
        assert(ValidateIPAddress('010.0.0.1:1') == '10.0.0.1:1')
        assert(ValidateIPAddress('256.1.1.1:15000') == nil)
        assert(ValidateIPAddress('1.2.3:15000') == nil)
        assert(ValidateIPAddress('1.2.3.4') == nil)
        assert(ValidateIPAddress('1.2.3.4:0') == nil and ValidateIPAddress('1.2.3.4:70000') == nil)
        assert(ValidateIPAddress('1.2.3.4x:5') == nil and ValidateIPAddress('') == nil)
        assert(ValidateIPAddress(' 1.2.3.4:5') == nil and ValidateIPAddress('+1.2.3.4:5') == nil)
        assert(ValidateIPAddress('1.-2.3.4:5') == nil)
        assert(ValidateIPAddress('1.2.3.4.5:6') == nil and ValidateIPAddress('1.2.3.4.:6') == nil)
        assert(ValidateIPAddress('1..2.3:4') == nil)
        assert(ValidateIPAddress('1.2.3.99999999999:5') == nil)
    )"));
}

namespace {

/// The launch's scenarios, as doscript would read them: one for two
/// players, and one with no standard configuration.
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

/// Whatever a launch left in the process-wide multiplayer state goes.
struct MpGuard {
    MpGuard() { osc::lua::mp_teardown(); }
    ~MpGuard() { osc::lua::mp_teardown(); }
    MpGuard(const MpGuard&) = delete;
    MpGuard& operator=(const MpGuard&) = delete;
};

/// The lobby transport a launch left, taken out of the multiplayer state.
std::unique_ptr<osc::sim::INetTransport> take_launched() {
    auto& mp = osc::lua::mp_net_state();
    auto t = std::move(mp.lobby_transport);
    osc::lua::mp_teardown();
    return t;
}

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

namespace {

/// gamemain.lua's ReceiveChat, as the game's interface has it loaded:
/// what came, by sender.
const char* kGameMain = R"(
    __modules = __modules or {}
    got = {}
    __modules['/lua/ui/game/gamemain.lua'] = {
        ReceiveChat = function(sender, data) table.insert(got, {sender = sender, data = data}) end,
    }
)";

} // namespace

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

TEST_CASE("A matchmaking client's uids are the lobby's players' (M220b)", "[lobby][lua]") {
    World w;
    REQUIRE(w.run(R"(
        function NewLobbyAs(name, uid)
            return InternalCreateLobby(TestComm, 'UDP', 0, 8, name, uid, nil)
        end
        host = NewLobbyAs('Host', '10') host:HostGame()
    )"));
    REQUIRE(w.until("host.hosted"));
    REQUIRE(w.run(R"(
        assert(host:GetLocalPlayerID() == '10', host:GetLocalPlayerID())
        port = host:GetLocalPort()
        -- JoinGame names the host (a matchmaking client knows it); the
        -- player keeps its own name and uid
        a = NewLobbyAs('Alice', '42')
        a:JoinGame('127.0.0.1:' .. port, 'Host', '10')
    )"));
    REQUIRE(w.until("a.me ~= nil"));
    REQUIRE(w.run(R"(
        -- One whose uid is taken is refused; one with none is numbered,
        -- past those taken
        c = NewLobbyAs('Carol', '42')
        c:JoinGame('127.0.0.1:' .. port, 'Host', '10')
        d = NewLobby('Dave')
        d:JoinGame('127.0.0.1:' .. port, 'Host', '10')
    )"));
    REQUIRE(w.until("a.me ~= nil and d.me ~= nil and c.ejected ~= nil"));
    REQUIRE(w.run(R"(
        assert(a.me == '42' and a.myname == 'Alice' and a.host == '10', a.me)
        assert(c.ejected == 'UidTaken', c.ejected)
        assert(d.me == '1', d.me)
        assert(host:GetPeer('42').name == 'Alice')
        -- Data finds the host by its uid, and a player by theirs
        a:SendData('10', {Type = 'ToHost'})
        host:SendData('42', {Type = 'ToAlice'})
    )"));
    REQUIRE(w.until("host.got ~= nil and a.got ~= nil"));
    REQUIRE(w.run(R"(
        assert(host.got[1].Type == 'ToHost' and host.got[1].SenderID == '42')
        assert(a.got[1].Type == 'ToAlice' and a.got[1].SenderID == '10')
        -- The client says Alice has gone: the host lets her go
        host:DisconnectFromPeer('42')
        a:DisconnectFromPeer('10') -- a client's: nothing
    )"));
    REQUIRE(w.until("a.ejected ~= nil and host.left ~= nil"));
    REQUIRE(w.run(R"(
        assert(a.ejected == 'Disconnected', a.ejected)
        assert(host.left[2] == '42' and host:GetPeer('42') == nil)
        assert(d.ejected == nil and host:GetPeer('1').name == 'Dave')
    )"));
}


TEST_CASE("The command line, as Moho's scripts read it (M220b)", "[lobby][lua]") {
    // FAF's client passes the lobby's options this way (/players, /team...)
    std::vector<std::string> argv{"/gpgnet", "127.0.0.1:1", "/players", "2", "/TEAM", "3", "/last"};
    World w;
    lua_pushstring(w.state.raw(), "__osc_cmdline_args");
    lua_pushlightuserdata(w.state.raw(), &argv);
    lua_rawset(w.state.raw(), LUA_REGISTRYINDEX);
    REQUIRE(w.run(R"(
        assert(HasCommandLineArg('/players') and HasCommandLineArg('/Players'), 'case aside')
        assert(not HasCommandLineArg('/nope'))
        local p = GetCommandLineArg('/players', 1)
        assert(type(p) == 'table' and table.getn(p) == 1 and p[1] == '2')
        assert(GetCommandLineArg('/team', 1)[1] == '3', 'case aside')
        -- Not there, or without as many after it: false
        assert(GetCommandLineArg('/last', 1) == false)
        assert(GetCommandLineArg('/nope', 0) == false)
        assert(table.getn(GetCommandLineArg('/last', 0)) == 0)
        -- What follows it, whatever it is
        local g = GetCommandLineArg('/gpgnet', 2)
        assert(g[1] == '127.0.0.1:1' and g[2] == '/players')
    )"));
}

TEST_CASE("A joiner is established with the host after what it sent on joining (M220b)",
          "[lobby][lua]") {
    // Retail's auto-lobby: the joiner sends its player on connecting, and the
    // host launches on EstablishedPeers once everyone's player is in. So the
    // host must hear the joiner established after its data, as Moho's does.
    World w;
    REQUIRE(w.run(R"(
        Order = {
            Hosting = function(self) self.hosted = true end,
            ConnectionToHostEstablished = function(self, me, name, host)
                self.me = me
                self:SendData(host, {Type = 'AddPlayer'})
            end,
            DataReceived = function(self, data)
                self.log = self.log or {}
                table.insert(self.log, 'data:' .. data.Type .. ':' .. data.SenderID)
            end,
            EstablishedPeers = function(self, uid, peers)
                self.log = self.log or {}
                table.insert(self.log, 'established:' .. uid)
            end,
        }
        Order.__index = Order
        setmetatable(Order, {__index = moho.lobby_methods})
        host = InternalCreateLobby(Order, 'UDP', 0, 8, 'Host', '10', nil)
        host:HostGame()
    )"));
    REQUIRE(w.until("host.hosted"));
    REQUIRE(w.run(R"(
        a = InternalCreateLobby(Order, 'UDP', 0, 8, 'Alice', '42', nil)
        a:JoinGame('127.0.0.1:' .. host:GetLocalPort(), 'Host', '10')
    )"));
    REQUIRE(w.until("host.log and table.getn(host.log) >= 3"));
    REQUIRE(w.run(R"(
        local data, last = nil, nil
        for i, entry in host.log do
            if entry == 'data:AddPlayer:42' then data = i end
            if entry == 'established:42' then last = i end
        end
        assert(data and last and data < last, table.concat(host.log, ' '))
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

TEST_CASE("A resumed lobby retains saved source ids for continued whole-game replays",
          "[lobby][lua][replay][resume]") {
    MpGuard guard;
    const auto setup = [](World& w) {
        w.sim.set_seed(1);
        w.sim.add_army("ARMY_1", "ARMY_1");
        w.sim.add_army("ARMY_2", "ARMY_2");
        REQUIRE(w.run(R"(
            ScenarioInfo = {Options = {Timeouts = 3}, ArmySetup = {
                ARMY_1 = {Human = true}, ARMY_2 = {Human = true}}}
        )"));
        w.sim.set_source_army(0, 0);
        w.sim.set_source_army(1, 1);
        w.sim.set_source_army(2, -1);   // the original observer
        w.sim.set_pause_timeouts(0, 1); // some timeouts were already used
        w.sim.set_pause_timeouts(1, 2);
        w.sim.set_pause_timeouts(2, 0);
        w.sim.begin_command_sources();
        w.sim.set_command_source(0, 0, true);
        w.sim.set_command_source(1, 1, true);
        w.sim.set_pause_holds(true);
        std::vector<osc::sim::EntityId> ids;
        for (osc::i32 army = 0; army < 2; ++army) {
            auto unit = std::make_unique<osc::sim::Unit>();
            unit->set_army(army);
            unit->set_max_speed(6.0f);
            ids.push_back(w.sim.entity_registry().register_entity(std::move(unit)));
        }
        return ids;
    };
    World original;
    const auto ids = setup(original);
    osc::lua::mp_begin_lobby_game(
        std::make_unique<osc::sim::LobbyGameTransport>(
            std::make_unique<osc::sim::LobbyNet>("Host", 1), osc::lua::net_lobby_clock_ms),
        1, {0, 1, -1}, {{42, "Alice"}, {10, "Host"}, {30, "Observer"}}, 1);
    REQUIRE(osc::lua::mp_attach_session(original.sim));
    original.sim.command_scheduler().set_lockstep(false);
    original.sim.set_pause_timeouts(0, 1);
    original.sim.set_pause_timeouts(1, 2);
    original.sim.set_recording(true);
    osc::sim::UnitCommand move;
    move.type = osc::sim::CommandType::Move;
    move.target_pos = {40, 0, 20};
    original.sim.schedule_command(0, {ids[0]}, move, true);
    for (int i = 0; i < 4; ++i) original.sim.tick();
    std::vector<osc::u8> snapshot;
    lua_settop(original.state.raw(), 0);
    const std::string saved_error = osc::sim::save_snapshot(original.sim, snapshot);
    INFO(saved_error);
    REQUIRE(saved_error.empty());
    World w;
    setup(w);
    lua_settop(w.state.raw(), 0);
    REQUIRE(osc::sim::load_snapshot(w.sim, snapshot).empty());
    w.sim.adopt_history(original.sim.recorded_replay());
    // The new lobby numbers the host first, the observer next, Alice last.
    std::vector<osc::lua::SessionClient> clients{{10, "Host"}, {30, "Observer"}, {42, "Alice"}};
    std::vector<osc::i32> armies{0, -1, 1};
    bool refused = false;
    SECTION("reordered lobby") {}
    SECTION("a new observer would change the recorded source layout") {
        clients.push_back({55, "NewObserver"});
        armies.push_back(-1);
        refused = true;
    }
    SECTION("all original players must return") {
        clients[2].name = "SomeoneElse";
        refused = true;
    }
    SECTION("duplicate player names are ambiguous") {
        clients[1].name = "Alice";
        refused = true;
    }
    osc::lua::mp_begin_lobby_game(
        std::make_unique<osc::sim::LobbyGameTransport>(
            std::make_unique<osc::sim::LobbyNet>("Host", 1), osc::lua::net_lobby_clock_ms),
        0, armies, clients, 1);
    const bool attached = osc::lua::mp_attach_session(w.sim);
    const auto& mp = osc::lua::mp_net_state();
    if (refused) {
        CHECK_FALSE(attached);
        CHECK_FALSE(mp.active());
        CHECK_FALSE(mp.resume_error.empty());
        return;
    }
    REQUIRE(attached);
    CHECK(mp.local_source == 1);
    CHECK(w.run("assert(SessionGetLocalCommandSource() == 2)"));
    CHECK(mp.all_sources == std::vector<osc::u32>{0, 1, 2});
    REQUIRE(mp.clients.size() == 3);
    CHECK(mp.clients[0].uid == 42);
    CHECK(mp.clients[1].uid == 10);
    CHECK(mp.clients[2].uid == 30);
    CHECK(mp.army_of(0) == 0);
    CHECK(mp.army_of(1) == 1);
    CHECK(mp.army_of(2) == -1);
    CHECK(mp.source_of_army(0) == 0);
    CHECK(mp.source_of_army(1) == 1);
    CHECK(w.sim.army_command_sources(0) == std::vector<osc::u32>{0});
    CHECK(w.sim.army_command_sources(1) == std::vector<osc::u32>{1});
    CHECK(w.sim.pause_timeouts(0) == 1);
    CHECK(w.sim.pause_timeouts(1) == 2);
    CHECK(w.sim.pause_timeouts(2) == 0);
    // Exercise command authority after attach, then play the entire history
    // from its original source mapping. Lockstep transport gating is tested
    // separately; here the scheduler runs without waiting on remote peers.
    w.sim.command_scheduler().set_lockstep(false);
    move.target_pos = {-20, 0, 40};
    w.sim.schedule_command(mp.local_source, {ids[1]}, move, true);
    for (int i = 0; i < 8; ++i) w.sim.tick();
    const auto& history = w.sim.recorded_replay();
    REQUIRE(history.commands.size() == 2);
    CHECK(history.commands.back().source == 1);
    World replayed;
    setup(replayed);
    osc::sim::ReplayPlayback playback(history);
    playback.start(replayed.sim);
    while (!playback.finished(replayed.sim)) {
        replayed.sim.tick();
        REQUIRE(playback.check(replayed.sim));
    }
    CHECK(replayed.sim.compute_sync_checksum() == w.sim.compute_sync_checksum());
}

namespace {

struct HubPlayer {
    World w;
    std::unique_ptr<osc::sim::INetTransport> transport;
    std::unique_ptr<osc::sim::LockstepSession> session;

    HubPlayer() {
        REQUIRE(w.run(R"(
            abandoned = ''
            ScenarioInfo = {Options = {Timeouts = 3}, ArmySetup = {
                ARMY_1 = {Human = true}, ARMY_2 = {Human = true}, ARMY_3 = {Human = true}}}
        )"));
        w.sim.set_seed(1);
        w.sim.set_victory_condition("sandbox");
        for (const char* army : {"ARMY_1", "ARMY_2", "ARMY_3"}) {
            w.sim.add_army(army, army);
        }
        w.sim.begin_command_sources();
        for (osc::u32 source = 0; source < 3; ++source) {
            const auto army = static_cast<osc::i32>(source);
            w.sim.set_command_source(army, source, true);
            REQUIRE(w.run("brain = {AbandonedByPlayer = function(self)"
                          " abandoned = abandoned .. self.name end, name = '" +
                          std::to_string(source) + "'}"));
            lua_getglobal(w.state.raw(), "brain");
            w.sim.get_army(army)->set_lua_table_ref(luaL_ref(w.state.raw(), LUA_REGISTRYINDEX));
            auto unit = std::make_unique<osc::sim::Unit>();
            unit->set_army(army);
            unit->set_max_speed(6.0f);
            w.sim.entity_registry().register_entity(std::move(unit));
        }
    }

    bool attach(osc::sim::LoopbackHub& hub, int endpoint, osc::u32 local,
                const std::vector<osc::i32>& armies,
                const std::vector<osc::lua::SessionClient>& clients) {
        osc::lua::mp_begin_lobby_game(
            std::make_unique<osc::sim::LobbyGameTransport>(
                std::make_unique<osc::sim::LobbyNet>("Host", 8), osc::lua::net_lobby_clock_ms),
            local, armies, clients, 1);
        auto& mp = osc::lua::mp_net_state();
        mp.lobby_game = nullptr;
        mp.lobby_transport = std::make_unique<osc::sim::LoopbackTransport>(hub, endpoint);
        return osc::lua::mp_attach_session(w.sim);
    }
    void take_session() {
        auto& mp = osc::lua::mp_net_state();
        transport = std::move(mp.lobby_transport);
        session = std::move(mp.session);
    }
    std::string abandoned() {
        lua_getglobal(w.state.raw(), "abandoned");
        std::string armies = lua_tostring(w.state.raw(), -1);
        lua_pop(w.state.raw(), 1);
        return armies;
    }
};

void play_rounds(const std::vector<HubPlayer*>& players, int rounds) {
    for (int round = 0; round < rounds; ++round) {
        for (HubPlayer* p : players) {
            p->session->send_frame();
        }
        for (HubPlayer* p : players) {
            p->session->receive_and_advance();
        }
    }
}

} // namespace

TEST_CASE("A network save made after a drop is resumed by the players left",
          "[lobby][lua][resume][drop]") {
    MpGuard guard;
    enum Saved { kAgreed, kEnded, kOneAgreed };
    const Saved saved = GENERATE(kAgreed, kEnded, kOneAgreed);
    CAPTURE(saved);
    HubPlayer alice, host, bob;
    osc::sim::LoopbackHub hub;
    const std::vector<osc::lua::SessionClient> all{{42, "Alice"}, {10, "Host"}, {30, "Bob"}};
    osc::u32 source = 0;
    for (HubPlayer* p : {&alice, &host, &bob}) {
        REQUIRE(p->attach(hub, hub.add_endpoint(), source++, {0, 1, 2}, all));
        p->take_session();
    }
    play_rounds({&alice, &host, &bob}, 5);
    const auto copy = [](HubPlayer& p, std::vector<osc::u8>& into) {
        lua_settop(p.w.state.raw(), 0);
        REQUIRE(osc::sim::save_snapshot(p.w.sim, into).empty());
    };
    std::vector<osc::u8> host_copy;
    std::vector<osc::u8> bob_copy;
    const osc::u32 before_drop = host.w.sim.beat_count();
    if (saved == kOneAgreed) {
        copy(host, host_copy);
    }
    REQUIRE(host.session->eject(0));
    REQUIRE(bob.session->eject(0));
    host.session->receive_and_advance();
    bob.session->receive_and_advance();
    REQUIRE(host.session->has_dropped(0));
    REQUIRE(bob.session->has_dropped(0));
    if (saved == kEnded) {
        play_rounds({&host, &bob}, 3);
    }
    REQUIRE(host.w.sim.beat_count() == bob.w.sim.beat_count());
    REQUIRE(host.abandoned() == (saved == kEnded ? "0" : ""));
    const osc::u32 saved_at = host.w.sim.beat_count();
    if (saved == kOneAgreed) {
        REQUIRE(saved_at == before_drop);
    } else {
        copy(host, host_copy);
    }
    copy(bob, bob_copy);

    HubPlayer host_again, bob_again;
    const auto restore = [](const std::vector<osc::u8>& from, HubPlayer& to) {
        lua_settop(to.w.state.raw(), 0);
        REQUIRE(osc::sim::load_snapshot(to.w.sim, from).empty());
        // As App::restored does
        to.w.sim.command_scheduler().forget_network_state();
        to.w.sim.schedule_post_load();
    };
    restore(host_copy, host_again);
    restore(bob_copy, bob_again);

    osc::sim::LoopbackHub hub2;
    for (int i = 0; i < 3; ++i) {
        hub2.add_endpoint();
    }
    if (saved == kEnded) {
        CHECK_FALSE(
            host_again.attach(hub2, 1, 0, {0, 1, 2}, {{10, "Host"}, {30, "Bob"}, {42, "Alice"}}));
    }
    const std::vector<osc::lua::SessionClient> left{{30, "Bob"}, {10, "Host"}};
    const auto& mp = osc::lua::mp_net_state();
    const bool attached = host_again.attach(hub2, 1, 1, {0, 1}, left);
    INFO(mp.resume_error);
    REQUIRE(attached);
    CHECK(mp.local_source == 1);
    CHECK(mp.all_sources == std::vector<osc::u32>{1, 2});
    CHECK(mp.army_of(0) == -1);
    CHECK(mp.army_of(1) == 1);
    CHECK(mp.army_of(2) == 2);
    CHECK(mp.source_of_army(0) == -1);
    CHECK(host_again.w.run(R"(
        local clients = GetSessionClients()
        assert(table.getn(clients) == 3)
        assert(clients[1].name == 'Alice' and not clients[1].connected, 'Alice left')
        assert(table.getn(clients[1].authorizedCommandSources) == 0, 'she commands nothing')
        assert(clients[2].name == 'Host' and clients[2]['local'])
        assert(clients[3].name == 'Bob' and clients[3].authorizedCommandSources[1] == 3)
    )"));
    host_again.take_session();
    REQUIRE(bob_again.attach(hub2, 2, 0, {0, 1}, left));
    CHECK(mp.local_source == 2);
    bob_again.take_session();

    play_rounds({&host_again, &bob_again}, 20);
    for (HubPlayer* p : {&host_again, &bob_again}) {
        CHECK(p->w.sim.beat_count() == saved_at + 20);
        CHECK(p->abandoned() == "0");
        CHECK(p->w.sim.army_command_sources(0).empty());
        CHECK_FALSE(p->session->desynced());
    }
    CHECK(host_again.w.sim.compute_sync_checksum() == bob_again.w.sim.compute_sync_checksum());
}
