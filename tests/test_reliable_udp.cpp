// Reliable, ordered byte streams over UDP (M220c): over a network that
// loses, duplicates and reorders datagrams (seeded, so each run is the
// same), and over the loopback's real UDP sockets.

#include <catch2/catch_test_macros.hpp>

#include "sim/reliable_udp.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <thread>
#include <utility>
#include <vector>

using osc::i64;
using osc::u32;
using osc::u8;
using osc::sim::DatagramPort;
using osc::sim::ReliableUdp;
using osc::sim::UdpAddress;
using State = ReliableUdp::State;

namespace {

std::optional<u32> data_segment(const std::vector<u8>& d) {
    if (d.size() < 22 || d[1] != 3) {
        return std::nullopt;
    }
    u32 v = 0;
    for (int i = 0; i < 4; ++i) {
        v |= static_cast<u32>(d[10 + i]) << (8 * i);
    }
    return v;
}

/// An in-memory network: each datagram may be lost, sent twice, or held up
/// to `delay` ms (so they come out of order).
struct Network {
    // A fixed seed on purpose: every run loses and reorders the same datagrams
    // NOLINTNEXTLINE(bugprone-random-generator-seed)
    std::mt19937 rng{2026};
    double loss = 0.0;
    double twice = 0.0;
    i64 delay = 0;
    i64 latency = 0;
    /// A socket's receive buffer, in datagrams (0: no bound)
    size_t room = 0;
    size_t overflowed = 0;
    i64 now = 0;
    struct Flying {
        i64 at;
        UdpAddress from, to;
        std::vector<u8> d;
    };
    std::vector<Flying> flying;
    std::map<UdpAddress, std::vector<std::pair<UdpAddress, std::vector<u8>>>> inbox;
    size_t sent = 0;
    /// Data datagrams sent, and those sent again (by sender and segment)
    size_t data = 0;
    size_t resent = 0;
    /// Goodbyes still to be lost, whatever `loss` says
    int lose_byes = 0;
    std::map<std::pair<UdpAddress, u32>, int> segments;
    std::map<std::pair<UdpAddress, u32>, std::vector<i64>> sent_at;
    std::map<UdpAddress, size_t> bytes_from;
    std::map<UdpAddress, size_t> acks_from;
    std::map<UdpAddress, std::vector<u8>> last_from;
    /// Data segments lost once, whatever `loss` says
    std::set<std::pair<UdpAddress, u32>> lose;

    void send(const UdpAddress& from, const UdpAddress& to, const std::vector<u8>& d) {
        ++sent;
        bytes_from[from] += d.size();
        last_from[from] = d;
        if (d.size() >= 6 && d[1] == 4) {
            ++acks_from[from];
        }
        if (d.size() >= 6 && d[1] == 5 && lose_byes > 0) {
            --lose_byes;
            return;
        }
        if (const auto seq = data_segment(d)) {
            ++data;
            if (segments[{from, *seq}]++ > 0) ++resent;
            sent_at[{from, *seq}].push_back(now);
            if (lose.erase({from, *seq}) > 0) {
                return;
            }
        }
        std::uniform_real_distribution<double> p(0.0, 1.0);
        std::uniform_int_distribution<i64> wait(0, delay);
        if (p(rng) < loss) return;
        flying.push_back({now + latency + wait(rng), from, to, d});
        if (p(rng) < twice) flying.push_back({now + latency + wait(rng), from, to, d});
    }
    void deliver() {
        std::vector<Flying> later;
        for (auto& f : flying) {
            if (f.at > now) {
                later.push_back(std::move(f));
            } else if (room != 0 && inbox[f.to].size() >= room) {
                ++overflowed;
            } else {
                inbox[f.to].emplace_back(f.from, std::move(f.d));
            }
        }
        flying = std::move(later);
    }
};

struct Port : DatagramPort {
    Network& net;
    UdpAddress me;
    Port(Network& n, UdpAddress a) : net(n), me(a) {}
    void send_to(const UdpAddress& to, const std::vector<u8>& d) override { net.send(me, to, d); }
    std::vector<std::pair<UdpAddress, std::vector<u8>>> receive() override {
        net.deliver();
        return std::exchange(net.inbox[me], {});
    }
};

const UdpAddress kHost{0x7f000001, 6112};
const UdpAddress kJoiner{0x7f000001, 6113};

/// Two sides on one network: a host listening, a joiner connecting to it.
struct Pair {
    Network net;
    Port host_port{net, kHost}, joiner_port{net, kJoiner};
    ReliableUdp host{host_port}, joiner{joiner_port};
    u32 to_host = 0;   ///< the joiner's stream
    u32 to_joiner = 0; ///< the host's
    Pair() { host.listen(true); }
    /// Pump both, 10 ms a step, `steps` times or until `done`.
    template <typename Done> bool run(int steps, Done done) {
        for (int i = 0; i < steps; ++i) {
            net.now += 10;
            host.pump(net.now);
            joiner.pump(net.now);
            for (u32 id : host.take_accepted()) to_joiner = id;
            if (done()) return true;
        }
        return false;
    }
    bool open() {
        to_host = joiner.connect(kHost, net.now);
        return run(2000, [&] {
            return joiner.state(to_host) == State::Open && to_joiner != 0 &&
                   host.state(to_joiner) == State::Open;
        });
    }
};

std::vector<u8> bytes(size_t n, u32 seed) {
    std::mt19937 rng(seed);
    std::vector<u8> out(n);
    for (u8& b : out) b = static_cast<u8>(rng());
    return out;
}

/// Send `a` one way and `b` the other, in pieces, and see each arrive whole.
void exchange(Pair& p, const std::vector<u8>& a, const std::vector<u8>& b) {
    for (size_t at = 0; at < a.size(); at += 3000)
        REQUIRE(p.joiner.send(p.to_host, a.data() + at, std::min<size_t>(3000, a.size() - at)));
    for (size_t at = 0; at < b.size(); at += 700)
        REQUIRE(p.host.send(p.to_joiner, b.data() + at, std::min<size_t>(700, b.size() - at)));
    std::vector<u8> got_a, got_b;
    REQUIRE(p.run(20000, [&] {
        const auto x = p.host.take_received(p.to_joiner);
        got_a.insert(got_a.end(), x.begin(), x.end());
        const auto y = p.joiner.take_received(p.to_host);
        got_b.insert(got_b.end(), y.begin(), y.end());
        return got_a.size() >= a.size() && got_b.size() >= b.size();
    }));
    CHECK(got_a == a);
    CHECK(got_b == b);
}

} // namespace

