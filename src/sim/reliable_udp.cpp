#include "sim/reliable_udp.hpp"

#include "core/sha256.hpp"
#include "sim/socket_platform.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <deque>
#include <random>

namespace osc::sim {

using net::kInvalidSocket;
using net::socket_t;

// ── Addresses ─────────────────────────────────────────────────────────────

std::string UdpAddress::text() const {
    return std::to_string((ip >> 24) & 0xFF) + "." + std::to_string((ip >> 16) & 0xFF) + "." +
           std::to_string((ip >> 8) & 0xFF) + "." + std::to_string(ip & 0xFF) + ":" +
           std::to_string(port);
}

std::optional<UdpAddress> UdpAddress::parse(const std::string& host, u16 port) {
    net::startup();
    in_addr a{};
    if (inet_pton(AF_INET, host == "localhost" ? "127.0.0.1" : host.c_str(), &a) != 1)
        return std::nullopt;
    return UdpAddress{ntohl(a.s_addr), port};
}

// ── The socket ────────────────────────────────────────────────────────────

struct UdpSocketPort::Impl {
    socket_t fd = kInvalidSocket;
    u16 port = 0;
};

UdpSocketPort::UdpSocketPort() : impl_(std::make_unique<Impl>()) {}

UdpSocketPort::~UdpSocketPort() {
    net::close_socket(impl_->fd);
}

bool UdpSocketPort::open(u16 port) {
    net::startup();
    const socket_t s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == kInvalidSocket) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        net::close_socket(s);
        return false;
    }
    socklen_t len = sizeof(addr);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) == 0)
        impl_->port = ntohs(addr.sin_port);
    net::set_blocking(s, false);
    net::ignore_udp_resets(s); // a peer gone mustn't fail our reads (Windows)
    impl_->fd = s;
    return true;
}

u16 UdpSocketPort::port() const {
    return impl_->port;
}

