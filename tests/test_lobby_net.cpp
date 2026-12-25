// The lobby's network (M218a), over the localhost loopback: FA's CLobby's
// joins, uids, names, relayed data, ejection, departures and keepalive; and
// (M218c) the launched game's frames over the same connections.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "sim/lobby_net.hpp"
#include "sim/lockstep_session.hpp"
#include "sim/manipulator.hpp"
#include "sim/shield.hpp"
#include "sim/sim_state.hpp"
#include "sim/socket_platform.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"

extern "C" {
#include <lua.h>
}

#ifndef _WIN32
#include <fcntl.h>
#include <sys/resource.h>
#endif

#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using osc::sim::LobbyEvent;
using osc::sim::LobbyNet;

namespace {

using Kind = LobbyEvent::Kind;

/// What the lobbies of the test running are over: each test runs over TCP,
/// then over reliable UDP (M220c).
osc::sim::LobbyTransport g_transport = osc::sim::LobbyTransport::Tcp;

/// A lobby and everything it has reported.
struct Side {
    LobbyNet net;
    std::vector<LobbyEvent> events;
    Side(const std::string& name, osc::u32 max = 8) : net(name, max, g_transport) {}
    bool saw(Kind kind, osc::u32 uid) const {
        for (const LobbyEvent& e : events)
            if (e.kind == kind && e.uid == uid) return true;
        return false;
    }
    const LobbyEvent* last(Kind kind) const {
        for (auto it = events.rbegin(); it != events.rend(); ++it)
            if (it->kind == kind) return &*it;
        return nullptr;
    }
};

osc::i64 now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

/// Poll every side until `done` holds, or `wait_ms` pass (loopback is
/// quick, but a loaded machine schedules late).
bool pump(const std::vector<Side*>& sides, const std::function<bool()>& done,
          osc::i64 wait_ms = 2000) {
    const osc::i64 deadline = now_ms() + wait_ms;
    while (now_ms() < deadline) {
        for (Side* s : sides) {
            auto events = s->net.poll(now_ms());
            s->events.insert(s->events.end(), events.begin(), events.end());
        }
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

std::vector<osc::u8> bytes(const std::string& s) {
    return {s.begin(), s.end()};
}

} // namespace

TEST_CASE("Players join a hosted lobby: uids, names and the peer lists (M218a)", "[lobby]") {
    g_transport = GENERATE(osc::sim::LobbyTransport::Tcp, osc::sim::LobbyTransport::Udp);
    Side host("Host");
    REQUIRE(host.net.host(0, 1234567));
    REQUIRE(host.net.hosting());
    REQUIRE(host.net.port() != 0);
    CHECK(host.net.local_uid() == 0);

    Side a("Alice");
    REQUIRE(a.net.join("127.0.0.1", host.net.port()));
    REQUIRE(pump({&host, &a}, [&] { return a.net.joined() && host.saw(Kind::PeerJoined, 1); }));
    // The first to join is uid 1; the welcome carries the host's time
    CHECK(a.net.local_uid() == 1);
    CHECK(a.net.host_uid() == 0);
    CHECK(a.net.hosted_time() == 1234567);
    CHECK(a.saw(Kind::ConnectedToHost, 1));
    REQUIRE(a.net.peers().size() == 1);
    CHECK(a.net.peers()[0].name == "Host");

    // A second, with the same name case aside: made unique
    Side b("alice");
    REQUIRE(b.net.join("127.0.0.1", host.net.port()));
    REQUIRE(pump({&host, &a, &b}, [&] { return b.net.joined() && a.saw(Kind::PeerJoined, 2); }));
    CHECK(b.net.local_uid() == 2);
    CHECK(b.net.local_name() == "alice1");
    // Everyone knows everyone else, never themselves
    CHECK(host.net.peers().size() == 2);
    CHECK(a.net.peers().size() == 2);
    CHECK(b.net.peers().size() == 2);
    CHECK(b.net.peer(1) != nullptr);
    CHECK(b.net.peer(1)->name == "Alice");
    CHECK(b.net.peer(2) == nullptr);
}

TEST_CASE("Lobby data goes to one player or everyone, through the host (M218a)", "[lobby]") {
    g_transport = GENERATE(osc::sim::LobbyTransport::Tcp, osc::sim::LobbyTransport::Udp);
    Side host("Host");
    REQUIRE(host.net.host(0, 1));
    Side a("A");
    Side b("B");
    REQUIRE(a.net.join("127.0.0.1", host.net.port()));
    REQUIRE(b.net.join("127.0.0.1", host.net.port()));
    REQUIRE(pump({&host, &a, &b}, [&] {
        return a.net.joined() && b.net.joined() && a.net.peers().size() == 2 &&
               b.net.peers().size() == 2;
    }));
    const osc::u32 ua = a.net.local_uid();
    const osc::u32 ub = b.net.local_uid();

    // A player to another: relayed, the host not told
    a.net.send(ub, bytes("psst"));
    REQUIRE(pump({&host, &a, &b}, [&] { return b.saw(Kind::Data, ua); }));
    CHECK(b.last(Kind::Data)->payload == bytes("psst"));
    CHECK(b.last(Kind::Data)->name == a.net.local_name());
    CHECK_FALSE(host.saw(Kind::Data, ua));

    // To everyone: the host and the others, not the sender
    a.net.broadcast(bytes("hello all"));
    REQUIRE(pump({&host, &a, &b}, [&] {
        return host.saw(Kind::Data, ua) && b.last(Kind::Data)->payload == bytes("hello all");
    }));
    CHECK_FALSE(a.saw(Kind::Data, ua));

    // The host to one player
    host.net.send(ub, bytes("from host"));
    REQUIRE(pump({&host, &a, &b}, [&] { return b.saw(Kind::Data, 0); }));
    CHECK(b.last(Kind::Data)->payload == bytes("from host"));
    CHECK_FALSE(a.saw(Kind::Data, 0));
}

TEST_CASE("A full lobby refuses; an ejected player and the others hear of it (M218a)", "[lobby]") {
    g_transport = GENERATE(osc::sim::LobbyTransport::Tcp, osc::sim::LobbyTransport::Udp);
    Side host("Host", 1);
    REQUIRE(host.net.host(0, 1));
    Side a("A");
    REQUIRE(a.net.join("127.0.0.1", host.net.port()));
    REQUIRE(pump({&host, &a}, [&] { return a.net.joined(); }));

    // One player allowed: the next is refused, LobbyFull
    Side late("Late");
    REQUIRE(late.net.join("127.0.0.1", host.net.port()));
    REQUIRE(pump({&host, &a, &late}, [&] { return late.last(Kind::Ejected) != nullptr; }));
    CHECK(late.last(Kind::Ejected)->reason == "LobbyFull");
    CHECK_FALSE(late.net.joined());
    CHECK(host.net.peers().size() == 1);

    // Ejected: told why; the host's list loses them
    const osc::u32 ua = a.net.local_uid();
    REQUIRE(host.net.eject(ua, "KickedByHost"));
    CHECK_FALSE(host.net.eject(99, "nobody"));
    REQUIRE(pump({&host, &a}, [&] { return a.last(Kind::Ejected) != nullptr; }));
    CHECK(a.last(Kind::Ejected)->reason == "KickedByHost");
    CHECK(host.saw(Kind::PeerLeft, ua));
    CHECK(host.net.peers().empty());
    CHECK_FALSE(a.net.joined());
}

TEST_CASE("A player leaving, and the host leaving (M218a)", "[lobby]") {
    g_transport = GENERATE(osc::sim::LobbyTransport::Tcp, osc::sim::LobbyTransport::Udp);
    auto host = std::make_unique<Side>("Host");
    REQUIRE(host->net.host(0, 1));
    Side a("A");
    auto b = std::make_unique<Side>("B");
    REQUIRE(a.net.join("127.0.0.1", host->net.port()));
    REQUIRE(b->net.join("127.0.0.1", host->net.port()));
    REQUIRE(pump({host.get(), &a, b.get()},
                 [&] { return a.net.peers().size() == 2 && b->net.peers().size() == 2; }));
    const osc::u32 ub = b->net.local_uid();

    // B goes: the host and A hear of it
    b.reset();
    REQUIRE(pump({host.get(), &a},
                 [&] { return host->saw(Kind::PeerLeft, ub) && a.saw(Kind::PeerLeft, ub); }));
    CHECK(a.last(Kind::PeerLeft)->name == "B");
    CHECK(a.net.peers().size() == 1);

    // The host goes: A's connection fails, HostLeft
    host.reset();
    REQUIRE(pump({&a}, [&] { return a.last(Kind::ConnectionFailed) != nullptr; }));
    CHECK(a.last(Kind::ConnectionFailed)->reason == "HostLeft");
    CHECK_FALSE(a.net.joined());
    CHECK(a.net.peers().empty());
}

TEST_CASE("The host survives sending to a player gone without a goodbye", "[lobby]") {
    g_transport = GENERATE(osc::sim::LobbyTransport::Tcp, osc::sim::LobbyTransport::Udp);
    Side host("Host");
    REQUIRE(host.net.host(0, 1));
    auto a = std::make_unique<Side>("A");
    REQUIRE(a->net.join("127.0.0.1", host.net.port()));
    REQUIRE(pump({&host, a.get()}, [&] { return a->net.joined(); }));
    const osc::u32 ua = a->net.local_uid();

    a.reset(); // gone without a word (a crash, a cable pulled)

    // The host sends before it reads the close: the first send draws the
    // peer's reset, and the next fails with EPIPE. On POSIX that raises
    // SIGPIPE, which by default kills the whole process. The host must
    // neither die nor keep the player.
    const std::vector<osc::u8> payload(1024, 7);
    for (int i = 0; i < 5; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        host.net.broadcast(payload);
        host.net.send_game(payload);
    }
    REQUIRE(pump({&host}, [&] { return host.saw(Kind::PeerLeft, ua); }));
    CHECK(host.net.peers().empty());
}

TEST_CASE("Joining nowhere fails; pings measure the host (M218a)", "[lobby]") {
    g_transport = GENERATE(osc::sim::LobbyTransport::Tcp, osc::sim::LobbyTransport::Udp);
    // No address at all: refused at once
    Side nowhere("Nowhere");
    REQUIRE_FALSE(nowhere.net.join("not an address", 1));

    // A port nothing listens on any more: the connection fails, HostLeft
    auto dead = std::make_unique<LobbyNet>("Dead", 8);
    REQUIRE(dead->host(0, 1));
    const osc::u16 dead_port = dead->port();
    dead.reset();
    Side lost("Lost");
    REQUIRE(lost.net.join("127.0.0.1", dead_port));
    // Windows retries a refused connect (its SYN retransmits, about two
    // seconds) before it says so; the join's own limit is the most it takes
    REQUIRE(pump(
        {&lost}, [&] { return lost.last(Kind::ConnectionFailed) != nullptr; },
        LobbyNet::kJoinTimeoutMs + 2000));
    CHECK(lost.last(Kind::ConnectionFailed)->reason == "HostLeft");

    // A joined player hears from the host at least once a second, and the
    // host from it
    Side host("Host");
    REQUIRE(host.net.host(0, 1));
    Side a("A");
    REQUIRE(a.net.join("127.0.0.1", host.net.port()));
    REQUIRE(pump({&host, &a}, [&] { return a.net.joined(); }));
    const osc::i64 start = now_ms();
    REQUIRE(pump({&host, &a}, [&] {
        const auto* h = a.net.peer(0);
        const auto* p = host.net.peer(a.net.local_uid());
        return h && p && h->last_heard_ms > start && p->last_heard_ms > start;
    }));
}

namespace {

using Frames = std::vector<std::vector<osc::u8>>;

/// The game frames `side` has had, appended to `into`; their senders to `from`.
void take(Side& side, Frames& into, std::vector<osc::u32>& from) {
    for (auto& f : side.net.take_game()) {
        into.push_back(std::move(f.bytes));
        from.push_back(f.sender);
    }
}

} // namespace

TEST_CASE("A launched game's frames reach every other player, apart from the data (M218c)",
          "[lobby]") {
    g_transport = GENERATE(osc::sim::LobbyTransport::Tcp, osc::sim::LobbyTransport::Udp);
    Side host("Host");
    REQUIRE(host.net.host(0, 1));
    Side a("Alice");
    Side b("Bob");
    REQUIRE(a.net.join("127.0.0.1", host.net.port()));
    REQUIRE(b.net.join("127.0.0.1", host.net.port()));
    REQUIRE(pump({&host, &a, &b},
                 [&] { return a.net.joined() && b.net.joined() && host.net.peers().size() == 2; }));

    a.net.send_game(bytes("a1"));
    a.net.send_game(bytes("a2"));
    host.net.send_game(bytes("h1"));
    Frames at_host;
    Frames at_a;
    Frames at_b;
    std::vector<osc::u32> to_host;
    std::vector<osc::u32> to_a;
    std::vector<osc::u32> to_b;
    REQUIRE(pump({&host, &a, &b}, [&] {
        take(host, at_host, to_host);
        take(a, at_a, to_a);
        take(b, at_b, to_b);
        return at_host.size() == 2 && at_a.size() == 1 && at_b.size() == 3;
    }));
    // A client's reach the host and, relayed, the other client, in order;
    // no one hears their own
    CHECK(at_host == Frames{bytes("a1"), bytes("a2")});
    CHECK(at_a == Frames{bytes("h1")});
    const auto a1 = std::find(at_b.begin(), at_b.end(), bytes("a1"));
    const auto a2 = std::find(at_b.begin(), at_b.end(), bytes("a2"));
    CHECK(std::count(at_b.begin(), at_b.end(), bytes("h1")) == 1);
    CHECK((a1 != at_b.end() && a2 != at_b.end() && a1 < a2));
    // Each comes with its sender's uid, the relayed ones' too
    const osc::u32 alice = a.net.local_uid();
    CHECK(to_host == std::vector<osc::u32>{alice, alice});
    CHECK(to_a == std::vector<osc::u32>{0});
    for (size_t i = 0; i < at_b.size(); ++i) CHECK(to_b[i] == (at_b[i] == bytes("h1") ? 0 : alice));
    // They aren't the scripts' data
    CHECK_FALSE(host.last(Kind::Data));
    CHECK_FALSE(a.last(Kind::Data));
    CHECK_FALSE(b.last(Kind::Data));
}

TEST_CASE("Once the game starts the host takes no more joins (M218c)", "[lobby]") {
    g_transport = GENERATE(osc::sim::LobbyTransport::Tcp, osc::sim::LobbyTransport::Udp);
    Side host("Host");
    REQUIRE(host.net.host(0, 1));
    Side a("Alice");
    REQUIRE(a.net.join("127.0.0.1", host.net.port()));
    REQUIRE(pump({&host, &a}, [&] { return a.net.joined(); }));

    host.net.stop_joining();
    CHECK(host.net.hosting()); // still the host of those joined
    Side late("Late");
    // (Windows retries a refused connect before it says so)
    if (late.net.join("127.0.0.1", host.net.port()))
        REQUIRE(pump(
            {&host, &a, &late}, [&] { return late.saw(Kind::ConnectionFailed, 0); },
            LobbyNet::kJoinTimeoutMs + 2000));
    CHECK_FALSE(late.net.joined());
    CHECK(host.net.peers().size() == 1);
    // Those joined play on
    a.net.send_game(bytes("go"));
    Frames at_host;
    std::vector<osc::u32> to_host;
    REQUIRE(pump({&host, &a}, [&] {
        take(host, at_host, to_host);
        return at_host.size() == 1;
    }));
}

TEST_CASE("A game's messages come with their senders' sources, and no one's outside it",
          "[lobby][lockstep]") {
    g_transport = GENERATE(osc::sim::LobbyTransport::Tcp, osc::sim::LobbyTransport::Udp);
    auto host = std::make_unique<LobbyNet>("Host", 8, g_transport);
    REQUIRE(host->host(0, 1));
    LobbyNet* lobby = host.get(); // polled here until the game's transport has it
    Side plays("Plays");
    Side watches("Watches"); // no part in the game
    const auto poll_until = [&](const std::function<bool()>& done) {
        const osc::i64 deadline = now_ms() + 2000;
        while (now_ms() < deadline && !done()) {
            for (LobbyNet* n : {lobby, &plays.net, &watches.net})
                if (n) n->poll(now_ms());
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return done();
    };
    REQUIRE(plays.net.join("127.0.0.1", host->port()));
    REQUIRE(poll_until([&] { return plays.net.joined(); }));
    REQUIRE(watches.net.join("127.0.0.1", host->port()));
    REQUIRE(poll_until([&] { return watches.net.joined(); }));

    lobby = nullptr;
    osc::sim::LobbyGameTransport game(std::move(host), now_ms);
    game.set_sources({{0, 1}, {plays.net.local_uid(), 0}}); // not numbered as the lobby's
    watches.net.send_game(bytes("w"));
    watches.net.poll(now_ms());
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    plays.net.send_game(bytes("p"));
    std::vector<osc::sim::NetMessage> got;
    REQUIRE(poll_until([&] {
        for (auto& m : game.receive()) got.push_back(std::move(m));
        return !got.empty();
    }));
    REQUIRE(got.size() == 1);
    CHECK(got[0].sender == 0);
    CHECK(got[0].bytes == bytes("p"));
}

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
    LuaGuard() = default;
    LuaGuard(const LuaGuard&) = delete;
    LuaGuard& operator=(const LuaGuard&) = delete;
};

osc::sim::EntityId spawn_mover(osc::sim::SimState& sim, osc::i32 army = 0) {
    auto u = std::make_unique<osc::sim::Unit>();
    u->set_army(army);
    u->set_max_speed(5.0f);
    return sim.entity_registry().register_entity(std::move(u));
}

} // namespace

TEST_CASE("Three sims play in lockstep over the lobby's connections (M218c)", "[lobby][lockstep]") {
    g_transport = GENERATE(osc::sim::LobbyTransport::Tcp, osc::sim::LobbyTransport::Udp);
    using osc::sim::LobbyGameTransport;
    using osc::sim::LockstepSession;
    using osc::sim::SimState;
    // The lobby: a host (uid 0) and two players (1, 2)
    auto host = std::make_unique<LobbyNet>("Host", 8);
    REQUIRE(host->host(0, 99));
    auto one = std::make_unique<LobbyNet>("One", 8);
    auto two = std::make_unique<LobbyNet>("Two", 8);
    // The host gives uids in the order joins reach it, so one joins before two starts
    const auto poll_until = [&](const std::function<bool()>& done) {
        const osc::i64 deadline = now_ms() + 2000;
        while (now_ms() < deadline && !done()) {
            for (LobbyNet* n : {host.get(), one.get(), two.get()}) n->poll(now_ms());
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return done();
    };
    REQUIRE(one->join("127.0.0.1", host->port()));
    REQUIRE(poll_until([&] { return one->joined() && host->peers().size() == 1; }));
    REQUIRE(two->join("127.0.0.1", host->port()));
    REQUIRE(poll_until([&] { return two->joined() && host->peers().size() == 2; }));
    REQUIRE(one->local_uid() == 1);
    REQUIRE(two->local_uid() == 2);

    // The launch: each side's connections go to its game
    host->stop_joining();
    LobbyGameTransport th(std::move(host), now_ms);
    LobbyGameTransport t1(std::move(one), now_ms);
    LobbyGameTransport t2(std::move(two), now_ms);
    LuaGuard g0;
    LuaGuard g1;
    LuaGuard g2;
    SimState s0(g0.L, nullptr);
    SimState s1(g1.L, nullptr);
    SimState s2(g2.L, nullptr);
    const osc::sim::EntityId id = spawn_mover(s0);
    REQUIRE(spawn_mover(s1) == id);
    REQUIRE(spawn_mover(s2) == id);
    const std::vector<osc::u32> sources{0, 1, 2};
    LockstepSession l0(s0, th, 0, sources);
    LockstepSession l1(s1, t1, 1, sources);
    LockstepSession l2(s2, t2, 2, sources);

    for (osc::u32 round = 0; round < 30; ++round) {
        if (round == 0) {
            // Player two's order reaches player one only through the host
            osc::sim::UnitCommand move;
            move.type = osc::sim::CommandType::Move;
            move.target_pos = {400.0f, 0.0f, 0.0f};
            l2.submit_local({id}, move, true);
        }
        for (LockstepSession* l : {&l0, &l1, &l2}) l->send_frame();
        const osc::i64 until = now_ms() + 2000;
        while (now_ms() < until &&
               (s0.tick_count() <= round || s1.tick_count() <= round || s2.tick_count() <= round)) {
            for (LockstepSession* l : {&l0, &l1, &l2}) l->receive_and_advance();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(s0.tick_count() == round + 1);
        REQUIRE(s1.tick_count() == round + 1);
        REQUIRE(s2.tick_count() == round + 1);
    }
    CHECK(s0.compute_sync_checksum() == s1.compute_sync_checksum());
    CHECK(s1.compute_sync_checksum() == s2.compute_sync_checksum());
    CHECK_FALSE((l0.desynced() || l1.desynced() || l2.desynced()));
    const auto* moved = static_cast<osc::sim::Unit*>(s1.entity_registry().find(id));
    CHECK(moved->position().x > 0.0f);
}

namespace {

/// A host and `clients` who joined it one after another, all linked to each other.
struct Meshed {
    std::unique_ptr<Side> host = std::make_unique<Side>("Host");
    std::vector<std::unique_ptr<Side>> clients;
    explicit Meshed(size_t count) {
        REQUIRE(host->net.host(0, 1));
        for (size_t i = 0; i < count; ++i) {
            auto& c = *clients.emplace_back(std::make_unique<Side>("C" + std::to_string(i + 1)));
            REQUIRE(c.net.join("127.0.0.1", host->net.port()));
            REQUIRE(pump(sides(), [&] { return c.net.joined(); }));
        }
        REQUIRE(pump(sides(), [&] { return linked(count - 1); }, 5000));
    }
    std::vector<Side*> sides() const {
        std::vector<Side*> out;
        if (host) out.push_back(host.get());
        for (const auto& c : clients) out.push_back(c.get());
        return out;
    }
    bool linked(size_t each) const {
        return std::all_of(clients.begin(), clients.end(),
                           [&](const auto& c) { return c->net.links() == each; });
    }
};

/// "0", "1", ... as frames
Frames numbered(int count) {
    Frames out;
    for (int i = 0; i < count; ++i) out.push_back(bytes(std::to_string(i)));
    return out;
}

} // namespace

TEST_CASE("The clients of a lobby link to each other", "[lobby][mesh]") {
    g_transport = GENERATE(osc::sim::LobbyTransport::Tcp, osc::sim::LobbyTransport::Udp);
    Meshed m(4);
    CHECK(m.host->net.links() == 0); // everyone's connection comes to it
    // A game's frames, over the links and from the host: each once, in order
    for (int i = 0; i < 20; ++i)
        for (Side* s : m.sides()) s->net.send_game(bytes(std::to_string(i)));
    for (Side* s : m.sides()) {
        std::map<osc::u32, Frames> got;
        REQUIRE(pump(m.sides(), [&] {
            for (auto& f : s->net.take_game()) got[f.sender].push_back(std::move(f.bytes));
            return std::count_if(got.begin(), got.end(),
                                 [](const auto& g) { return g.second.size() >= 20; }) == 4;
        }));
        CHECK(got.count(s->net.local_uid()) == 0);
        for (const auto& [from, frames] : got) CHECK(frames == numbered(20));
    }
    // A player who leaves is gone from the others' links
    const osc::u32 gone = m.clients.back()->net.local_uid();
    m.clients.pop_back();
    REQUIRE(pump(m.sides(), [&] {
        return m.linked(2) && std::all_of(m.clients.begin(), m.clients.end(), [&](const auto& c) {
                   return c->saw(Kind::PeerLeft, gone);
               });
    }));
}

TEST_CASE("A lost link costs no frames: they go through the host", "[lobby][mesh]") {
    g_transport = GENERATE(osc::sim::LobbyTransport::Tcp, osc::sim::LobbyTransport::Udp);
    // The link closed by the one that called, or by the one it called
    const size_t closer = GENERATE(0, 1);
    Meshed m(2);
    Side& a = *m.clients[0];
    Side& b = *m.clients[1];
    Frames at_a;
    Frames at_b;
    std::vector<osc::u32> from;
    for (int i = 0; i < 200; ++i) {
        a.net.send_game(bytes(std::to_string(i)));
        b.net.send_game(bytes(std::to_string(i)));
        if (i == 100) {
            m.clients[closer]->net.unlink(m.clients[1 - closer]->net.local_uid());
            // On both sides, or the other would link to it again
            m.clients[1 - closer]->net.unlink(m.clients[closer]->net.local_uid());
        }
        // Each side reads in its own time
        if (i % 3 == 0) (void)a.net.poll(now_ms());
        if (i % 5 == 0) (void)b.net.poll(now_ms());
        if (i % 7 == 0) (void)m.host->net.poll(now_ms());
    }
    REQUIRE(pump(m.sides(), [&] {
        take(a, at_a, from);
        take(b, at_b, from);
        return at_a.size() >= 200 && at_b.size() >= 200;
    }));
    CHECK(at_a == numbered(200));
    CHECK(at_b == numbered(200));
    CHECK(m.linked(0));
    // Told where the other is, it links to it again
    Side& caller = a.net.local_uid() > b.net.local_uid() ? a : b;
    Side& called = &caller == &a ? b : a;
    caller.net.connect_to_peer(called.net.local_uid(), "127.0.0.1", called.net.link_port());
    REQUIRE(pump(m.sides(), [&] { return m.linked(1); }, 5000));
    a.net.send_game(bytes("again"));
    REQUIRE(pump(m.sides(), [&] {
        take(b, at_b, from);
        return at_b.size() > 200;
    }));
    CHECK(at_b.back() == bytes("again"));
}

TEST_CASE("The players play on when the host leaves", "[lobby][mesh][lockstep]") {
    g_transport = GENERATE(osc::sim::LobbyTransport::Tcp, osc::sim::LobbyTransport::Udp);
    using osc::sim::LobbyGameTransport;
    using osc::sim::LockstepSession;
    using osc::sim::SimState;
    struct Player {
        LuaGuard lua;
        SimState sim{lua.L, nullptr};
        std::unique_ptr<LobbyGameTransport> net;
        std::unique_ptr<LockstepSession> session;
        /// As the game does, a round: the players lost are ejected, and
        /// those dropped cut off
        void round(bool send) {
            if (send) session->send_frame();
            session->receive_and_advance();
            for (const osc::u32 uid : net->take_lost()) session->eject(uid);
            for (const osc::u32 source : session->take_dropped()) net->disconnect(source);
        }
    };
    // The lobby: a host (uid 0) and three players, linked to each other
    std::vector<std::unique_ptr<LobbyNet>> lobby;
    const auto poll_until = [&](const std::function<bool()>& done) {
        const osc::i64 deadline = now_ms() + 5000;
        while (now_ms() < deadline && !done()) {
            for (const auto& n : lobby) (void)n->poll(now_ms());
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return done();
    };
    lobby.push_back(std::make_unique<LobbyNet>("Host", 8, g_transport));
    REQUIRE(lobby[0]->host(0, 99));
    for (size_t i = 1; i <= 3; ++i) {
        lobby.push_back(std::make_unique<LobbyNet>("P" + std::to_string(i), 8, g_transport));
        REQUIRE(lobby[i]->join("127.0.0.1", lobby[0]->port()));
        REQUIRE(poll_until([&] { return lobby[i]->joined(); }));
        REQUIRE(lobby[i]->local_uid() == i);
    }
    REQUIRE(poll_until([&] {
        return std::all_of(lobby.begin() + 1, lobby.end(),
                           [](const auto& n) { return n->links() == 2; });
    }));
    lobby[0]->stop_joining();
    std::vector<std::unique_ptr<Player>> players;
    osc::sim::EntityId id;
    for (auto& n : lobby) {
        auto& p = *players.emplace_back(std::make_unique<Player>());
        p.sim.set_victory_condition("sandbox");
        for (const char* army : {"ARMY_1", "ARMY_2", "ARMY_3", "ARMY_4"})
            p.sim.add_army(army, army);
        id = spawn_mover(p.sim, 2); // the third player's
        const osc::u32 uid = n->local_uid();
        p.net = std::make_unique<LobbyGameTransport>(std::move(n), now_ms);
        p.session = std::make_unique<LockstepSession>(p.sim, *p.net, uid,
                                                      std::vector<osc::u32>{0, 1, 2, 3});
    }
    // Play until every sim is at `beat`
    const auto play_to = [&](osc::u32 beat) {
        const osc::i64 until = now_ms() + 10000;
        const auto behind = [&](const auto& p) { return p->sim.beat_count() < beat; };
        while (now_ms() < until && std::any_of(players.begin(), players.end(), behind)) {
            for (const auto& p : players) p->round(p->sim.beat_count() < beat);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return std::none_of(players.begin(), players.end(), behind);
    };
    const auto agree = [&] {
        for (const auto& p : players) {
            CHECK_FALSE(p->session->desynced());
            CHECK_FALSE(p->session->ejected());
            CHECK(p->session->has_dropped(0));
        }
    };
    REQUIRE(play_to(20));

    // The host quits; the others drop it together, and play on
    players.erase(players.begin());
    REQUIRE(play_to(60));
    agree();
    for (const auto& p : players) {
        CHECK(p->sim.army_at(0)->is_defeated());
        CHECK_FALSE(p->sim.army_at(2)->is_defeated());
        CHECK(p->net->net().peers().size() == 2);
        CHECK(p->net->net().links() == 2);
    }
    // An order still reaches the others, and so does the chat
    osc::sim::UnitCommand move;
    move.type = osc::sim::CommandType::Move;
    move.target_pos = {400.0f, 0.0f, 0.0f};
    players[1]->session->submit_local({id}, move, true);
    players[1]->net->send_data(3, bytes("still here"));
    REQUIRE(play_to(90));
    agree();
    for (const auto& p : players) {
        const auto* moved = static_cast<osc::sim::Unit*>(p->sim.entity_registry().find(id));
        CHECK(moved->position().x > 0.0f);
    }
    const auto chat = players[2]->net->take_data();
    REQUIRE(chat.size() == 1);
    CHECK(chat[0].uid == 2);
    CHECK(chat[0].payload == bytes("still here"));

    // Another goes, and the last two still agree; then the last plays alone
    players.erase(players.begin());
    REQUIRE(play_to(130));
    agree();
    CHECK(players[0]->session->has_dropped(1));
    players.erase(players.begin());
    REQUIRE(play_to(170));
    CHECK(players[0]->session->has_dropped(2));
    CHECK(players[0]->net->net().peers().empty());
}

namespace {

osc::sim::net::socket_t connect_raw_tcp(osc::u16 port) {
    osc::sim::net::startup();
    const osc::sim::net::socket_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == osc::sim::net::kInvalidSocket) return osc::sim::net::kInvalidSocket;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        osc::sim::net::close_socket(s);
        return osc::sim::net::kInvalidSocket;
    }
    return s;
}

std::vector<osc::u8> build_join_frame(const std::string& name, osc::u8 protocol = 2) {
    std::vector<osc::u8> msg;
    msg.push_back(1); // Msg::Join
    const osc::u32 len = static_cast<osc::u32>(name.size());
    for (osc::u32 i = 0; i < 4; ++i) msg.push_back(static_cast<osc::u8>((len >> (8u * i)) & 0xFFu));
    msg.insert(msg.end(), name.begin(), name.end());
    msg.push_back(0); // has_uid = 0
    for (int i = 0; i < 4; ++i) msg.push_back(0);
    msg.push_back(protocol);
    for (int i = 0; i < 8; ++i) msg.push_back(0); // where it takes links: nowhere
    std::vector<osc::u8> framed;
    osc::sim::net::frame_message(framed, msg);
    return framed;
}

std::vector<osc::u8> build_game_frame(const std::string& payload) {
    std::vector<osc::u8> msg;
    msg.push_back(10);                            // Msg::Game
    for (int i = 0; i < 4; ++i) msg.push_back(0); // from (ignored by host)
    msg.push_back(1);                             // its first
    for (int i = 0; i < 3; ++i) msg.push_back(0);
    for (int i = 0; i < 4; ++i) msg.push_back(0); // to no one else
    const osc::u32 len = static_cast<osc::u32>(payload.size());
    for (osc::u32 i = 0; i < 4; ++i) msg.push_back(static_cast<osc::u8>((len >> (8u * i)) & 0xFFu));
    msg.insert(msg.end(), payload.begin(), payload.end());
    std::vector<osc::u8> framed;
    osc::sim::net::frame_message(framed, msg);
    return framed;
}

} // namespace

TEST_CASE("Pending silent TCP connection cannot join after stop_joining (2.6)",
          "[lobby][security]") {
    g_transport = osc::sim::LobbyTransport::Tcp;
    Side host("Host");
    REQUIRE(host.net.host(0, 1));
    Side alice("Alice");
    REQUIRE(alice.net.join("127.0.0.1", host.net.port()));
    REQUIRE(pump({&host, &alice}, [&] { return alice.net.joined(); }));

    // Connect a raw TCP socket before launch, let the host accept it, and stay silent.
    const osc::sim::net::socket_t lurker = connect_raw_tcp(host.net.port());
    REQUIRE(lurker != osc::sim::net::kInvalidSocket);
    host.net.poll(now_ms());

    // Launch closes both the listener and all pending unjoined connections.
    host.net.stop_joining();
    REQUIRE(host.net.peers().size() == 1);

    // Sending Join + Game afterwards must never admit the lurker or deliver game frames.
    const auto join_msg = build_join_frame("Lurker");
    const auto game_msg = build_game_frame("forged");
    (void)osc::sim::net::send_all(lurker, join_msg.data(), join_msg.size());
    (void)osc::sim::net::send_all(lurker, game_msg.data(), game_msg.size());
    for (int i = 0; i < 10; ++i) {
        host.net.poll(now_ms());
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(host.net.peers().size() == 1);
    CHECK(host.net.take_game().empty());
    osc::sim::net::close_socket(lurker);
}

TEST_CASE("Slow non-reading TCP client cannot block the host thread (2.5)", "[lobby][security]") {
    g_transport = osc::sim::LobbyTransport::Tcp;
    Side host("Host");
    REQUIRE(host.net.host(0, 1));
    Side alice("Alice");
    REQUIRE(alice.net.join("127.0.0.1", host.net.port()));
    REQUIRE(pump({&host, &alice}, [&] { return alice.net.joined(); }));

    // Connect a raw TCP client that completes Join and then never reads from its socket.
    const osc::sim::net::socket_t staller = connect_raw_tcp(host.net.port());
    REQUIRE(staller != osc::sim::net::kInvalidSocket);
    const auto join_msg = build_join_frame("Staller");
    REQUIRE(osc::sim::net::send_all(staller, join_msg.data(), join_msg.size()));
    REQUIRE(pump({&host, &alice}, [&] { return host.net.peers().size() == 2; }));

    // Flood 64 KiB messages from the host: non-blocking writes must return promptly
    // and drop the stalled peer once its bounded outbound queue overflows.
    const std::vector<osc::u8> payload(65536, 0x5Au);
    const osc::i64 start = now_ms();
    bool staller_dropped = false;
    for (int i = 0; i < 200 && !staller_dropped; ++i) {
        host.net.send_game(payload);
        host.net.poll(now_ms());
        alice.net.poll(now_ms());
        (void)alice.net.take_game();
        staller_dropped = (host.net.peers().size() == 1);
    }
    const osc::i64 elapsed = now_ms() - start;
    CHECK(staller_dropped);
    CHECK(elapsed < 2000);

    // Healthy peer Alice continues receiving game traffic uninterrupted.
    host.net.send_game(bytes("still-alive"));
    Frames at_alice;
    std::vector<osc::u32> to_alice;
    REQUIRE(pump({&host, &alice}, [&] {
        take(alice, at_alice, to_alice);
        return !at_alice.empty();
    }));
    CHECK(at_alice.back() == bytes("still-alive"));
    osc::sim::net::close_socket(staller);
}

TEST_CASE("Only the player the host names can link to a client", "[lobby][mesh][security]") {
    g_transport = osc::sim::LobbyTransport::Tcp;
    Meshed m(2);
    Side& a = *m.clients[0]; // uid 1, which the other calls
    REQUIRE(a.net.link_port() != 0);
    const osc::sim::net::socket_t forger = connect_raw_tcp(a.net.link_port());
    REQUIRE(forger != osc::sim::net::kInvalidSocket);
    std::vector<osc::u8> hello;
    hello.push_back(13); // Msg::LinkHello
    hello.push_back(2);  // as uid 2
    for (int i = 0; i < 3; ++i) hello.push_back(0);
    for (int i = 0; i < 8; ++i) hello.push_back(0x55); // not the pair's key
    std::vector<osc::u8> framed;
    osc::sim::net::frame_message(framed, hello);
    REQUIRE(osc::sim::net::send_all(forger, framed.data(), framed.size()));
    const auto game = build_game_frame("forged");
    (void)osc::sim::net::send_all(forger, game.data(), game.size());
    for (int i = 0; i < 20; ++i) {
        for (Side* s : m.sides()) (void)s->net.poll(now_ms());
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(a.net.take_game().empty());
    // The link that was there stands
    CHECK(m.linked(1));
    m.clients[1]->net.send_game(bytes("mine"));
    Frames got;
    std::vector<osc::u32> from;
    REQUIRE(pump(m.sides(), [&] {
        take(a, got, from);
        return !got.empty();
    }));
    CHECK(got == Frames{bytes("mine")});
    osc::sim::net::close_socket(forger);
}

TEST_CASE("A player of another version is told so", "[lobby]") {
    g_transport = osc::sim::LobbyTransport::Tcp;
    Side host("Host");
    REQUIRE(host.net.host(0, 1));
    const osc::sim::net::socket_t old = connect_raw_tcp(host.net.port());
    REQUIRE(old != osc::sim::net::kInvalidSocket);
    const auto join = build_join_frame("Old", 1);
    REQUIRE(osc::sim::net::send_all(old, join.data(), join.size()));
    std::vector<osc::u8> answer;
    osc::sim::net::set_blocking(old, false);
    REQUIRE(pump({&host}, [&] {
        osc::u8 tmp[256];
        const auto n = recv(old, reinterpret_cast<char*>(tmp), sizeof(tmp), 0);
        if (n > 0) answer.insert(answer.end(), tmp, tmp + n);
        return n == 0; // and then its connection is closed
    }));
    const std::string text(answer.begin(), answer.end());
    CHECK(text.find("WrongVersion") != std::string::npos);
    CHECK(host.net.peers().empty());
    osc::sim::net::close_socket(old);
}

TEST_CASE("Those who connect and never join make way for a player", "[lobby][security]") {
    g_transport = osc::sim::LobbyTransport::Tcp;
    Side host("Host");
    REQUIRE(host.net.host(0, 1));
    // Whether the host has closed `s`
    const auto closed = [](osc::sim::net::socket_t s) {
        char byte = 0;
        const auto n = recv(s, &byte, 1, 0);
        return n == 0 || (n < 0 && !osc::sim::net::would_block());
    };
    std::vector<osc::sim::net::socket_t> silent;
    const auto open = [&] {
        return std::count_if(silent.begin(), silent.end(), [&](auto s) { return !closed(s); });
    };
    for (size_t i = 0; i < 3 * LobbyNet::kMaxStrangersFrom; ++i) {
        const auto s = connect_raw_tcp(host.net.port());
        REQUIRE(s != osc::sim::net::kInvalidSocket);
        osc::sim::net::set_blocking(s, false);
        silent.push_back(s);
        (void)host.net.poll(now_ms());
    }
    // So many from one address are kept, the newest
    const auto most = static_cast<std::ptrdiff_t>(LobbyNet::kMaxStrangersFrom);
    REQUIRE(pump({&host}, [&] { return open() == most; }));
    CHECK(closed(silent.front()));
    CHECK_FALSE(closed(silent.back()));
    // A player joins all the same
    Side a("Alice");
    REQUIRE(a.net.join("127.0.0.1", host.net.port()));
    REQUIRE(pump({&host, &a}, [&] { return a.net.joined(); }));
    // The silent ones are closed in time, the player is not
    (void)host.net.poll(now_ms() + LobbyNet::kJoinTimeoutMs + 1000);
    REQUIRE(pump({&host, &a}, [&] { return open() == 0; }));
    CHECK(host.net.peers().size() == 1);
    CHECK(a.net.joined());
    for (const auto s : silent) osc::sim::net::close_socket(s);
}

TEST_CASE("Game messages waiting for a game are bounded", "[lobby][security]") {
    g_transport = GENERATE(osc::sim::LobbyTransport::Tcp, osc::sim::LobbyTransport::Udp);
    Meshed m(2);
    Side& host = *m.host;
    Side& alice = *m.clients[0];
    Side& bob = *m.clients[1];
    const std::vector<Side*> all = m.sides();
    const osc::u32 alice_uid = alice.net.local_uid();
    const osc::u32 bob_uid = bob.net.local_uid();
    const auto send_frames = [](Side& from, int count) {
        for (int i = 0; i < count; ++i) {
            from.net.send_game(bytes("frame"));
        }
    };

    SECTION("a faster peer's frames wait for the game") {
        send_frames(alice, 1000);
        alice.net.broadcast(bytes("sent"));
        send_frames(host, 1000);
        host.net.broadcast(bytes("sent"));
        REQUIRE(pump(
            all, [&] { return host.saw(Kind::Data, alice_uid) && alice.saw(Kind::Data, 0); },
            10000));
        CHECK(host.net.take_game().size() == 1000);
        CHECK(alice.net.take_game().size() == 1000);
        CHECK(host.net.peers().size() == 2);
        CHECK(alice.net.joined());
    }
    SECTION("the host cuts off a peer that sends too many") {
        send_frames(alice, 3000);
        CHECK(pump(all, [&] { return host.saw(Kind::PeerLeft, alice_uid); }, 10000));
        CHECK(host.net.take_game().size() == 1024);
        CHECK(bob.net.joined());
    }
    SECTION("or too many bytes") {
        const std::vector<osc::u8> big(1u << 20, 0x5A);
        for (int i = 0; i < 24 && !host.saw(Kind::PeerLeft, alice_uid); ++i) {
            alice.net.send_game(big);
            REQUIRE(pump(
                all,
                [&] { return !bob.net.take_game().empty() || host.saw(Kind::PeerLeft, alice_uid); },
                10000));
        }
        CHECK(host.saw(Kind::PeerLeft, alice_uid));
        CHECK(host.net.take_game().size() == 16);
    }
    SECTION("a client bounds what its host sends") {
        send_frames(host, 3000);
        CHECK(pump(all, [&] { return alice.saw(Kind::ConnectionFailed, 0); }, 10000));
        CHECK(alice.net.take_game().size() == 1024);
    }
    SECTION("and what the host relays from each player, keeping the host") {
        alice.net.unlink(bob_uid);
        bob.net.unlink(alice_uid);
        REQUIRE(pump(all, [&] { return m.linked(0); }));
        size_t at_host = 0;
        for (int batch = 1; batch <= 30; ++batch) {
            send_frames(bob, 100);
            REQUIRE(pump(
                all,
                [&] {
                    at_host += host.net.take_game().size();
                    return at_host == static_cast<size_t>(batch) * 100;
                },
                10000));
        }
        bob.net.broadcast(bytes("sent"));
        REQUIRE(pump(all, [&] { return alice.saw(Kind::Data, bob_uid); }, 10000));
        CHECK(alice.net.take_game().size() == 1024);
        CHECK(alice.net.joined());
        CHECK(alice.net.peers().size() == 2);
    }
}

#ifndef _WIN32
TEST_CASE("A lobby's sockets may be numbered past select's sets", "[lobby][security]") {
    g_transport = osc::sim::LobbyTransport::Tcp;
    rlimit before{};
    REQUIRE(getrlimit(RLIMIT_NOFILE, &before) == 0);
    rlimit raised = before;
    raised.rlim_cur = std::max<rlim_t>(before.rlim_cur, FD_SETSIZE + 64);
    if (before.rlim_max < raised.rlim_cur) {
        SKIP("the descriptor limit can't be raised");
    }
    REQUIRE(setrlimit(RLIMIT_NOFILE, &raised) == 0);
    std::vector<int> held;
    while (held.empty() || held.back() < FD_SETSIZE) {
        const int fd = open("/dev/null", O_RDONLY);
        REQUIRE(fd >= 0);
        held.push_back(fd);
    }
    {
        Side host("Host");
        REQUIRE(host.net.host(0, 1));
        Side alice("Alice");
        REQUIRE(alice.net.join("127.0.0.1", host.net.port()));
        REQUIRE(pump({&host, &alice}, [&] { return alice.net.joined(); }));
        alice.net.broadcast(bytes("high"));
        CHECK(pump({&host, &alice}, [&] { return host.saw(Kind::Data, 1); }));
    }
    for (const int fd : held) {
        close(fd);
    }
    CHECK(setrlimit(RLIMIT_NOFILE, &before) == 0);
}
#endif