TEST_CASE("A reliable UDP stream carries bytes both ways, whole and in order (M220c)", "[udp]") {
    Pair p;
    REQUIRE(p.open());
    CHECK(p.host.address(p.to_joiner) == kJoiner);
    CHECK(p.joiner.address(p.to_host) == kHost);
    exchange(p, bytes(200000, 1), bytes(50000, 2));
}

TEST_CASE("A reliable UDP stream's acknowledgements ride on its data: nothing is resent on a "
          "clean network (M220c)",
          "[udp]") {
    // A lockstep's traffic: a small message each way every pump, for two
    // seconds. Each side's segments are acknowledged by the other's data,
    // before any waits long enough to go again.
    Pair p;
    REQUIRE(p.open());
    const std::vector<u8> frame(40, 7);
    size_t got_host = 0, got_joiner = 0;
    REQUIRE_FALSE(p.run(200, [&] {
        REQUIRE(p.joiner.send(p.to_host, frame.data(), frame.size()));
        REQUIRE(p.host.send(p.to_joiner, frame.data(), frame.size()));
        got_host += p.host.take_received(p.to_joiner).size();
        got_joiner += p.joiner.take_received(p.to_host).size();
        return false;
    }));
    p.net.now += ReliableUdp::kSendDelayMs;
    p.host.pump(p.net.now);
    p.joiner.pump(p.net.now);
    CHECK(p.net.data >= 400);
    CHECK(p.net.resent == 0);
    CHECK(got_host >= 190 * frame.size());
    CHECK(got_joiner >= 190 * frame.size());
}

TEST_CASE("A reliable UDP stream holds less than a segment for the send delay, and sends a "
          "segment's worth at once",
          "[udp]") {
    Pair p;
    REQUIRE(p.open());
    const size_t before = p.net.data;
    const std::vector<u8> few{1, 2, 3};
    REQUIRE(p.joiner.send(p.to_host, few.data(), few.size()));
    REQUIRE(p.joiner.send(p.to_host, few.data(), few.size()));
    const i64 sent = p.net.now;
    p.net.now = sent + ReliableUdp::kSendDelayMs - 1;
    p.joiner.pump(p.net.now);
    CHECK(p.net.data == before);
    p.net.now = sent + ReliableUdp::kSendDelayMs;
    p.joiner.pump(p.net.now);
    CHECK(p.net.data == before + 1);
    const std::vector<u8> full(ReliableUdp::kSegmentBytes, 7);
    REQUIRE(p.joiner.send(p.to_host, full.data(), full.size()));
    CHECK(p.net.data == before + 2);
    std::vector<u8> got;
    REQUIRE(p.run(100, [&] {
        const auto x = p.host.take_received(p.to_joiner);
        got.insert(got.end(), x.begin(), x.end());
        return got.size() == 2 * few.size() + full.size();
    }));
}