void UdpSocketPort::send_to(const UdpAddress& to, const std::vector<u8>& datagram) {
    if (impl_->fd == kInvalidSocket) return;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(to.ip);
    addr.sin_port = htons(to.port);
    // A datagram that can't go now is as good as lost: the stream resends
    (void)sendto(impl_->fd, reinterpret_cast<const char*>(datagram.data()),
                 static_cast<int>(datagram.size()), net::kSendFlags,
                 reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
}

std::vector<std::pair<UdpAddress, std::vector<u8>>> UdpSocketPort::receive() {
    std::vector<std::pair<UdpAddress, std::vector<u8>>> out;
    if (impl_->fd == kInvalidSocket) return out;
    // A bound on one call's reads: a flood mustn't hold the frame
    for (int i = 0; i < 4096; ++i) {
        u8 buf[2048];
        sockaddr_in from{};
        socklen_t len = sizeof(from);
        const int n =
            static_cast<int>(recvfrom(impl_->fd, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                                      reinterpret_cast<sockaddr*>(&from), &len));
        if (n < 0) break; // nothing more (or an error: nothing to read)
        out.emplace_back(UdpAddress{ntohl(from.sin_addr.s_addr), ntohs(from.sin_port)},
                         std::vector<u8>(buf, buf + n));
    }
    return out;
}

// ── The streams ───────────────────────────────────────────────────────────

namespace {

/// Every datagram starts with this, then its type and its stream's tag.
/// serials: u16 serial, u16 serial answered (Moho's mSerialNumber, mInResponseTo);
/// acks: u32 next expected, u32 early mask (Moho's mEarlyMask).
constexpr u8 kMagic = 0xA9;
enum Type : u8 {
    kHello = 1,   ///< a joiner opening a stream; then the cookie, once it has one
    kWelcome = 2, ///< the answer
    kData = 3,    ///< serials, u32 segment, acks, bytes
    kAck = 4,     ///< serials, acks
    kBye = 5,
    kDataBundle = 6, ///< serials, acks, u8 count, {u32 seq, u16 len, bytes}...
    kCookie = 7,     ///< the answer to a hello without its cookie: u64 cookie
    kOpenWay = 8,    ///< nothing: it is for the routers between (open_way)
    kKeepAlive = 9,  ///< serials, acks
};
/// Redundant bundling caps: small lockstep frames piggyback recent unacked frames
/// so a single lost datagram recovers on the next frame instead of waiting for RTO.
constexpr size_t kBundleMaxSegmentBytes = 256;
constexpr size_t kBundleMaxRedundant = 2;
/// Moho's NetSpeeds
constexpr size_t kPingSamples = 24;
/// Moho's mKeepAliveFreqUs
constexpr i64 kKeepAliveMs = 2000;

void put_u16(std::vector<u8>& out, u16 v) {
    const u32 uv = v;
    out.push_back(static_cast<u8>(uv & 0xFFu));
    out.push_back(static_cast<u8>((uv >> 8u) & 0xFFu));
}

u16 get_u16(const std::vector<u8>& d, size_t at) {
    return static_cast<u16>(static_cast<u32>(d[at]) | (static_cast<u32>(d[at + 1]) << 8u));
}

void put_u32(std::vector<u8>& out, u32 v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<u8>(v >> (8 * i)));
}

u32 get_u32(const std::vector<u8>& d, size_t at) {
    u32 v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<u32>(d[at + i]) << (8 * i);
    return v;
}

void put_u64(std::vector<u8>& out, u64 v) {
    put_u32(out, static_cast<u32>(v));
    put_u32(out, static_cast<u32>(v >> 32));
}

u64 get_u64(const std::vector<u8>& d, size_t at) {
    return get_u32(d, at) | (static_cast<u64>(get_u32(d, at + 4)) << 32);
}

std::vector<u8> header(u8 type, u32 tag) {
    std::vector<u8> d{kMagic, type};
    put_u32(d, tag);
    return d;
}

u32 random_tag() {
    // One a thread: streams may be opened from more than one
    thread_local std::mt19937 rng{std::random_device{}()};
    u32 t = 0;
    while (t == 0) t = rng();
    return t;
}

} // namespace

struct ReliableUdp::Stream {
    UdpAddress peer;
    u32 tag = 0;
    State state = State::Connecting;
    i64 started = 0;
    i64 last_heard = 0;
    i64 last_hello = -1;
    std::optional<u64> cookie; ///< the listener's, for the next hello
    i64 last_keepalive = 0;
    // Sending: bytes not yet in a segment, and those unacknowledged
    std::vector<u8> outgoing;
    u32 next_seq = 0;
    struct Segment {
        std::vector<u8> bytes;
        i64 sent_at = 0;
        i64 due = 0;
        u32 sends = 0;
    };
    std::map<u32, Segment> unacked;
    u32 peer_expected = 0;
    u16 next_serial = 0;
    u16 in_response_to = 0;
    std::array<std::pair<u16, i64>, 128> serials_sent{};
    std::deque<i64> pings;
    i64 ping_ms = 0;
    i64 jitter_ms = 0;
    i64 backlog = 0;
    i64 backlog_at = 0;
    // Receiving: the next segment expected, those come early, and the bytes
    u32 expected = 0;
    std::map<u32, std::vector<u8>> early;
    std::vector<u8> received;
    bool ack_owed = false;
    i64 send_by = -1;

    bool accepted_pending = false;

    i64 resend_wait(u32 sent_before) const {
        const i64 wait =
            (i64{1} << std::min(sent_before, kMostResendDoublings)) * (ping_ms + kResendBiasMs);
        return std::clamp(wait, kMinResendMs, kMostResendMs);
    }

    i64 backlog_now(i64 now) const {
        return std::max<i64>(0, backlog - (now - backlog_at) * kSendBytesPerSecond / 1000);
    }
    bool may_send(i64 now) const { return backlog_now(now) <= kMostBacklogBytes; }
    void note_sent(i64 now, size_t bytes) {
        backlog = backlog_now(now) + static_cast<i64>(bytes);
        backlog_at = now;
    }

