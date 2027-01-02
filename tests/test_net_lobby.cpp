#include <catch2/catch_test_macros.hpp>

#include "lua/net_lobby.hpp"
#include "sim/lan_discovery.hpp"
#include "support/lobby_world.hpp"

extern "C" {
#include <lua.h>
}

#include <string>
#include <vector>

using osc::test::lobby_world::World;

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