TEST_CASE("An acknowledgement waits the acknowledgement delay, for data to ride on, whatever "
          "came",
          "[udp]") {
    Pair p;
    REQUIRE(p.open());
    const std::vector<u8> full(ReliableUdp::kSegmentBytes, 7);
    const auto acks_after = [&](i64 from, i64 ms) {
        const size_t before = p.net.acks_from[kHost];
        for (i64 at = from + 1; at <= from + ms; ++at) {
            p.net.now = at;
            p.host.pump(p.net.now);
        }
        return p.net.acks_from[kHost] - before;
    };
    SECTION("a segment in order") {
        REQUIRE(p.joiner.send(p.to_host, full.data(), full.size()));
        const i64 at = p.net.now;
        CHECK(acks_after(at, ReliableUdp::kAckDelayMs) == 0);
        CHECK(acks_after(at + ReliableUdp::kAckDelayMs, 1) == 1);
    }
    SECTION("one come early") {
        p.net.lose.insert({kJoiner, 0});
        REQUIRE(p.joiner.send(p.to_host, full.data(), full.size()));
        REQUIRE(p.joiner.send(p.to_host, full.data(), full.size()));
        const i64 at = p.net.now;
        CHECK(acks_after(at, ReliableUdp::kAckDelayMs) == 0);
        CHECK(acks_after(at + ReliableUdp::kAckDelayMs, 1) == 1);
    }
    SECTION("and data of the side's own carries it") {
        REQUIRE(p.joiner.send(p.to_host, full.data(), full.size()));
        const i64 at = p.net.now;
        CHECK(acks_after(at, 1) == 0);
        REQUIRE(p.host.send(p.to_joiner, full.data(), full.size()));
        CHECK(acks_after(at + 1, 20) == 0);
    }
}

TEST_CASE("A reliable UDP stream survives loss, duplicates and reordering (M220c)", "[udp]") {
    Pair p;
    p.net.loss = 0.3;
    p.net.twice = 0.1;
    p.net.delay = 60;
    REQUIRE(p.open());
    exchange(p, bytes(300000, 3), bytes(120000, 4));
    // It took more datagrams than a clean network would: they were resent
    CHECK(p.net.sent > (300000 + 120000) / ReliableUdp::kSegmentBytes);
}

TEST_CASE("A segment goes again only when its resend time comes, whatever acknowledgements say",
          "[udp]") {
    Pair p;
    REQUIRE(p.open());
    const std::vector<u8> full(ReliableUdp::kSegmentBytes, 7);
    const i64 from = p.net.now;
    const auto pump_to = [&](i64 at) {
        while (p.net.now < at) {
            ++p.net.now;
            p.joiner.pump(p.net.now);
            p.host.pump(p.net.now);
        }
    };
    SECTION("the peer's data, sent before it had the segment") {
        REQUIRE(p.joiner.send(p.to_host, full.data(), full.size()));
        const std::vector<u8> three(3 * full.size(), 8);
        REQUIRE(p.host.send(p.to_joiner, three.data(), three.size()));
        pump_to(from + 50);
        CHECK(p.net.resent == 0);
    }
    SECTION("the peer's acknowledgements of what came after a lost one") {
        p.net.lose.insert({kJoiner, 0});
        for (int i = 1; i <= 3; ++i) {
            REQUIRE(p.joiner.send(p.to_host, full.data(), full.size()));
            pump_to(from + 10 * i);
        }
        pump_to(from + 200);
        const std::vector<i64>& sent = p.net.sent_at[{kJoiner, 0}];
        REQUIRE(sent.size() >= 2);
        CHECK(sent[1] - sent[0] >= ReliableUdp::kMinResendMs);
    }
}

TEST_CASE("A segment that came past a lost one isn't sent again, and the window still counts "
          "from the lost one",
          "[udp]") {
    Pair p;
    REQUIRE(p.open());
    p.net.lose.insert({kJoiner, 0});
    const auto sent = bytes(64 * ReliableUdp::kSegmentBytes, 13);
    REQUIRE(p.joiner.send(p.to_host, sent.data(), sent.size()));
    std::vector<u8> got;
    REQUIRE(p.run(2000, [&] {
        const auto x = p.host.take_received(p.to_joiner);
        got.insert(got.end(), x.begin(), x.end());
        return got.size() == sent.size();
    }));
    CHECK(got == sent);
    CHECK(p.net.resent == 1);
    const i64 hole_again = p.net.sent_at[{kJoiner, 0}].at(1);
    CHECK(p.net.sent_at[{kJoiner, ReliableUdp::kWindow}].front() > hole_again);
}

TEST_CASE("An acknowledgement of segments not yet sent is ignored", "[udp]") {
    Pair p;
    REQUIRE(p.open());
    const std::vector<u8> full(ReliableUdp::kSegmentBytes, 7);
    REQUIRE(p.host.send(p.to_joiner, full.data(), full.size()));
    std::vector<u8> forged(p.net.last_from[kHost].begin(), p.net.last_from[kHost].begin() + 6);
    forged[1] = 4;
    forged.insert(forged.end(), {0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0});
    p.net.lose.insert({kJoiner, 0});
    REQUIRE(p.joiner.send(p.to_host, full.data(), full.size()));
    p.net.send(kHost, kJoiner, forged);
    std::vector<u8> got;
    REQUIRE(p.run(200, [&] {
        const auto x = p.host.take_received(p.to_joiner);
        got.insert(got.end(), x.begin(), x.end());
        return got.size() == full.size();
    }));
    CHECK(got == full);
}