    void note_ping(i64 sample) {
        if (pings.size() == kPingSamples) {
            pings.pop_front();
        }
        pings.push_back(sample);
        std::vector<i64> sorted(pings.begin(), pings.end());
        std::sort(sorted.begin(), sorted.end());
        ping_ms = sorted[sorted.size() / 2];
        for (i64& x : sorted) {
            x = std::abs(x - ping_ms);
        }
        std::sort(sorted.begin(), sorted.end());
        jitter_ms = sorted[sorted.size() / 2];
    }

    void put_serials(std::vector<u8>& d, i64 now) {
        put_u16(d, next_serial);
        put_u16(d, in_response_to);
        serials_sent[next_serial & 0x7Fu] = {next_serial, now};
        ++next_serial;
        in_response_to = 0;
    }

    bool live() const { return state == State::Open || state == State::Closing; }

    void put_acks(std::vector<u8>& d) const {
        put_u32(d, expected);
        u32 mask = 0;
        for (const auto& [seq, bytes] : early) {
            const u32 ahead = seq - expected;
            if (ahead >= 1 && ahead <= 32) {
                mask |= 1u << (ahead - 1);
            }
        }
        put_u32(d, mask);
    }
};

ReliableUdp::ReliableUdp(DatagramPort& port) : port_(port) {
    std::random_device random;
    for (u8& b : secret_) b = static_cast<u8>(random());
}

u64 ReliableUdp::cookie(const UdpAddress& a, u32 tag) const {
    std::vector<u8> what;
    put_u32(what, a.ip);
    put_u16(what, a.port);
    put_u32(what, tag);
    const core::Sha256Digest digest =
        core::hmac_sha256(secret_.data(), secret_.size(), what.data(), what.size());
    u64 v = 0;
    for (size_t i = 0; i < sizeof(v); ++i) v |= static_cast<u64>(digest[i]) << (8 * i);
    return v;
}

void ReliableUdp::open_way(const UdpAddress& to) {
    const std::lock_guard lock(mu_);
    port_.send_to(to, header(kOpenWay, 0));
}

ReliableUdp::~ReliableUdp() {
    stop_ = true;
    if (pumper_.joinable()) pumper_.join();
    const std::lock_guard lock(mu_);
    for (auto& [id, s] : streams_)
        if (s->live()) send_control(*s, kBye);
}