TEST_CASE("The round trip follows a path grown longer than the resend time, resent segments "
          "timing it too",
          "[udp]") {
    Pair p;
    REQUIRE(p.open());
    REQUIRE(p.joiner.ping_ms(p.to_host) == 30);
    p.net.latency = 60;
    const auto sent = bytes(128 * ReliableUdp::kSegmentBytes, 14);
    REQUIRE(p.joiner.send(p.to_host, sent.data(), sent.size()));
    std::vector<u8> got;
    REQUIRE(p.run(2000, [&] {
        const auto x = p.host.take_received(p.to_joiner);
        got.insert(got.end(), x.begin(), x.end());
        return got.size() == sent.size();
    }));
    CHECK(got == sent);
    CHECK(p.joiner.ping_ms(p.to_host) >= 120);
    size_t again = 0;
    for (u32 seq = ReliableUdp::kWindow; seq < 128; ++seq) {
        again += p.net.sent_at[{kJoiner, seq}].size() - 1;
    }
    CHECK(again == 0);
}

TEST_CASE("A quiet stream's keepalives are answered, so its round trip follows a path that grows "
          "while it is quiet",
          "[udp]") {
    Pair p;
    REQUIRE(p.open());
    REQUIRE(p.joiner.ping_ms(p.to_host) == 30);
    p.net.latency = 100;
    REQUIRE_FALSE(p.run(1000, [] { return false; }));
    CHECK(p.joiner.ping_ms(p.to_host) >= 200);
    CHECK(p.host.ping_ms(p.to_joiner) >= 200);
}

TEST_CASE("A bulk transfer keeps to its window: a receive buffer read every pump loses nothing",
          "[udp]") {
    Pair p;
    // Linux's default receive buffer, 208 KiB, holds 92 such datagrams on the loopback
    p.net.room = 92;
    REQUIRE(p.open());
    exchange(p, bytes(1u << 20, 9), bytes(1u << 20, 10));
    CHECK(p.net.overflowed == 0);
    CHECK(p.net.resent == 0);
}

TEST_CASE("A bulk transfer is paced: past its backlog, a stream sends at its rate", "[udp]") {
    Pair p;
    REQUIRE(p.open());
    const auto big = bytes(4u << 20, 11);
    const i64 from = p.net.now;
    const size_t before = p.net.bytes_from[kJoiner];
    REQUIRE(p.joiner.send(p.to_host, big.data(), big.size()));
    std::vector<u8> got;
    i64 most_ahead = 0;
    for (int i = 0; i < 20000 && got.size() < big.size(); ++i) {
        p.net.now += 1;
        p.host.pump(p.net.now);
        p.joiner.pump(p.net.now);
        const auto x = p.host.take_received(p.to_joiner);
        got.insert(got.end(), x.begin(), x.end());
        const auto sent = static_cast<i64>(p.net.bytes_from[kJoiner] - before);
        const i64 drained = (p.net.now - from) * ReliableUdp::kSendBytesPerSecond / 1000;
        most_ahead = std::max(most_ahead, sent - drained);
    }
    CHECK(got == big);
    const i64 one_more = 2 * static_cast<i64>(ReliableUdp::kSegmentBytes);
    CHECK(most_ahead <= ReliableUdp::kMostBacklogBytes + one_more);
    const i64 at_rate_ms = static_cast<i64>(big.size()) * 1000 / ReliableUdp::kSendBytesPerSecond;
    CHECK(p.net.now - from < at_rate_ms + 500);
}

TEST_CASE("A segment no one acknowledges goes again after the round trip and a bias, doubled up "
          "to eight times, within 100 ms and a second",
          "[udp]") {
    const auto gaps = [](Pair& p, i64 for_ms) {
        p.net.loss = 1.0;
        const u8 byte = 1;
        REQUIRE(p.joiner.send(p.to_host, &byte, 1));
        const i64 until = p.net.now + for_ms;
        while (p.net.now < until) {
            p.net.now += 1;
            p.joiner.pump(p.net.now);
        }
        const std::vector<i64>& at = p.net.sent_at[{kJoiner, 0}];
        std::vector<i64> out;
        for (size_t i = 1; i < at.size(); ++i) {
            out.push_back(at[i] - at[i - 1]);
        }
        return out;
    };
    SECTION("a near peer") {
        Pair p;
        REQUIRE(p.open());
        REQUIRE(p.joiner.ping_ms(p.to_host) == 30);
        CHECK(gaps(p, 1400) == std::vector<i64>{100, 110, 220, 440, 440});
    }
    SECTION("a far one") {
        Pair p;
        p.net.latency = 150;
        REQUIRE(p.open());
        REQUIRE(p.joiner.ping_ms(p.to_host) == 610);
        CHECK(gaps(p, 3000) == std::vector<i64>{635, 1000, 1000});
    }
}