void ReliableUdp::run_in_background() {
    if (pumper_.joinable()) return;
    pumper_ = std::thread([this] {
        while (!stop_) {
            const i64 now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
            {
                const std::lock_guard lock(mu_);
                pump_locked(now);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
}

void ReliableUdp::listen(bool on) {
    const std::lock_guard lock(mu_);
    listening_ = on;
}

u32 ReliableUdp::connect(const UdpAddress& to, i64 now) {
    const std::lock_guard lock(mu_);
    auto s = std::make_unique<Stream>();
    s->peer = to;
    s->tag = random_tag();
    s->state = State::Connecting;
    s->started = now;
    s->last_heard = now;
    const u32 id = next_id_++;
    addr_to_stream_[addr_key(to)] = id;
    streams_[id] = std::move(s);
    return id;
}

std::vector<u32> ReliableUdp::take_accepted() {
    const std::lock_guard lock(mu_);
    std::vector<u32> out = std::exchange(accepted_, {});
    for (u32 id : out) {
        if (Stream* s = find(id)) s->accepted_pending = false;
    }
    return out;
}

void ReliableUdp::mark_closed(u32 id, Stream& s) {
    s.state = State::Closed;
    const u64 key = addr_key(s.peer);
    if (const auto it = addr_to_stream_.find(key);
        it != addr_to_stream_.end() && it->second == id) {
        addr_to_stream_.erase(it);
    }
    if (ended_.size() >= kMaxStreams && !ended_.contains(key)) ended_.erase(ended_.begin());
    ended_[key] = s.tag;
}

void ReliableUdp::answer_ended(const UdpAddress& from, u32 tag) const {
    const auto it = ended_.find(addr_key(from));
    if (it != ended_.end() && it->second == tag) port_.send_to(from, header(kBye, tag));
}

void ReliableUdp::reap_closed_streams() {
    for (auto it = streams_.begin(); it != streams_.end();) {
        const Stream& s = *it->second;
        if (s.state == State::Closed && s.received.empty() && !s.accepted_pending) {
            const u64 key = addr_key(s.peer);
            if (const auto ait = addr_to_stream_.find(key);
                ait != addr_to_stream_.end() && ait->second == it->first) {
                addr_to_stream_.erase(ait);
            }
            it = streams_.erase(it);
        } else {
            ++it;
        }
    }
}

ReliableUdp::Stream* ReliableUdp::find(u32 id) const {
    const auto it = streams_.find(id);
    return it == streams_.end() ? nullptr : it->second.get();
}

ReliableUdp::Stream* ReliableUdp::by_address(const UdpAddress& a) const {
    const auto ait = addr_to_stream_.find(addr_key(a));
    if (ait == addr_to_stream_.end()) return nullptr;
    Stream* s = find(ait->second);
    return (s && s->state != State::Closed) ? s : nullptr;
}

void ReliableUdp::send_datagram(Stream& s, const std::vector<u8>& d) {
    port_.send_to(s.peer, d);
    s.note_sent(now_, d.size());
}

void ReliableUdp::send_control(Stream& s, u8 type) {
    std::vector<u8> d = header(type, s.tag);
    if (type == kAck || type == kKeepAlive) {
        s.put_serials(d, now_);
        s.put_acks(d);
    }
    if (type == kHello && s.cookie) put_u64(d, *s.cookie);
    send_datagram(s, d);
}

void ReliableUdp::on_datagram(const UdpAddress& from, const std::vector<u8>& d) {
    if (d.size() < 6 || d[0] != kMagic) return; // not ours
    const u8 type = d[1];
    const u32 tag = get_u32(d, 2);
    const u64 from_key = addr_key(from);
    const auto ait = addr_to_stream_.find(from_key);
    const u32 s_id = ait != addr_to_stream_.end() ? ait->second : 0;
    Stream* s = s_id ? find(s_id) : nullptr;
    if (s && s->state == State::Closed) s = nullptr;
    if (type == kHello) {
        if (s && s->tag == tag) { // its hello again: the welcome was lost
            send_control(*s, kWelcome);
            return;
        }
        if (!listening_) return;
        // Nothing is kept for an address until its sender has shown that it
        // gets what is sent there
        const u64 expected = cookie(from, tag);
        if (d.size() < 14 || get_u64(d, 6) != expected) {
            std::vector<u8> ask = header(kCookie, tag);
            put_u64(ask, expected);
            port_.send_to(from, ask);
            return;
        }
        if (s) mark_closed(s_id, *s); // the peer started over
        if (streams_.size() >= kMaxStreams) {
            reap_closed_streams();
            if (streams_.size() >= kMaxStreams) {
                const auto closing =
                    std::find_if(streams_.begin(), streams_.end(),
                                 [](const auto& e) { return e.second->state == State::Closing; });
                if (closing == streams_.end()) {
                    return;
                }
                mark_closed(closing->first, *closing->second);
                reap_closed_streams();
                if (streams_.size() >= kMaxStreams) {
                    return;
                }
            }
        }
        auto fresh = std::make_unique<Stream>();
        fresh->peer = from;
        fresh->tag = tag;
        fresh->state = State::Open;
        fresh->started = fresh->last_heard = fresh->last_keepalive = now_;
        fresh->accepted_pending = true;
        const u32 id = next_id_++;
        send_control(*fresh, kWelcome);
        addr_to_stream_[from_key] = id;
        streams_[id] = std::move(fresh);
        accepted_.push_back(id);
        return;
    }
    if (!s || s->tag != tag) { // another stream's, or a stale one's
        if (type != kBye) answer_ended(from, tag);
        return;
    }
    s->last_heard = now_;
    const auto heard = [&](u16 answered) {
        if (answered == 0) {
            return;
        }
        const auto& [serial, at] = s->serials_sent[answered & 0x7Fu];
        if (serial == answered && now_ >= at) {
            s->note_ping(now_ - at);
        }
    };
    const auto acknowledge = [&](u16 answered, u32 next, u32 early) {
        if (next > s->next_seq) {
            return;
        }
        heard(answered);
        s->peer_expected = std::max(s->peer_expected, next);
        for (auto it = s->unacked.begin(); it != s->unacked.end();) {
            const u32 seq = it->first;
            const bool has = seq < next || (seq - next >= 1 && seq - next <= 32 &&
                                            ((early >> (seq - next - 1)) & 1u) != 0);
            if (!has) {
                ++it;
                continue;
            }
            it = s->unacked.erase(it);
        }
    };
    const auto adopt = [&](u16 serial) {
        s->in_response_to = serial;
        s->ack_owed = true;
        if (s->send_by < 0) {
            s->send_by = now_ + kAckDelayMs;
        }
    };
    const auto deliver_segment = [&](u32 seq, const u8* payload, size_t len) {
        if (seq == s->expected) {
            const bool keep = s->state != State::Closing;
            if (keep) {
                s->received.insert(s->received.end(), payload, payload + len);
            }
            ++s->expected;
            for (auto it = s->early.find(s->expected); it != s->early.end();
                 it = s->early.find(s->expected)) {
                if (keep) {
                    s->received.insert(s->received.end(), it->second.begin(), it->second.end());
                }
                s->early.erase(it);
                ++s->expected;
            }
        } else {
            if (seq > s->expected && seq - s->expected < kWindow) {
                s->early.emplace(seq, std::vector<u8>(payload, payload + len));
            }
        }
    };
    switch (type) {
    case kCookie:
        if (s->state == State::Connecting && d.size() >= 14 && s->cookie != get_u64(d, 6)) {
            s->cookie = get_u64(d, 6);
            s->last_hello = now_;
            send_control(*s, kHello);
        }
        return;
    case kWelcome:
        if (s->state == State::Connecting) {
            if (now_ >= s->started) {
                s->note_ping(now_ - s->started);
            }
            s->state = State::Open;
        }
        return;
    case kData: {
        if (d.size() < 22) {
            return;
        }
        if (s->state == State::Connecting) s->state = State::Open; // the welcome was lost
        const u32 seq = get_u32(d, 10);
        acknowledge(get_u16(d, 8), get_u32(d, 14), get_u32(d, 18));
        adopt(get_u16(d, 6));
        deliver_segment(seq, d.data() + 22, d.size() - 22);
        return;
    }
    case kDataBundle: {
        if (d.size() < 19) {
            return;
        }
        if (s->state == State::Connecting) s->state = State::Open;
        acknowledge(get_u16(d, 8), get_u32(d, 10), get_u32(d, 14));
        adopt(get_u16(d, 6));
        const u8 count = d[18];
        size_t pos = 19;
        for (u8 i = 0; i < count; ++i) {
            if (pos + 6 > d.size()) return;
            const u32 seq = get_u32(d, pos);
            const u16 len = get_u16(d, pos + 4);
            pos += 6;
            if (pos + len > d.size()) return;
            deliver_segment(seq, d.data() + pos, len);
            pos += len;
        }
        return;
    }
    case kAck:
        if (d.size() >= 18) {
            acknowledge(get_u16(d, 8), get_u32(d, 10), get_u32(d, 14));
        }
        return;
    case kKeepAlive:
        if (d.size() >= 18) {
            acknowledge(get_u16(d, 8), get_u32(d, 10), get_u32(d, 14));
            adopt(get_u16(d, 6));
        }
        return;
    case kBye: mark_closed(s_id, *s); return;
    default: return;
    }
}

void ReliableUdp::flush(Stream& s) {
    bool sent = false;
    const auto went = [&](Stream::Segment& seg) {
        sent = true;
        seg.sent_at = now_;
        seg.due = now_ + s.resend_wait(seg.sends);
        ++seg.sends;
    };
    const auto send_segment = [&](u32 seq, Stream::Segment& seg) {
        std::vector<u8> d = header(kData, s.tag);
        s.put_serials(d, now_);
        put_u32(d, seq);
        s.put_acks(d);
        d.insert(d.end(), seg.bytes.begin(), seg.bytes.end());
        send_datagram(s, d);
        went(seg);
    };
    std::vector<std::pair<i64, u32>> due;
    for (const auto& [seq, seg] : s.unacked) {
        if (seg.due <= now_) {
            due.emplace_back(seg.due, seq);
        }
    }
    std::sort(due.begin(), due.end());
    for (const auto& [when, seq] : due) {
        if (!s.may_send(now_)) {
            break;
        }
        send_segment(seq, s.unacked.at(seq));
    }
    const bool hold = now_ < s.send_by && now_ - s.last_keepalive < kKeepAliveMs;
    size_t at = 0;
    while (at < s.outgoing.size() && s.next_seq - s.peer_expected < kWindow && s.may_send(now_) &&
           !(hold && s.outgoing.size() - at < kSegmentBytes)) {
        const size_t n = std::min(kSegmentBytes, s.outgoing.size() - at);
        Stream::Segment seg;
        seg.bytes.assign(s.outgoing.begin() + static_cast<long>(at),
                         s.outgoing.begin() + static_cast<long>(at + n));
        const u32 seq = s.next_seq++;

        // Opportunistically bundle up to kBundleMaxRedundant recent small unacked
        // segments into the same datagram once they have waited past an RTT (so
        // clean traffic stays single-segment kData, while a dropped lockstep frame
        // recovers on the very next frame).
        std::vector<std::pair<u32, const std::vector<u8>*>> bundled;
        if (seg.bytes.size() <= kBundleMaxSegmentBytes && !s.unacked.empty()) {
            const i64 min_age = s.pings.empty() ? 25 : std::max<i64>(20, s.ping_ms + s.jitter_ms);
            size_t payload_total = 6 + seg.bytes.size();
            for (auto it = s.unacked.rbegin();
                 it != s.unacked.rend() && bundled.size() < kBundleMaxRedundant; ++it) {
                if (it->second.bytes.size() > kBundleMaxSegmentBytes) continue;
                if (now_ - it->second.sent_at < min_age) continue;
                if (payload_total + 6 + it->second.bytes.size() > kSegmentBytes) break;
                bundled.emplace_back(it->first, &it->second.bytes);
                payload_total += 6 + it->second.bytes.size();
            }
        }
        if (!bundled.empty()) {
            std::reverse(bundled.begin(), bundled.end());
            std::vector<u8> d = header(kDataBundle, s.tag);
            s.put_serials(d, now_);
            s.put_acks(d);
            d.push_back(static_cast<u8>(bundled.size() + 1));
            for (const auto& [bseq, bbytes] : bundled) {
                put_u32(d, bseq);
                put_u16(d, static_cast<u16>(bbytes->size()));
                d.insert(d.end(), bbytes->begin(), bbytes->end());
            }
            put_u32(d, seq);
            put_u16(d, static_cast<u16>(seg.bytes.size()));
            d.insert(d.end(), seg.bytes.begin(), seg.bytes.end());
            send_datagram(s, d);
            went(seg);
        } else {
            send_segment(seq, seg);
        }
        s.unacked.emplace(seq, std::move(seg));
        at += n;
    }
    s.outgoing.erase(s.outgoing.begin(), s.outgoing.begin() + static_cast<long>(at));
    bool bare_ack = false;
    if (!sent && s.may_send(now_)) {
        if (now_ - s.last_keepalive >= kKeepAliveMs) {
            send_control(s, kKeepAlive);
            sent = true;
        } else if (s.ack_owed && now_ >= s.send_by) {
            send_control(s, kAck);
            sent = true;
            bare_ack = true;
        }
    }
    if (sent) { // what we sent says what we have
        if (!bare_ack) {
            s.last_keepalive = now_;
        }
        s.ack_owed = false;
        s.send_by = s.outgoing.empty() ? -1 : now_ + kSendDelayMs;
    }
    // Closing, and everything sent has arrived: goodbye
    if (s.state == State::Closing && s.outgoing.empty() && s.unacked.empty() && s.may_send(now_)) {
        send_control(s, kBye);
        s.state = State::Closed;
    }
}

void ReliableUdp::pump(i64 now) {
    const std::lock_guard lock(mu_);
    pump_locked(now);
}

void ReliableUdp::pump_locked(i64 now) {
    now_ = std::max(now_, now); // two threads pump: the clock never goes back
    for (const auto& [from, d] : port_.receive()) on_datagram(from, d);
    for (auto& [id, s] : streams_) {
        switch (s->state) {
        case State::Connecting:
            if (now - s->started > kConnectMs) {
                mark_closed(id, *s);
            } else if (s->last_hello < 0 || now - s->last_hello >= kHelloEveryMs) {
                s->last_hello = now;
                send_control(*s, kHello);
            }
            break;
        case State::Open: flush(*s); break;
        case State::Closing:
            if (now - s->last_heard > kLostMs) {
                mark_closed(id, *s);
            } else {
                flush(*s);
                if (s->state == State::Closed) mark_closed(id, *s);
            }
            break;
        case State::Closed: break;
        }
    }
    reap_closed_streams();
}

bool ReliableUdp::send(u32 id, const u8* data, size_t len) {
    const std::lock_guard lock(mu_);
    Stream* s = find(id);
    if (!s || (s->state != State::Open && s->state != State::Connecting)) return false;
    s->outgoing.insert(s->outgoing.end(), data, data + len);
    if (s->send_by < 0) {
        s->send_by = now_ + kSendDelayMs;
    }
    if (s->state == State::Open) flush(*s);
    return true;
}

std::vector<u8> ReliableUdp::take_received(u32 id) {
    const std::lock_guard lock(mu_);
    Stream* s = find(id);
    if (!s) return {};
    std::vector<u8> out = std::exchange(s->received, {});
    if (s->state == State::Closed && !s->accepted_pending) {
        streams_.erase(id);
    }
    return out;
}

ReliableUdp::State ReliableUdp::state(u32 id) const {
    const std::lock_guard lock(mu_);
    const Stream* s = find(id);
    return s ? s->state : State::Closed;
}

UdpAddress ReliableUdp::address(u32 id) const {
    const std::lock_guard lock(mu_);
    const Stream* s = find(id);
    return s ? s->peer : UdpAddress{};
}

i64 ReliableUdp::quiet_ms(u32 id) const {
    const std::lock_guard lock(mu_);
    const Stream* s = find(id);
    return s && s->state == State::Open ? now_ - s->last_heard : 0;
}

i64 ReliableUdp::ping_ms(u32 id) const {
    const std::lock_guard lock(mu_);
    const Stream* s = find(id);
    return s ? s->ping_ms : 0;
}

void ReliableUdp::close(u32 id) {
    const std::lock_guard lock(mu_);
    Stream* s = find(id);
    if (!s) return;
    s->received.clear();
    if (s->state == State::Open) s->state = State::Closing;
    else if (s->state == State::Connecting) mark_closed(id, *s);
}

} // namespace osc::sim