TEST_CASE("Closing a reliable UDP stream delivers what was sent, then says goodbye (M220c)",
          "[udp]") {
    // What is lost depends on the standard library's distributions too: many seeds, so that
    // every platform's runs lose the goodbye in some of them.
    for (u32 seed = 0; seed < 40; ++seed) {
        CAPTURE(seed);
        Pair p;
        p.net.rng.seed(seed);
        p.net.loss = 0.2;
        p.net.delay = 30;
        REQUIRE(p.open());
        const auto last = bytes(20000, 5);
        REQUIRE(p.host.send(p.to_joiner, last.data(), last.size()));
        p.host.close(p.to_joiner);
        CHECK(p.host.state(p.to_joiner) == State::Closing);
        CHECK_FALSE(p.host.send(p.to_joiner, last.data(), 1)); // closed here
        std::vector<u8> got;
        REQUIRE(p.run(20000, [&] {
            const auto x = p.joiner.take_received(p.to_host);
            got.insert(got.end(), x.begin(), x.end());
            return p.joiner.state(p.to_host) == State::Closed;
        }));
        const auto rest = p.joiner.take_received(p.to_host);
        got.insert(got.end(), rest.begin(), rest.end());
        CHECK(got == last);
        REQUIRE(p.run(2000, [&] { return p.host.state(p.to_joiner) == State::Closed; }));
    }
}

TEST_CASE("A goodbye that is lost is said again to a peer that sends on", "[udp]") {
    Pair p;
    REQUIRE(p.open());
    p.net.lose_byes = 2;
    p.host.close(p.to_joiner);
    REQUIRE(p.run(100, [&] { return p.host.state(p.to_joiner) == State::Closed; }));
    CHECK(p.joiner.state(p.to_host) == State::Open);
    // Its keepalives, one every two seconds, are answered: the second gets it
    REQUIRE(p.run(500, [&] { return p.joiner.state(p.to_host) == State::Closed; }));
    CHECK(p.net.lose_byes == 0);

    // One whose stream never was hears nothing, nor does a goodbye bring one
    const size_t before = p.net.sent;
    const UdpAddress stranger{0x0A000001u, 7};
    p.net.send(stranger, kHost, {0xA9, 4, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    p.net.send(kJoiner, kHost, {0xA9, 5, 1, 0, 0, 0});
    p.net.now += 10;
    p.host.pump(p.net.now);
    CHECK(p.net.sent == before + 2);
}

TEST_CASE("A reliable UDP stream waits for a quiet peer, however long (M220c)", "[udp]") {
    Pair p;
    REQUIRE(p.open());
    // The joiner stops for a minute (its process held): nothing comes from it
    const auto sent = bytes(3000, 7);
    REQUIRE(p.host.send(p.to_joiner, sent.data(), sent.size()));
    for (int i = 0; i < 600; ++i) {
        p.net.now += 100;
        p.host.pump(p.net.now);
    }
    CHECK(p.host.state(p.to_joiner) == State::Open);
    std::vector<u8> got;
    REQUIRE(p.run(2000, [&] {
        const auto x = p.joiner.take_received(p.to_host);
        got.insert(got.end(), x.begin(), x.end());
        return got.size() >= sent.size();
    }));
    CHECK(got == sent);
    CHECK(p.host.state(p.to_joiner) == State::Open);
    CHECK(p.joiner.state(p.to_host) == State::Open);
}

TEST_CASE("A stream closed here is gone once its quiet peer has been quiet too long (M220c)",
          "[udp]") {
    Pair p;
    REQUIRE(p.open());
    const auto last = bytes(100, 8);
    REQUIRE(p.host.send(p.to_joiner, last.data(), last.size()));
    p.host.close(p.to_joiner);
    // The joiner stops (a crash): no ack, no goodbye
    const i64 quiet_from = p.net.now;
    while (p.host.state(p.to_joiner) == State::Closing && p.net.now - quiet_from < 20000) {
        p.net.now += 100;
        p.host.pump(p.net.now);
    }
    CHECK(p.host.state(p.to_joiner) == State::Closed);
    CHECK(p.net.now - quiet_from > ReliableUdp::kLostMs);
    CHECK(p.net.now - quiet_from < ReliableUdp::kLostMs + 500);
}

TEST_CASE("A hello no one answers fails; one to a side not listening too (M220c)", "[udp]") {
    Pair p;
    p.host.listen(false);
    const u32 id = p.joiner.connect(kHost, p.net.now);
    REQUIRE(p.run(2000, [&] { return p.joiner.state(id) == State::Closed; }));
    CHECK(p.to_joiner == 0);
    CHECK(p.net.now > ReliableUdp::kConnectMs);
    const u32 nobody = p.joiner.connect(UdpAddress{0x7f000001, 1}, p.net.now);
    REQUIRE(p.run(2000, [&] { return p.joiner.state(nobody) == State::Closed; }));
}

TEST_CASE("A peer that starts over is a new stream; the old one's datagrams are ignored (M220c)",
          "[udp]") {
    Pair p;
    REQUIRE(p.open());
    const u32 first = p.to_joiner;
    // The joiner's process restarts at the same address: a new stream
    Port again_port(p.net, kJoiner);
    auto again = std::make_unique<ReliableUdp>(again_port);
    const u32 id = again->connect(kHost, p.net.now);
    p.to_joiner = 0;
    bool open = false;
    for (int i = 0; i < 2000 && !open; ++i) {
        p.net.now += 10;
        p.host.pump(p.net.now);
        again->pump(p.net.now);
        for (u32 a : p.host.take_accepted()) p.to_joiner = a;
        open = again->state(id) == State::Open && p.to_joiner != 0;
    }
    REQUIRE(open);
    CHECK(p.to_joiner != first);
    CHECK(p.host.state(first) == State::Closed);
    // The old stream's side sends on: the host takes none of it
    const std::vector<u8> stale{1, 2, 3};
    REQUIRE(p.joiner.send(p.to_host, stale.data(), stale.size()));
    const std::vector<u8> fresh{9, 8, 7};
    REQUIRE(again->send(id, fresh.data(), fresh.size()));
    std::vector<u8> got;
    for (int i = 0; i < 200; ++i) {
        p.net.now += 10;
        p.joiner.pump(p.net.now);
        again->pump(p.net.now);
        p.host.pump(p.net.now);
        const auto x = p.host.take_received(p.to_joiner);
        got.insert(got.end(), x.begin(), x.end());
    }
    CHECK(got == fresh);
}

TEST_CASE("Reliable UDP over the loopback's real sockets (M220c)", "[udp]") {
    osc::sim::UdpSocketPort a, b;
    REQUIRE(a.open(0));
    REQUIRE(b.open(0));
    REQUIRE(a.port() != 0);
    ReliableUdp host(a), joiner(b);
    host.listen(true);
    const auto to = UdpAddress::parse("127.0.0.1", a.port());
    REQUIRE(to);
    CHECK(to->text() == "127.0.0.1:" + std::to_string(a.port()));
    CHECK_FALSE(UdpAddress::parse("not an address", 1));
    using clock = std::chrono::steady_clock;
    const auto ms = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   clock::now().time_since_epoch())
            .count();
    };
    const u32 id = joiner.connect(*to, ms());
    u32 accepted = 0;
    const auto payload = bytes(100000, 6);
    REQUIRE(joiner.send(id, payload.data(), payload.size())); // queued while connecting
    std::vector<u8> got;
    const i64 deadline = ms() + 5000;
    while (got.size() < payload.size() && ms() < deadline) {
        host.pump(ms());
        joiner.pump(ms());
        for (u32 x : host.take_accepted()) accepted = x;
        if (accepted) {
            const auto r = host.take_received(accepted);
            got.insert(got.end(), r.begin(), r.end());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(got == payload);
    CHECK(host.address(accepted).port == b.port());
}

TEST_CASE("A bulk transfer over the loopback's real sockets isn't lost in the receive buffer",
          "[udp]") {
    struct Counted : DatagramPort {
        osc::sim::UdpSocketPort socket;
        std::map<u32, int> sends;
        size_t data = 0;
        size_t resent = 0;
        void send_to(const UdpAddress& to, const std::vector<u8>& d) override {
            if (const auto seq = data_segment(d)) {
                ++data;
                if (sends[*seq]++ > 0) {
                    ++resent;
                }
            }
            socket.send_to(to, d);
        }
        std::vector<std::pair<UdpAddress, std::vector<u8>>> receive() override {
            return socket.receive();
        }
    };
    Counted a, b;
    REQUIRE(a.socket.open(0));
    REQUIRE(b.socket.open(0));
    ReliableUdp host(a), joiner(b);
    host.listen(true);
    const auto ms = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    };
    const u32 id = joiner.connect(*UdpAddress::parse("127.0.0.1", a.socket.port()), ms());
    const auto payload = bytes(2u << 20, 12);
    REQUIRE(joiner.send(id, payload.data(), payload.size()));
    u32 accepted = 0;
    std::vector<u8> got;
    const i64 deadline = ms() + 20000;
    while (got.size() < payload.size() && ms() < deadline) {
        host.pump(ms());
        joiner.pump(ms());
        for (const u32 x : host.take_accepted()) {
            accepted = x;
        }
        if (accepted != 0) {
            const auto r = host.take_received(accepted);
            got.insert(got.end(), r.begin(), r.end());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(got == payload);
    CHECK(b.data >= payload.size() / ReliableUdp::kSegmentBytes);
    CHECK(b.resent * 20 < b.data);
}

TEST_CASE("ReliableUdp caps flood streams and stays fast with O(1) lookup", "[udp][security]") {
    Pair p;
    p.host.listen(true);
    // Flood with 2,000 peers' hellos, none of whom hears the answer (their
    // addresses aren't the sender's): none has a stream.
    for (osc::u16 port = 10000; port < 12000; ++port) {
        const UdpAddress spoof{0x0A000001u, port};
        std::vector<u8> hello{0xA9, 1, 1, 0, 0, 0};
        p.net.send(spoof, kHost, hello);
    }
    p.host.pump(p.net.now);
    CHECK(p.host.take_accepted().empty());
    // Nor does one that makes up what it should have heard.
    std::vector<u8> guess{0xA9, 1, 1, 0, 0, 0};
    guess.resize(14, 0x5A);
    p.net.send(UdpAddress{0x0A000001u, 9999}, kHost, guess);
    p.host.pump(p.net.now);
    CHECK(p.host.take_accepted().empty());
    // Many who do hear it: so many streams, and no more.
    struct Caller {
        Port port;
        ReliableUdp udp{port};
        explicit Caller(Network& net, osc::u16 at) : port(net, {0x0A000002u, at}) {}
    };
    std::vector<std::unique_ptr<Caller>> callers;
    for (osc::u16 port = 1; port <= ReliableUdp::kMaxStreams + 100; ++port) {
        callers.push_back(std::make_unique<Caller>(p.net, port));
        callers.back()->udp.connect(kHost, p.net.now);
    }
    std::vector<u32> accepted;
    for (int i = 0; i < 4; ++i) {
        p.net.now += 10;
        for (const auto& c : callers) c->udp.pump(p.net.now);
        p.host.pump(p.net.now);
        for (const u32 id : p.host.take_accepted()) accepted.push_back(id);
    }
    CHECK(accepted.size() == ReliableUdp::kMaxStreams);
    // Closing and pumping reaps closed streams so new peers can connect cleanly.
    for (u32 id : accepted) {
        p.host.close(id);
    }
    callers.clear();
    p.net.now += ReliableUdp::kLostMs + 500;
    p.host.pump(p.net.now);
    // Normal peer can now connect cleanly.
    REQUIRE(p.open());
    CHECK(p.host.state(p.to_joiner) == State::Open);
}

TEST_CASE("Closed reliable UDP streams whose peers never answer don't keep new ones out",
          "[udp][security]") {
    Pair p;
    const auto caller = [](size_t i) {
        return UdpAddress{0x0A000001u, static_cast<osc::u16>(10000 + i)};
    };
    for (size_t i = 0; i < ReliableUdp::kMaxStreams; ++i) {
        p.net.send(caller(i), kHost, {0xA9, 1, 1, 0, 0, 0});
    }
    p.host.pump(p.net.now);
    p.net.deliver();
    for (size_t i = 0; i < ReliableUdp::kMaxStreams; ++i) {
        auto& answers = p.net.inbox[caller(i)];
        REQUIRE(answers.size() == 1);
        const std::vector<u8>& asked = answers.front().second;
        REQUIRE(asked.size() == 14);
        std::vector<u8> hello{0xA9, 1, 1, 0, 0, 0};
        hello.insert(hello.end(), asked.begin() + 6, asked.end());
        answers.clear();
        p.net.send(caller(i), kHost, hello);
    }
    p.host.pump(p.net.now);
    std::vector<u32> closed;
    const u8 byte = 1;
    for (const u32 id : p.host.take_accepted()) {
        REQUIRE(p.host.send(id, &byte, 1));
        p.host.close(id);
        closed.push_back(id);
    }
    REQUIRE(closed.size() == ReliableUdp::kMaxStreams);

    p.net.send(caller(ReliableUdp::kMaxStreams - 1), kHost,
               {0xA9, 3, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 42});
    p.net.now += 10;
    p.host.pump(p.net.now);
    CHECK(p.host.take_received(closed.back()).empty());

    p.to_host = p.joiner.connect(kHost, p.net.now);
    CHECK(p.run(100, [&] { return p.to_joiner != 0 && p.joiner.state(p.to_host) == State::Open; }));
}

TEST_CASE("ReliableUdp measures RTT, recovers single dropped frames early, and ignores bad bundles",
          "[udp]") {
    // Deterministic 10ms one-way latency (20ms RTT), with a controlled one-shot drop.
    struct ControlledNet : DatagramPort {
        struct Packet {
            i64 at = 0;
            UdpAddress from, to;
            std::vector<u8> d;
        };
        i64 now = 0;
        i64 one_way_ms = 10;
        int drop_next_data = 0;
        std::vector<Packet> flying;
        std::map<UdpAddress, std::vector<std::pair<UdpAddress, std::vector<u8>>>> inbox;

        void post(const UdpAddress& from, const UdpAddress& to, const std::vector<u8>& d) {
            if (d.size() >= 6 && (d[1] == 3 || d[1] == 6) && drop_next_data > 0) {
                --drop_next_data;
                return;
            }
            flying.push_back({now + one_way_ms, from, to, d});
        }
        void deliver() {
            std::vector<Packet> keep;
            for (auto& f : flying) {
                if (f.at <= now) inbox[f.to].emplace_back(f.from, std::move(f.d));
                else keep.push_back(std::move(f));
            }
            flying = std::move(keep);
        }
        void send_to(const UdpAddress&, const std::vector<u8>&) override {}
        std::vector<std::pair<UdpAddress, std::vector<u8>>> receive() override { return {}; }
    };
    struct EndPort : DatagramPort {
        ControlledNet& net;
        UdpAddress me;
        EndPort(ControlledNet& n, UdpAddress a) : net(n), me(a) {}
        void send_to(const UdpAddress& to, const std::vector<u8>& d) override {
            net.post(me, to, d);
        }
        std::vector<std::pair<UdpAddress, std::vector<u8>>> receive() override {
            net.deliver();
            return std::exchange(net.inbox[me], {});
        }
    };

    ControlledNet net;
    EndPort hp(net, kHost), jp(net, kJoiner);
    ReliableUdp host(hp), joiner(jp);
    host.listen(true);
    const u32 to_host = joiner.connect(kHost, net.now);
    u32 to_joiner = 0;
    for (int i = 0; i < 50 && (to_joiner == 0 || joiner.state(to_host) != State::Open); ++i) {
        net.now += 5;
        host.pump(net.now);
        joiner.pump(net.now);
        for (u32 id : host.take_accepted()) to_joiner = id;
    }
    REQUIRE(to_joiner != 0);
    REQUIRE(joiner.state(to_host) == State::Open);

    // Warm up RTT measurement with a couple of clean round-trips.
    const std::vector<u8> warm(24, 0x11u);
    for (int r = 0; r < 3; ++r) {
        REQUIRE(joiner.send(to_host, warm.data(), warm.size()));
        for (int s = 0; s < 10; ++s) {
            net.now += 5;
            host.pump(net.now);
            joiner.pump(net.now);
        }
        (void)host.take_received(to_joiner);
    }
    CHECK(joiner.ping_ms(to_host) > 0);
    CHECK(joiner.ping_ms(to_host) < 100);

    // Drop the very next small lockstep frame with NO subsequent frame sent:
    // adaptive RTO on a ~20ms RTT link must recover well under the legacy 200ms floor.
    const std::vector<u8> lost_frame(32, 0x42u);
    net.drop_next_data = 1;
    const i64 sent_at = net.now;
    REQUIRE(joiner.send(to_host, lost_frame.data(), lost_frame.size()));
    std::vector<u8> got;
    while (got.size() < lost_frame.size() && net.now - sent_at < 150) {
        net.now += 5;
        host.pump(net.now);
        joiner.pump(net.now);
        const auto chunk = host.take_received(to_joiner);
        got.insert(got.end(), chunk.begin(), chunk.end());
    }
    CHECK(got == lost_frame);
    CHECK(net.now - sent_at < 150);

    // Now drop a frame when a second small frame follows 60ms later (past RTT):
    // redundant bundling delivers both frames immediately on the second frame's arrival.
    const std::vector<u8> f1(20, 0xAAu);
    const std::vector<u8> f2(20, 0xBBu);
    net.drop_next_data = 1;
    const i64 bundle_start = net.now;
    REQUIRE(joiner.send(to_host, f1.data(), f1.size()));
    for (int s = 0; s < 12; ++s) { // +60ms
        net.now += 5;
        host.pump(net.now);
        joiner.pump(net.now);
    }
    REQUIRE(joiner.send(to_host, f2.data(), f2.size()));
    std::vector<u8> bundled_got;
    while (bundled_got.size() < f1.size() + f2.size() && net.now - bundle_start < 100) {
        net.now += 5;
        host.pump(net.now);
        joiner.pump(net.now);
        const auto chunk = host.take_received(to_joiner);
        bundled_got.insert(bundled_got.end(), chunk.begin(), chunk.end());
    }
    std::vector<u8> expected = f1;
    expected.insert(expected.end(), f2.begin(), f2.end());
    CHECK(bundled_got == expected);

    // Truncated / malformed kDataBundle datagrams are ignored cleanly.
    std::vector<u8> malformed{0xA9u, 6u, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5u, 0, 0};
    net.post(kJoiner, kHost, malformed);
    net.now += 15;
    host.pump(net.now);
    CHECK(host.state(to_joiner) == State::Open);
}
