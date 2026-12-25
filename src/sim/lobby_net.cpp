#include "sim/lobby_net.hpp"

#include "sim/net_transport.hpp" // extract_wire_frames, kMaxWireMessage
#include "sim/reliable_udp.hpp"
#include "sim/socket_platform.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <deque>
#include <iterator>
#include <optional>
#include <random>
#include <utility>

namespace osc::sim {

namespace {

using net::kInvalidSocket;
using net::socket_t;

// The messages, by their first byte.
enum class Msg : u8 {
    Join = 1,         ///< client: name, whether a uid is asked for, the uid; kProtocol,
                      ///< and where it takes links (its own address and port)
    Welcome = 2,      ///< host: host uid, host name, your uid, your name, hosted time, peers
                      ///< (each as PeerJoined)
    Rejected = 3,     ///< host: reason (the lobby is full)
    PeerJoined = 4,   ///< host: uid, name, where to link to it (an address, 0 for the
                      ///< host's own, and a port, 0 for nowhere) and the pair's key
    PeerLeft = 5,     ///< host: uid
    Data = 6,         ///< from, to, payload (the host relays what isn't its own)
    Ping = 7,         ///< stamp
    Pong = 8,         ///< the stamp pinged
    Kick = 9,         ///< host: reason
    Game = 10,        ///< from, its number, the uids the host relays it to, payload: a
                      ///< launched game's frame
    Established = 11, ///< client: it reaches everyone it knows of (after its own data)
    Resume = 12,      ///< client: from, to, the last of `to`'s frames it holds, and whether
                      ///< it asks the same back (the host relays it)
    LinkHello = 13,   ///< a client to another, on connecting: its uid, the pair's key
    LinkWelcome = 14, ///< the answer: the same
};

/// Sides that speak another don't play together.
constexpr u8 kProtocol = 2;
/// A link is called this often at most, and this many times before it is given up.
constexpr i64 kCallAgainMs = 2000;
constexpr int kMostCalls = 3;
/// Between any two calls: a host's word mustn't make this side flood anyone.
constexpr i64 kBetweenCallsMs = 100;
constexpr size_t kMostLinks = 32;
/// The one called opens its router's way so often, for so long.
constexpr i64 kOpenWayMs = 250;
constexpr int kMostOpenWays = 40;
/// A link over UDP this quiet is given up while the host can relay.
constexpr i64 kLinkQuietMs = 10000;
constexpr size_t kMaxKeptBytes = 32 * 1024 * 1024;
/// How many times a peer may ask for this side's frames again within kResumesMs.
constexpr int kMostResumes = 16;
constexpr i64 kResumesMs = 10000;

/// Moho caps a player's name at 24 characters.
constexpr size_t kMaxNameLength = 24;

class Writer {
public:
    explicit Writer(Msg type) { bytes_.push_back(static_cast<u8>(type)); }
    Writer& u8v(u8 v) {
        bytes_.push_back(v);
        return *this;
    }
    Writer& u32v(u32 v) {
        for (int i = 0; i < 4; ++i) bytes_.push_back(static_cast<u8>(v >> (8 * i)));
        return *this;
    }
    Writer& u64v(u64 v) {
        for (int i = 0; i < 8; ++i) bytes_.push_back(static_cast<u8>(v >> (8 * i)));
        return *this;
    }
    Writer& str(const std::string& s) {
        u32v(static_cast<u32>(s.size()));
        bytes_.insert(bytes_.end(), s.begin(), s.end());
        return *this;
    }
    Writer& bytes(const std::vector<u8>& b) {
        u32v(static_cast<u32>(b.size()));
        bytes_.insert(bytes_.end(), b.begin(), b.end());
        return *this;
    }
    /// Where a peer takes links, and the pair's key.
    Writer& reach(const UdpAddress& at, u64 key) { return u32v(at.ip).u32v(at.port).u64v(key); }
    const std::vector<u8>& out() const { return bytes_; }

private:
    std::vector<u8> bytes_;
};

/// Reads a message's fields; every read fails (nullopt) past its end.
class Reader {
public:
    explicit Reader(const std::vector<u8>& b) : b_(b) {}
    std::optional<u8> u8v() {
        if (at_ + 1 > b_.size()) return std::nullopt;
        return b_[at_++];
    }
    std::optional<u32> u32v() {
        if (at_ + 4 > b_.size()) return std::nullopt;
        u32 v = 0;
        for (int i = 0; i < 4; ++i)
            v |= static_cast<u32>(b_[at_ + static_cast<size_t>(i)]) << (8 * i);
        at_ += 4;
        return v;
    }
    std::optional<u64> u64v() {
        if (at_ + 8 > b_.size()) return std::nullopt;
        u64 v = 0;
        for (int i = 0; i < 8; ++i)
            v |= static_cast<u64>(b_[at_ + static_cast<size_t>(i)]) << (8 * i);
        at_ += 8;
        return v;
    }
    std::optional<std::string> str() {
        const auto n = u32v();
        if (!n || at_ + *n > b_.size()) return std::nullopt;
        std::string s(b_.begin() + static_cast<long>(at_),
                      b_.begin() + static_cast<long>(at_ + *n));
        at_ += *n;
        return s;
    }
    std::optional<std::vector<u8>> bytes() {
        const auto n = u32v();
        if (!n || at_ + *n > b_.size()) return std::nullopt;
        std::vector<u8> v(b_.begin() + static_cast<long>(at_),
                          b_.begin() + static_cast<long>(at_ + *n));
        at_ += *n;
        return v;
    }

private:
    const std::vector<u8>& b_;
    size_t at_ = 0;
};

bool same_no_case(const std::string& a, const std::string& b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) ==
                      std::tolower(static_cast<unsigned char>(y));
           });
}

/// Moho's MakeValidPlayerName: `name` cut to 24 characters ("Player" if
/// empty), with 1, 2, ... appended while `taken` says someone has it.
template <typename Taken> std::string unique_name(const std::string& name, const Taken& taken) {
    std::string valid = name.substr(0, kMaxNameLength);
    if (valid.empty()) valid = "Player";
    const std::string base = valid;
    for (int k = 1; taken(valid); ++k) {
        const std::string suffix = std::to_string(k);
        valid = base.substr(0, kMaxNameLength - std::min(kMaxNameLength, suffix.size())) + suffix;
    }
    return valid;
}

/// One connection, framed: a TCP socket's, or a reliable stream over UDP's.
struct Conn {
    socket_t fd = kInvalidSocket;
    /// Over UDP (M220c): the lobby's streams, and this one's id (0: a
    /// joiner's, to be opened to `to` at the next poll)
    ReliableUdp* udp = nullptr;
    u32 stream = 0;
    UdpAddress to;
    std::vector<u8> rbuf;
    std::vector<u8> wbuf;
    size_t woff = 0;
    std::vector<std::vector<u8>> frames;
    static constexpr size_t kMaxWriteQueue = 4 * 1024 * 1024;
    bool connecting = false;       ///< a client's non-blocking connect, not yet done
    u32 uid = LobbyNet::kEveryone; ///< the host's: not yet joined
    std::string name;
    i64 since = -1;  ///< when it was accepted
    UdpAddress seen; ///< where it comes from, as the side it came to sees it
    UdpAddress own;  ///< where it says it takes links
    i64 last_heard = -1;
    u32 ping_ms = 0;
    i64 last_ping = -1;

    bool open() const {
        if (!udp) return fd != kInvalidSocket;
        if (stream == 0) return true;
        const auto state = udp->state(stream);
        return state == ReliableUdp::State::Connecting || state == ReliableUdp::State::Open;
    }
    bool is_connecting() const {
        if (!udp) return connecting;
        return stream == 0 || udp->state(stream) == ReliableUdp::State::Connecting;
    }
    void close() {
        if (udp) {
            if (stream != 0) udp->close(stream); // what was sent still goes
            udp = nullptr;
            stream = 0;
        }
        net::close_socket(fd);
        fd = kInvalidSocket;
        rbuf.clear();
        wbuf.clear();
        woff = 0;
    }
    /// Non-blocking drain of queued TCP bytes; closes the connection on error.
    bool flush_write() {
        if (udp || fd == kInvalidSocket || connecting) return true;
        while (woff < wbuf.size()) {
            const size_t rem = wbuf.size() - woff;
            const int chunk = static_cast<int>(std::min<size_t>(rem, 65536));
            const int n = static_cast<int>(::send(
                fd, reinterpret_cast<const char*>(wbuf.data() + woff), chunk, net::kSendFlags));
            if (n > 0) {
                woff += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && net::would_block()) {
                break;
            }
            close();
            return false;
        }
        if (woff >= wbuf.size()) {
            wbuf.clear();
            woff = 0;
        } else if (woff >= 65536 && woff * 2 >= wbuf.size()) {
            wbuf.erase(wbuf.begin(), wbuf.begin() + static_cast<long>(woff));
            woff = 0;
        }
        return true;
    }
    /// Send one message without blocking the frame thread; closes a peer whose
    /// outbound queue overflows or whose socket errors.
    bool send(const std::vector<u8>& msg) {
        if (!open() || is_connecting()) return false;
        if (msg.size() > kMaxWireMessage) {
            spdlog::error("[lobby] not sending a {}-byte message: over the {}-byte limit",
                          msg.size(), kMaxWireMessage);
            return false;
        }
        if (udp) {
            std::vector<u8> framed;
            net::frame_message(framed, msg);
            if (!udp->send(stream, framed.data(), framed.size())) {
                close();
                return false;
            }
            return true;
        }
        const size_t queued = wbuf.size() - woff;
        if (queued + 4 + msg.size() > kMaxWriteQueue) {
            spdlog::warn("[lobby] outbound write queue overflow ({} bytes) for peer {}; closing",
                         queued + 4 + msg.size(), uid);
            close();
            return false;
        }
        net::frame_message(wbuf, msg);
        return flush_write();
    }
};

/// Drain queued outbound TCP bytes for every open non-connecting peer.
void flush_all(std::vector<Conn*>& conns) {
    for (Conn* c : conns) {
        if (!c->udp && c->open() && !c->connecting && c->woff < c->wbuf.size()) {
            c->flush_write();
        }
    }
}

/// Read whatever the open connections have, into their frames; a closed or
/// misbehaving connection is closed.
void read_all(std::vector<Conn*>& conns) {
    // Streams over UDP: what came in order (the lobby's pump read the port);
    // what came before a goodbye counts
    for (Conn* c : conns) {
        if (!c->udp || c->stream == 0) continue;
        const auto got = c->udp->take_received(c->stream);
        c->rbuf.insert(c->rbuf.end(), got.begin(), got.end());
        if (!extract_wire_frames(c->rbuf, c->frames)) {
            spdlog::warn("[lobby] a peer announced a message over {} bytes; dropping it",
                         kMaxWireMessage);
            c->close();
        } else if (c->udp->state(c->stream) == ReliableUdp::State::Closed) {
            c->close();
        }
    }
    for (;;) {
        bool progressed = false;
        for (Conn* c : conns) {
            if (c->udp || !c->open() || c->connecting || !net::readable(c->fd)) {
                continue;
            }
            u8 tmp[4096];
            const int n =
                static_cast<int>(recv(c->fd, reinterpret_cast<char*>(tmp), sizeof(tmp), 0));
            if (n < 0 && net::would_block()) {
                continue;
            }
            if (n <= 0) {
                c->close();
                continue;
            }
            c->rbuf.insert(c->rbuf.end(), tmp, tmp + n);
            progressed = true;
            if (!extract_wire_frames(c->rbuf, c->frames)) {
                spdlog::warn("[lobby] a peer announced a message over {} bytes; dropping it",
                             kMaxWireMessage);
                c->close();
            }
        }
        if (!progressed) return;
    }
}

/// A socket listening on `port` (0: any); `port` is then the one bound.
/// `reuse`: though its last connections still linger.
socket_t listen_tcp(u16& port, bool reuse) {
    const socket_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == kInvalidSocket) return s;
    const int one = 1;
    if (reuse)
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(s, 16) != 0) {
        net::close_socket(s);
        return kInvalidSocket;
    }
    socklen_t len = sizeof(addr);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) == 0) port = ntohs(addr.sin_port);
    return s;
}

/// Start connecting to `to`, without waiting for it. kInvalidSocket if it can't.
socket_t start_connect(const UdpAddress& to) {
    const socket_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == kInvalidSocket) return s;
    // Not blocking: an unreachable host mustn't hold up the frame. poll()
    // sees the connection complete, or time out.
    net::set_blocking(s, false);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(to.ip);
    addr.sin_port = htons(to.port);
    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 &&
        !net::connect_in_progress()) {
        net::close_socket(s);
        return kInvalidSocket;
    }
    return s;
}

/// Look whether a TCP connection being made is done: made (no longer
/// connecting), or failed (closed).
void finish_connect(Conn& c) {
    const auto connected = net::connect_result(c.fd);
    if (!connected) {
        return;
    }
    if (!*connected) {
        c.close();
        return;
    }
    c.connecting = false;
    net::configure_stream(c.fd);
}

/// This machine's own address on the way to `to` (0 if it has none).
u32 own_address(const UdpAddress& to) {
    const socket_t s = socket(AF_INET, SOCK_DGRAM, 0); // connecting sends nothing
    if (s == kInvalidSocket) return 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(to.ip);
    addr.sin_port = htons(to.port);
    u32 ip = 0;
    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
        socklen_t len = sizeof(addr);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) == 0)
            ip = ntohl(addr.sin_addr.s_addr);
    }
    net::close_socket(s);
    return ip;
}

/// Where `to` finds `peer`, both as the host sees them.
UdpAddress reach(const Conn& peer, const Conn& to) {
    if (peer.own.port == 0) return {};
    // Behind one router, or on one machine: by its own address
    if (peer.seen.ip == to.seen.ip && peer.own.ip != 0) return peer.own;
    // (a UDP stream comes from the port that takes links)
    const u16 port = peer.udp ? peer.seen.port : peer.own.port;
    const bool beside_host = (peer.seen.ip >> 24) == 127;
    return {beside_host ? 0 : peer.seen.ip, port};
}

u64 random_key() {
    std::random_device random;
    return (static_cast<u64>(random()) << 32) | random();
}

/// Take in `c`, which hasn't joined, closing the oldest of its kind where they are too many.
void admit(std::vector<Conn>& conns, Conn c) {
    const auto oldest = [&](const auto& counts, size_t most) {
        Conn* first = nullptr;
        size_t n = 0;
        for (Conn& other : conns) {
            if (!other.open() || other.uid != LobbyNet::kEveryone || !counts(other)) continue;
            ++n;
            if (!first || other.since < first->since) first = &other;
        }
        if (first && n >= most) first->close();
    };
    oldest([&](const Conn& other) { return other.seen.ip == c.seen.ip; },
           LobbyNet::kMaxStrangersFrom);
    oldest([](const Conn&) { return true; }, LobbyNet::kMaxStrangers);
    conns.push_back(std::move(c));
}

/// Close those that haven't joined in time.
void drop_late(std::vector<Conn>& conns, i64 now) {
    for (Conn& c : conns)
        if (c.open() && c.uid == LobbyNet::kEveryone && now - c.since > LobbyNet::kJoinTimeoutMs)
            c.close();
}

void erase_closed(std::vector<Conn>& conns) {
    conns.erase(std::remove_if(conns.begin(), conns.end(), [](const Conn& c) { return !c.open(); }),
                conns.end());
}

} // namespace

struct LobbyNet::Impl {
    // A peer runs at most lead_cap (200 at +10) frames ahead of a game not yet started
    static constexpr size_t kMaxGameMessages = 1024;
    static constexpr size_t kMaxGameBytes = 4 * size_t{kMaxWireMessage};

    std::string local_name;
    u32 max_connections = 0;
    u32 local_uid = 0;
    u32 host_uid = 0;
    std::optional<u32> wanted_uid; ///< set_local_uid's
    u16 port = 0;
    u64 hosted_time = 0;
    bool is_host = false;
    bool welcomed = false;
    bool done = false; ///< a client refused, kicked or cut off: nothing more comes
    bool join_said = false; ///< a client over UDP: its Join has gone
    bool joining_closed = false; ///< host called stop_joining(): reject pending/late joins
    socket_t listen_fd = kInvalidSocket;
    /// Over UDP (M220c): the lobby's port, and the streams over it (they
    /// go first: the connections' streams say goodbye)
    LobbyTransport transport = LobbyTransport::Tcp;
    std::unique_ptr<UdpSocketPort> udp_port;
    std::unique_ptr<ReliableUdp> udp;
    u32 next_uid = 1;
    // The host's: one per player (and not-yet-joined connection). A client's:
    // its one to the host.
    std::vector<Conn> conns;
    i64 join_started = -1;
    std::vector<LobbyPeer> peers;
    std::vector<LobbyEvent> pending; ///< events from calls between polls
    std::vector<NetMessage> game_inbox; ///< game frames, for take_game
    u32 game_number = 0;                ///< this side's last
    std::map<u32, u32> game_held;       ///< each other's last taken, by uid
    struct GameQueued {
        size_t messages = 0;
        size_t bytes = 0;
    };
    std::map<u32, GameQueued> game_queued; ///< what waits in game_inbox, by sender

    /// A client's link to another client: the one with the higher uid calls.
    struct Link {
        u32 uid = 0;
        u64 key = 0;
        UdpAddress at; ///< where the host says it takes links (port 0: nowhere)
        Conn conn;
        bool up = false;
        bool hello_said = false;
        i64 called = -1;
        i64 next_call = 0;
        int calls = 0;
        i64 resumes_since = -1;
        int resumes = 0;
    };
    std::vector<Link> links;
    std::vector<Conn> callers;       ///< those that came to this side, not yet known
    std::map<u32, UdpAddress> given; ///< connect_to_peer's
    UdpAddress host_at;
    UdpAddress own; ///< where this side takes links
    i64 next_any_call = 0;
    bool in_game = false;
    i64 host_gone = -1;                               ///< when a client's game lost its host
    std::deque<std::pair<u32, std::vector<u8>>> kept; ///< this client's last frames
    size_t kept_bytes = 0;

    ~Impl() {
        for (Conn& c : conns) c.close();
        for (Conn& c : callers) c.close();
        for (Link& l : links) l.conn.close();
        net::close_socket(listen_fd);
    }

    LobbyPeer* find_peer(u32 uid) {
        for (LobbyPeer& p : peers)
            if (p.uid == uid) return &p;
        return nullptr;
    }
    Conn* conn_of(u32 uid) {
        for (Conn& c : conns)
            if (c.open() && c.uid == uid) return &c;
        return nullptr;
    }
    std::string name_of(u32 uid) const {
        if (uid == local_uid) return local_name;
        for (const LobbyPeer& p : peers)
            if (p.uid == uid) return p.name;
        return {};
    }
    u32 joined_count() const {
        u32 n = 0;
        for (const Conn& c : conns)
            if (c.open() && c.uid != kEveryone) ++n;
        return n;
    }
    void remove_peer(u32 uid, std::vector<LobbyEvent>& events) {
        const auto it = std::find_if(peers.begin(), peers.end(),
                                     [&](const LobbyPeer& p) { return p.uid == uid; });
        if (it == peers.end()) return;
        events.push_back({LobbyEvent::Kind::PeerLeft, uid, it->name, {}, {}});
        peers.erase(it);
        game_held.erase(uid);
    }
    /// The host: tell everyone joined but `except`.
    void tell_others(u32 except, const std::vector<u8>& msg) {
        for (Conn& c : conns)
            if (c.open() && c.uid != kEveryone && c.uid != except) c.send(msg);
    }

    void accept_all(i64 now, std::vector<Conn>& into);
    void host_poll(i64 now, std::vector<LobbyEvent>& events);
    void client_poll(i64 now, std::vector<LobbyEvent>& events);
    void host_frame(Conn& c, const std::vector<u8>& f, i64 now, std::vector<LobbyEvent>& events);
    /// A client: a message of the host's.
    void host_said(const std::vector<u8>& f, i64 now, std::vector<LobbyEvent>& events);

    /// Take a game frame, in its sender's turn; false if more of its sender's would wait than may.
    bool take_frame(u32 from, u32 number, std::vector<u8> payload) {
        u32& held = game_held[from];
        if (number != held + 1) {
            return true; // had already, or to be asked for (ask_resume)
        }
        GameQueued& queued = game_queued[from];
        if (queued.messages >= kMaxGameMessages || queued.bytes + payload.size() > kMaxGameBytes) {
            return false;
        }
        ++queued.messages;
        queued.bytes += payload.size();
        held = number;
        game_inbox.push_back({from, std::move(payload)});
        return true;
    }

    // --- A client's links ---
    Link* link_of(u32 uid) {
        const auto it =
            std::find_if(links.begin(), links.end(), [&](const Link& l) { return l.uid == uid; });
        return it == links.end() ? nullptr : &*it;
    }
    /// The connection to the host, while there is one.
    Conn* host_conn() {
        return !is_host && welcomed && !conns.empty() && conns.front().open() ? &conns.front()
                                                                              : nullptr;
    }
    /// Read a peer's reach, and link to it.
    bool read_link(Reader& r, u32 uid);
    void cut_link(u32 uid) {
        std::erase_if(links, [&](Link& l) {
            if (l.uid != uid) return false;
            l.conn.close();
            return true;
        });
    }
    /// One of this client's frames, to one peer: over the link to it, or
    /// through the host.
    void send_frame_to(u32 uid, u32 number, const std::vector<u8>& payload);
    /// The way to `uid` has changed: ask for its frames after the last held,
    /// and to be asked in return.
    void ask_resume(u32 uid);
    /// `uid` holds this side's frames up to `held`: send it the rest.
    void resume(u32 uid, u32 held, bool answer, Conn& by, i64 now);
    void linked(Link& l);
    void take_callers(i64 now);
    void call(Link& l, i64 now);
    void link_frame(Link& l, const std::vector<u8>& f, i64 now, std::vector<LobbyEvent>& events);
    void poll_links(i64 now, std::vector<LobbyEvent>& events);
};

LobbyNet::LobbyNet(std::string local_name, u32 max_connections, LobbyTransport transport)
    : impl_(std::make_unique<Impl>()) {
    impl_->local_name = std::move(local_name);
    impl_->max_connections = max_connections;
    impl_->transport = transport;
}

LobbyNet::~LobbyNet() = default;

void LobbyNet::set_local_uid(u32 uid) {
    impl_->wanted_uid = uid;
}

bool LobbyNet::host(u16 port, u64 hosted_time) {
    net::startup();
    const auto hosting = [&](u16 bound) {
        impl_->port = bound;
        impl_->is_host = true;
        impl_->local_uid = impl_->wanted_uid.value_or(0);
        impl_->host_uid = impl_->local_uid;
        impl_->hosted_time = hosted_time;
        impl_->local_name = valid_player_name(impl_->local_uid, impl_->local_name);
    };
    if (impl_->transport == LobbyTransport::Udp) {
        auto udp_port = std::make_unique<UdpSocketPort>();
        if (!udp_port->open(port)) return false;
        impl_->udp = std::make_unique<ReliableUdp>(*udp_port);
        impl_->udp->listen(true);
        impl_->udp->run_in_background(); // alive while the frame loads a map
        hosting(udp_port->port());
        impl_->udp_port = std::move(udp_port);
        return true;
    }
    u16 bound = port;
    impl_->listen_fd = listen_tcp(bound, true);
    if (impl_->listen_fd == kInvalidSocket) return false;
    hosting(bound);
    return true;
}

bool LobbyNet::join(const std::string& address, u16 port, u16 local_port) {
    net::startup();
    const auto to = UdpAddress::parse(address, port);
    if (!to) return false;
    Conn c;
    if (impl_->transport == LobbyTransport::Udp) {
        auto udp_port = std::make_unique<UdpSocketPort>();
        if (!udp_port->open(local_port)) return false;
        impl_->udp = std::make_unique<ReliableUdp>(*udp_port);
        impl_->udp->listen(true);        // for the other clients
        impl_->udp->run_in_background(); // alive while the frame loads a map
        impl_->udp_port = std::move(udp_port);
        impl_->own.port = impl_->udp_port->port();
        c.udp = impl_->udp.get();
        c.to = *to; // opened at the next poll, which has the clock
    } else {
        c.fd = start_connect(*to);
        if (c.fd == kInvalidSocket) return false;
        c.connecting = true;
        // The other clients' links come here; without it, only this side calls
        impl_->own.port = local_port;
        impl_->listen_fd = listen_tcp(impl_->own.port, false);
        if (impl_->listen_fd == kInvalidSocket && local_port != 0) {
            impl_->own.port = 0;
            impl_->listen_fd = listen_tcp(impl_->own.port, false);
        }
        if (impl_->listen_fd == kInvalidSocket) impl_->own.port = 0;
    }
    impl_->own.ip = own_address(*to);
    impl_->host_at = *to;
    impl_->conns.push_back(std::move(c));
    impl_->port = port;
    impl_->is_host = false;
    return true;
}

void LobbyNet::send(u32 to, const std::vector<u8>& payload) {
    const std::vector<u8> msg =
        Writer(Msg::Data).u32v(impl_->local_uid).u32v(to).bytes(payload).out();
    if (impl_->is_host) {
        if (to == kEveryone) impl_->tell_others(kEveryone, msg);
        else if (Conn* c = impl_->conn_of(to)) c->send(msg);
        return;
    }
    // A client: everything goes through the host, while there is one
    if (Conn* host = impl_->host_conn()) {
        host->send(msg);
        return;
    }
    for (Impl::Link& l : impl_->links)
        if (l.up && (to == l.uid || to == kEveryone)) l.conn.send(msg);
}

bool LobbyNet::eject(u32 uid, const std::string& reason) {
    if (!impl_->is_host) return false;
    Conn* c = impl_->conn_of(uid);
    if (!c) return false;
    c->send(Writer(Msg::Kick).str(reason).out());
    c->close();
    impl_->tell_others(uid, Writer(Msg::PeerLeft).u32v(uid).out());
    impl_->remove_peer(uid, impl_->pending);
    return true;
}

void LobbyNet::cut_off(u32 uid, const std::string& reason) {
    if (impl_->is_host) {
        eject(uid, reason);
    } else if (uid == impl_->host_uid) {
        if (Conn* host = impl_->host_conn()) host->close(); // the next poll finds it gone
    } else {
        impl_->cut_link(uid);
        impl_->remove_peer(uid, impl_->pending);
    }
}

void LobbyNet::connect_to_peer(u32 uid, const std::string& address, u16 port) {
    const auto at = UdpAddress::parse(address, port);
    if (impl_->is_host || !at || at->port == 0) return; // everyone comes to the host
    // Told before the host has told of the peer, or after
    if (impl_->given.size() >= kMostLinks && !impl_->given.count(uid)) return;
    impl_->given[uid] = *at;
    if (Impl::Link* l = impl_->link_of(uid); l && !l->up) {
        l->conn.close();
        l->at = *at;
        l->calls = 0;
        l->next_call = 0;
    }
}

void LobbyNet::unlink(u32 uid) {
    impl_->given.erase(uid);
    if (Impl::Link* l = impl_->link_of(uid)) {
        l->at = {};
        l->conn.close(); // the next poll finds it gone
    }
}

u16 LobbyNet::link_port() const {
    return impl_->is_host ? 0 : impl_->own.port;
}

size_t LobbyNet::links() const {
    return static_cast<size_t>(std::count_if(impl_->links.begin(), impl_->links.end(),
                                             [](const Impl::Link& l) { return l.up; }));
}

void LobbyNet::start_game() {
    impl_->in_game = true;
}

void LobbyNet::report_established() {
    if (Conn* host = impl_->host_conn()) host->send(Writer(Msg::Established).out());
}

namespace {

std::vector<u8> game_message(u32 from, u32 number, const std::vector<u32>& relay_to,
                             const std::vector<u8>& payload) {
    Writer w(Msg::Game);
    w.u32v(from).u32v(number).u32v(static_cast<u32>(relay_to.size()));
    for (const u32 uid : relay_to) w.u32v(uid);
    return w.bytes(payload).out();
}

} // namespace

void LobbyNet::send_game(const std::vector<u8>& payload) {
    const u32 number = ++impl_->game_number;
    const std::vector<u8> direct = game_message(impl_->local_uid, number, {}, payload);
    if (impl_->is_host) {
        impl_->tell_others(kEveryone, direct);
        return;
    }
    if (!impl_->welcomed) return;
    impl_->kept.emplace_back(number, payload);
    impl_->kept_bytes += payload.size();
    while (impl_->kept.size() > kKeptFrames || impl_->kept_bytes > kMaxKeptBytes) {
        impl_->kept_bytes -= impl_->kept.front().second.size();
        impl_->kept.pop_front();
    }
    std::vector<u32> through_host;
    for (const LobbyPeer& p : impl_->peers) {
        if (p.uid == impl_->host_uid) continue;
        Impl::Link* l = impl_->link_of(p.uid);
        if (l && l->up) l->conn.send(direct);
        else through_host.push_back(p.uid);
    }
    if (Conn* host = impl_->host_conn())
        host->send(game_message(impl_->local_uid, number, through_host, payload));
}

std::vector<NetMessage> LobbyNet::take_game() {
    std::vector<NetMessage> frames;
    std::swap(frames, impl_->game_inbox);
    impl_->game_queued.clear();
    return frames;
}

void LobbyNet::stop_joining() {
    impl_->joining_closed = true;
    net::close_socket(impl_->listen_fd);
    impl_->listen_fd = kInvalidSocket;
    if (impl_->udp) {
        impl_->udp->listen(false);
        for (const u32 id : impl_->udp->take_accepted()) {
            impl_->udp->close(id);
        }
    }
    // Close any sockets/streams that connected before launch but never completed Join.
    for (Conn& c : impl_->conns) {
        if (c.uid == kEveryone) {
            c.close();
        }
    }
    erase_closed(impl_->conns);
}

std::vector<LobbyEvent> LobbyNet::poll(i64 now_ms) {
    std::vector<LobbyEvent> events;
    std::swap(events, impl_->pending);
    // Over UDP: what came, before the lobby reads it; and after, what the
    // lobby answered goes at once
    if (impl_->udp) impl_->udp->pump(now_ms);
    if (impl_->is_host) impl_->host_poll(now_ms, events);
    else if (!impl_->conns.empty()) impl_->client_poll(now_ms, events);
    if (impl_->udp) impl_->udp->pump(now_ms);
    return events;
}

void LobbyNet::Impl::accept_all(i64 now, std::vector<Conn>& into) {
    while (listen_fd != kInvalidSocket && net::readable(listen_fd)) {
        sockaddr_in from{};
        socklen_t len = sizeof(from);
        const socket_t s = accept(listen_fd, reinterpret_cast<sockaddr*>(&from), &len);
        if (s == kInvalidSocket) break;
        net::set_blocking(s, false);
        net::configure_stream(s);
        Conn c;
        c.fd = s;
        c.seen = {ntohl(from.sin_addr.s_addr), ntohs(from.sin_port)};
        c.last_heard = c.since = now;
        admit(into, std::move(c));
    }
    if (!udp) return;
    for (const u32 id : udp->take_accepted()) {
        if (joining_closed) {
            udp->close(id);
            continue;
        }
        Conn c;
        c.udp = udp.get();
        c.stream = id;
        c.seen = udp->address(id);
        c.last_heard = c.since = now;
        admit(into, std::move(c));
    }
}

void LobbyNet::Impl::host_poll(i64 now, std::vector<LobbyEvent>& events) {
    // Accept whoever is waiting (until the game starts)
    accept_all(now, conns);
    std::vector<Conn*> open;
    open.reserve(conns.size());
    for (Conn& c : conns) open.push_back(&c);
    flush_all(open);
    read_all(open);
    for (size_t i = 0; i < conns.size(); ++i) {
        std::vector<std::vector<u8>> frames;
        std::swap(frames, conns[i].frames);
        for (const auto& f : frames) {
            if (!conns[i].open()) break;
            conns[i].last_heard = now;
            host_frame(conns[i], f, now, events);
        }
    }
    drop_late(conns, now);
    // Those gone: the others hear of it
    for (Conn& c : conns) {
        if (c.open() || c.uid == kEveryone) continue;
        const u32 uid = c.uid;
        c.uid = kEveryone;
        if (!find_peer(uid)) continue; // ejected: already told
        tell_others(uid, Writer(Msg::PeerLeft).u32v(uid).out());
        remove_peer(uid, events);
    }
    erase_closed(conns);
    // Keep each player's ping and quiet current
    for (Conn& c : conns) {
        if (c.uid == kEveryone || (c.last_ping >= 0 && now - c.last_ping < kPingIntervalMs))
            continue;
        c.last_ping = now;
        c.send(Writer(Msg::Ping).u64v(static_cast<u64>(now)).out());
    }
    open.clear();
    for (Conn& c : conns) open.push_back(&c);
    flush_all(open);
    for (LobbyPeer& p : peers)
        if (const Conn* c = conn_of(p.uid)) {
            p.last_heard_ms = c->last_heard;
            p.ping_ms = c->ping_ms;
        }
}

void LobbyNet::Impl::host_frame(Conn& c, const std::vector<u8>& f, i64 now,
                                std::vector<LobbyEvent>& events) {
    Reader r(f);
    const auto type = r.u8v();
    if (!type) return;
    switch (static_cast<Msg>(*type)) {
    case Msg::Join: {
        if (joining_closed) {
            c.send(Writer(Msg::Rejected).str("GameStarted").out());
            c.close();
            return;
        }
        const auto name = r.str();
        // The uid a matchmaking client gave the player, if it has one
        const auto has_uid = r.u8v();
        const auto wanted = r.u32v();
        if (!name || !has_uid || !wanted || c.uid != kEveryone) return;
        const auto protocol = r.u8v();
        const auto own_ip = r.u32v();
        const auto own_port = r.u32v();
        if (!protocol || *protocol != kProtocol || !own_ip || !own_port) {
            c.send(Writer(Msg::Rejected).str("WrongVersion").out());
            c.close();
            return;
        }
        c.own = {*own_ip, static_cast<u16>(*own_port)};
        if (joined_count() >= max_connections) {
            c.send(Writer(Msg::Rejected).str("LobbyFull").out());
            c.close();
            return;
        }
        const auto taken = [&](u32 uid) {
            return uid == local_uid || uid == kEveryone || find_peer(uid) != nullptr;
        };
        if (*has_uid && taken(*wanted)) {
            c.send(Writer(Msg::Rejected).str("UidTaken").out());
            c.close();
            return;
        }
        while (taken(next_uid)) ++next_uid;
        const u32 uid = *has_uid ? *wanted : next_uid++;
        // Made unique against everyone here
        const std::string valid = unique_name(*name, [&](const std::string& n) {
            return same_no_case(n, local_name) ||
                   std::any_of(peers.begin(), peers.end(),
                               [&](const LobbyPeer& p) { return same_no_case(p.name, n); });
        });
        c.uid = uid;
        c.name = valid;
        Writer w(Msg::Welcome);
        w.u32v(local_uid).str(local_name).u32v(uid).str(valid).u64v(hosted_time);
        w.u32v(static_cast<u32>(peers.size()));
        for (const LobbyPeer& p : peers) {
            // Each learns where the other is, and the key only the two have
            const u64 key = random_key();
            Conn* other = conn_of(p.uid);
            w.u32v(p.uid).str(p.name).reach(other ? reach(*other, c) : UdpAddress{}, key);
            if (other)
                other->send(Writer(Msg::PeerJoined)
                                .u32v(uid)
                                .str(valid)
                                .reach(reach(c, *other), key)
                                .out());
        }
        c.send(w.out());
        LobbyPeer p;
        p.uid = uid;
        p.name = valid;
        p.last_heard_ms = now;
        peers.push_back(p);
        events.push_back({LobbyEvent::Kind::PeerJoined, uid, valid, {}, {}});
        return;
    }
    case Msg::Data: {
        (void)r.u32v(); // the sender's claim: it is who its connection is
        const auto to = r.u32v();
        const auto payload = r.bytes();
        if (!to || !payload || c.uid == kEveryone) return;
        const u32 from = c.uid;
        if (*to == local_uid || *to == kEveryone)
            events.push_back({LobbyEvent::Kind::Data, from, c.name, {}, *payload});
        const std::vector<u8> relay = Writer(Msg::Data).u32v(from).u32v(*to).bytes(*payload).out();
        if (*to == kEveryone) tell_others(from, relay);
        else if (*to != local_uid)
            if (Conn* target = conn_of(*to)) target->send(relay);
        return;
    }
    case Msg::Established:
        if (c.uid != kEveryone)
            events.push_back({LobbyEvent::Kind::PeerEstablished, c.uid, c.name, {}, {}});
        return;
    case Msg::Game: {
        (void)r.u32v(); // as Data: the connection says who
        const auto number = r.u32v();
        const auto count = r.u32v();
        if (!number || !count || *count > peers.size() || c.uid == kEveryone) return;
        std::vector<u32> relay_to;
        for (u32 k = 0; k < *count; ++k) {
            const auto uid = r.u32v();
            if (!uid) return;
            relay_to.push_back(*uid);
        }
        const auto payload = r.bytes();
        if (!payload) return;
        const u32 from = c.uid;
        if (!take_frame(from, *number, *payload)) {
            spdlog::warn("[lobby] player {} sent more game messages than may wait; closing", from);
            c.close();
            return;
        }
        const std::vector<u8> relay = game_message(from, *number, {}, *payload);
        for (const u32 uid : relay_to) {
            if (Conn* to = uid == from ? nullptr : conn_of(uid)) {
                to->send(relay);
            }
        }
        return;
    }
    case Msg::Resume: {
        (void)r.u32v();
        const auto to = r.u32v();
        const auto held = r.u32v();
        const auto answer = r.u8v();
        if (!to || !held || !answer || c.uid == kEveryone || *to == c.uid) return;
        if (Conn* target = conn_of(*to))
            target->send(Writer(Msg::Resume).u32v(c.uid).u32v(*to).u32v(*held).u8v(*answer).out());
        return;
    }
    case Msg::Ping: {
        const auto stamp = r.u64v();
        if (stamp) c.send(Writer(Msg::Pong).u64v(*stamp).out());
        return;
    }
    case Msg::Pong: {
        const auto stamp = r.u64v();
        if (stamp && now >= static_cast<i64>(*stamp))
            c.ping_ms = static_cast<u32>(now - static_cast<i64>(*stamp));
        return;
    }
    default: return; // not a client's to send
    }
}

bool LobbyNet::Impl::read_link(Reader& r, u32 uid) {
    const auto ip = r.u32v();
    const auto at_port = r.u32v();
    const auto key = r.u64v();
    if (!ip || !at_port || !key) return false;
    if (uid == local_uid || uid == host_uid || link_of(uid) || links.size() >= kMostLinks)
        return true;
    Link l;
    l.uid = uid;
    l.key = *key;
    l.at = {*ip != 0 ? *ip : host_at.ip, static_cast<u16>(*at_port)};
    if (const auto told = given.find(uid); told != given.end()) l.at = told->second;
    links.push_back(std::move(l));
    return true;
}

void LobbyNet::Impl::send_frame_to(u32 uid, u32 number, const std::vector<u8>& payload) {
    if (Link* l = link_of(uid); l && l->up)
        l->conn.send(game_message(local_uid, number, {}, payload));
    else if (Conn* host = host_conn()) host->send(game_message(local_uid, number, {uid}, payload));
}

void LobbyNet::Impl::ask_resume(u32 uid) {
    Link* l = link_of(uid);
    if (Conn* by = l && l->up ? &l->conn : host_conn())
        by->send(Writer(Msg::Resume).u32v(local_uid).u32v(uid).u32v(game_held[uid]).u8v(1).out());
}

void LobbyNet::Impl::resume(u32 uid, u32 held, bool answer, Conn& by, i64 now) {
    Link* l = link_of(uid);
    if (!l) return;
    if (l->resumes_since < 0 || now - l->resumes_since > kResumesMs) {
        l->resumes_since = now;
        l->resumes = 0;
    }
    if (++l->resumes > kMostResumes) return;
    // Back the way it came: this side may not know yet that the other is lost
    if (answer)
        by.send(Writer(Msg::Resume).u32v(local_uid).u32v(uid).u32v(game_held[uid]).u8v(0).out());
    if (!kept.empty() && kept.front().first > held + 1)
        spdlog::error("[lobby] {} holds this side's frames up to {}; those up to {} aren't kept",
                      name_of(uid), held, kept.front().first - 1);
    for (const auto& [number, payload] : kept)
        if (number > held) send_frame_to(uid, number, payload);
}

void LobbyNet::Impl::linked(Link& l) {
    l.up = true;
    l.conn.uid = l.uid;
    l.conn.name = name_of(l.uid);
    spdlog::info("[lobby] linked to {} (uid {})", l.conn.name, l.uid);
    ask_resume(l.uid);
}

void LobbyNet::Impl::take_callers(i64 now) {
    accept_all(now, callers);
    std::vector<Conn*> open;
    open.reserve(callers.size());
    for (Conn& c : callers) open.push_back(&c);
    read_all(open);
    for (Conn& c : callers) {
        if (c.frames.empty()) continue;
        // Its hello, and nothing more until it is answered. The host's word of
        // it may be yet to come: then it waits
        Reader r(c.frames.front());
        const auto type = r.u8v();
        const auto uid = r.u32v();
        const auto key = r.u64v();
        if (!c.open() || !type || static_cast<Msg>(*type) != Msg::LinkHello || !uid || !key) {
            c.close();
            continue;
        }
        Link* l = link_of(*uid);
        if (!l) continue;
        if (l->key != *key || *uid < local_uid) {
            c.close();
            continue;
        }
        l->conn.close();
        l->conn = std::exchange(c, Conn{});
        l->conn.frames.clear();
        l->conn.send(Writer(Msg::LinkWelcome).u32v(local_uid).u64v(l->key).out());
        linked(*l);
    }
    drop_late(callers, now);
    erase_closed(callers);
}

void LobbyNet::Impl::call(Link& l, i64 now) {
    if (l.up || l.at.port == 0) return;
    if (l.uid > local_uid) {
        // It calls this side, whose router may need opening for it
        if (!udp || l.calls >= kMostOpenWays || now < l.next_call) return;
        ++l.calls;
        l.next_call = now + kOpenWayMs;
        udp->open_way(l.at);
        return;
    }
    if (!l.conn.open()) {
        if (l.calls >= kMostCalls || now < l.next_call || now < next_any_call) return;
        ++l.calls;
        l.called = now;
        l.next_call = now + kCallAgainMs;
        next_any_call = now + kBetweenCallsMs;
        l.hello_said = false;
        l.conn = Conn{};
        if (udp) {
            l.conn.udp = udp.get();
            l.conn.stream = udp->connect(l.at, now);
        } else {
            l.conn.fd = start_connect(l.at);
            l.conn.connecting = true;
            if (l.conn.fd == kInvalidSocket) return;
        }
    }
    if (!l.conn.udp && l.conn.connecting) finish_connect(l.conn);
    if (l.conn.open() && !l.conn.is_connecting() && !l.hello_said) {
        l.hello_said = true;
        l.conn.last_heard = now;
        l.conn.send(Writer(Msg::LinkHello).u32v(local_uid).u64v(l.key).out());
    }
    if (now - l.called > kJoinTimeoutMs) l.conn.close();
}

void LobbyNet::Impl::link_frame(Link& l, const std::vector<u8>& f, i64 now,
                                std::vector<LobbyEvent>& events) {
    Reader r(f);
    const auto type = r.u8v();
    if (!type) return;
    if (!l.up) {
        const auto uid = r.u32v();
        const auto key = r.u64v();
        if (static_cast<Msg>(*type) == Msg::LinkWelcome && l.hello_said && uid == l.uid &&
            key == l.key)
            linked(l);
        else l.conn.close(); // not who the host said is there
        return;
    }
    switch (static_cast<Msg>(*type)) {
    case Msg::Game: {
        (void)r.u32v(); // the link says who
        const auto number = r.u32v();
        const auto count = r.u32v();
        if (!number || !count || *count != 0) return;
        if (auto payload = r.bytes()) take_frame(l.uid, *number, std::move(*payload));
        return;
    }
    case Msg::Resume: {
        (void)r.u32v();
        (void)r.u32v();
        const auto held = r.u32v();
        const auto answer = r.u8v();
        if (held && answer) resume(l.uid, *held, *answer != 0, l.conn, now);
        return;
    }
    case Msg::Data: {
        (void)r.u32v();
        (void)r.u32v();
        if (const auto payload = r.bytes())
            events.push_back({LobbyEvent::Kind::Data, l.uid, name_of(l.uid), {}, *payload});
        return;
    }
    case Msg::Ping:
        if (const auto stamp = r.u64v()) l.conn.send(Writer(Msg::Pong).u64v(*stamp).out());
        return;
    case Msg::Pong:
        if (const auto stamp = r.u64v(); stamp && now >= static_cast<i64>(*stamp))
            l.conn.ping_ms = static_cast<u32>(now - static_cast<i64>(*stamp));
        return;
    default: return; // the host's to send
    }
}

void LobbyNet::Impl::poll_links(i64 now, std::vector<LobbyEvent>& events) {
    take_callers(now);
    for (Link& l : links) call(l, now);
    std::vector<Conn*> open;
    for (Link& l : links)
        if (l.conn.open() && !l.conn.is_connecting()) open.push_back(&l.conn);
    flush_all(open);
    read_all(open);
    for (Link& l : links) {
        for (const auto& f : std::exchange(l.conn.frames, {})) {
            l.conn.last_heard = now;
            link_frame(l, f, now, events);
        }
        // Its way may be lost where the host's isn't
        if (l.up && l.conn.udp && l.conn.open() && host_conn() &&
            udp->quiet_ms(l.conn.stream) > kLinkQuietMs)
            l.conn.close();
        if (l.up && !l.conn.open()) {
            spdlog::warn("[lobby] the link to {} (uid {}) is gone", name_of(l.uid), l.uid);
            l.up = false;
            l.calls = 0;
            l.next_call = now + kCallAgainMs;
            ask_resume(l.uid);
        }
        if (l.up && (l.conn.last_ping < 0 || now - l.conn.last_ping >= kPingIntervalMs)) {
            l.conn.last_ping = now;
            l.conn.send(Writer(Msg::Ping).u64v(static_cast<u64>(now)).out());
        }
    }
    if (host_gone < 0 || now - host_gone < kLinkGraceMs) return;
    // Without the host, who isn't linked is out of reach
    std::vector<u32> unreached;
    for (const LobbyPeer& p : peers)
        if (const Link* l = link_of(p.uid); !l || !l->up) unreached.push_back(p.uid);
    for (const u32 uid : unreached) {
        cut_link(uid);
        remove_peer(uid, events);
    }
}

void LobbyNet::Impl::client_poll(i64 now, std::vector<LobbyEvent>& events) {
    if (done) return;
    Conn& host = conns.front();
    if (join_started < 0) join_started = now;
    // The connection, completing
    const auto say_join = [&] {
        host.last_heard = now;
        host.send(Writer(Msg::Join)
                      .str(local_name)
                      .u8v(wanted_uid ? 1 : 0)
                      .u32v(wanted_uid.value_or(0))
                      .u8v(kProtocol)
                      .u32v(own.ip)
                      .u32v(own.port)
                      .out());
    };
    if (host.udp && !join_said) {
        // Over UDP: a hello until the host answers (a pump may open the
        // stream before this looks, so what is kept is whether Join went)
        if (host.stream == 0) host.stream = udp->connect(host.to, now);
        const auto state = udp->state(host.stream);
        if (state == ReliableUdp::State::Open) {
            say_join();
            join_said = true;
        } else if (state == ReliableUdp::State::Closed) {
            host.close();
        }
        if (host.open() && !join_said && now - join_started > kJoinTimeoutMs) host.close();
        if (!host.open()) {
            done = true;
            events.push_back({LobbyEvent::Kind::ConnectionFailed, 0, {}, "HostLeft", {}});
            return;
        }
        if (!join_said) return;
    } else if (!host.udp && host.connecting) {
        finish_connect(host);
        if (host.open() && !host.connecting) say_join();
        if (host.open() && host.connecting && now - join_started > kJoinTimeoutMs) host.close();
        if (!host.open()) {
            done = true;
            events.push_back({LobbyEvent::Kind::ConnectionFailed, 0, {}, "HostLeft", {}});
            return;
        }
        if (host.connecting) return;
    }
    if (host_gone < 0) {
        std::vector<Conn*> one{&host};
        flush_all(one);
        read_all(one);
        for (const auto& f : std::exchange(host.frames, {})) {
            host.last_heard = now;
            host_said(f, now, events);
            if (done) return; // refused, or kicked
        }
        if (!host.open()) {
            // The host is gone. A game plays on without it
            if (in_game && welcomed) {
                host_gone = now;
                remove_peer(host_uid, events);
            } else {
                done = true;
                welcomed = false;
                peers.clear();
                for (Link& l : links) l.conn.close();
                links.clear();
                events.push_back({LobbyEvent::Kind::ConnectionFailed, 0, {}, "HostLeft", {}});
                return;
            }
        } else if (host.last_ping < 0 || now - host.last_ping >= kPingIntervalMs) {
            host.last_ping = now;
            host.send(Writer(Msg::Ping).u64v(static_cast<u64>(now)).out());
        }
    }
    if (welcomed) poll_links(now, events);
    host.flush_write();
    // Who isn't linked is heard through the host: its ping and quiet are theirs
    for (LobbyPeer& p : peers) {
        const Link* l = link_of(p.uid);
        const Conn& by = l && l->up ? l->conn : host;
        p.last_heard_ms = by.last_heard;
        p.ping_ms = by.ping_ms;
    }
}

void LobbyNet::Impl::host_said(const std::vector<u8>& f, i64 now, std::vector<LobbyEvent>& events) {
    Conn& host = conns.front();
    Reader r(f);
    const auto type = r.u8v();
    if (!type) return;
    switch (static_cast<Msg>(*type)) {
    case Msg::Welcome: {
        const auto host_id = r.u32v();
        const auto host_name = r.str();
        const auto my_uid = r.u32v();
        const auto my_name = r.str();
        const auto hosted = r.u64v();
        const auto count = r.u32v();
        if (!host_id || !host_name || !my_uid || !my_name || !hosted || !count || welcomed) return;
        host_uid = *host_id;
        local_uid = *my_uid;
        local_name = *my_name;
        hosted_time = *hosted;
        peers.clear();
        LobbyPeer h;
        h.uid = host_uid;
        h.name = *host_name;
        h.last_heard_ms = now;
        peers.push_back(h);
        for (u32 k = 0; k < *count; ++k) {
            const auto uid = r.u32v();
            const auto name = r.str();
            if (!uid || !name || !read_link(r, *uid)) break;
            LobbyPeer p;
            p.uid = *uid;
            p.name = *name;
            peers.push_back(p);
        }
        welcomed = true;
        events.push_back({LobbyEvent::Kind::ConnectedToHost, local_uid, local_name, {}, {}});
        return;
    }
    case Msg::Rejected:
    case Msg::Kick: {
        const auto reason = r.str();
        events.push_back({LobbyEvent::Kind::Ejected, 0, {}, reason ? *reason : "", {}});
        host.close();
        done = true;
        welcomed = false;
        peers.clear();
        for (Link& l : links) l.conn.close();
        links.clear();
        return;
    }
    case Msg::PeerJoined: {
        const auto uid = r.u32v();
        const auto name = r.str();
        if (!uid || !name || find_peer(*uid) || !read_link(r, *uid)) return;
        LobbyPeer p;
        p.uid = *uid;
        p.name = *name;
        peers.push_back(p);
        events.push_back({LobbyEvent::Kind::PeerJoined, *uid, *name, {}, {}});
        return;
    }
    case Msg::PeerLeft:
        if (const auto uid = r.u32v()) {
            cut_link(*uid);
            remove_peer(*uid, events);
        }
        return;
    case Msg::Data: {
        const auto from = r.u32v();
        (void)r.u32v();
        const auto payload = r.bytes();
        if (from && payload)
            events.push_back({LobbyEvent::Kind::Data, *from, name_of(*from), {}, *payload});
        return;
    }
    case Msg::Game: {
        const auto from = r.u32v();
        const auto number = r.u32v();
        const auto count = r.u32v();
        if (!from || !number || !count || *count != 0 || !find_peer(*from)) return;
        const auto payload = r.bytes();
        if (payload && !take_frame(*from, *number, *payload) && *from == host_uid && host.open()) {
            spdlog::warn("[lobby] the host sent more game messages than may wait; closing");
            host.close();
        }
        return;
    }
    case Msg::Resume: {
        const auto from = r.u32v();
        const auto to = r.u32v();
        const auto held = r.u32v();
        const auto answer = r.u8v();
        if (from && to && held && answer && *to == local_uid)
            resume(*from, *held, *answer != 0, host, now);
        return;
    }
    case Msg::Ping:
        if (const auto stamp = r.u64v()) host.send(Writer(Msg::Pong).u64v(*stamp).out());
        return;
    case Msg::Pong:
        if (const auto stamp = r.u64v(); stamp && now >= static_cast<i64>(*stamp))
            host.ping_ms = static_cast<u32>(now - static_cast<i64>(*stamp));
        return;
    default: return;
    }
}

bool LobbyNet::hosting() const {
    return impl_->is_host;
}
bool LobbyNet::joined() const {
    return !impl_->is_host && impl_->welcomed && !impl_->done;
}
u32 LobbyNet::local_uid() const {
    return impl_->local_uid;
}
const std::string& LobbyNet::local_name() const {
    return impl_->local_name;
}
u32 LobbyNet::host_uid() const {
    return impl_->host_uid;
}
u16 LobbyNet::port() const {
    return impl_->port;
}
u64 LobbyNet::hosted_time() const {
    return impl_->hosted_time;
}
const std::vector<LobbyPeer>& LobbyNet::peers() const {
    return impl_->peers;
}

const LobbyPeer* LobbyNet::peer(u32 uid) const {
    for (const LobbyPeer& p : impl_->peers)
        if (p.uid == uid) return &p;
    return nullptr;
}

LobbyGameTransport::LobbyGameTransport(std::unique_ptr<LobbyNet> net, std::function<i64()> clock)
    : net_(std::move(net)), clock_(std::move(clock)) {
    net_->start_game();
}

void LobbyGameTransport::broadcast(const std::vector<u8>& msg) {
    net_->send_game(msg);
}

std::vector<NetMessage> LobbyGameTransport::receive() {
    for (LobbyEvent& e : net_->poll(clock_())) {
        if (e.kind == LobbyEvent::Kind::PeerLeft) {
            spdlog::warn("[mp] {} (uid {}) left the game", e.name, e.uid);
            lost_.push_back(e.uid);
        } else if (e.kind == LobbyEvent::Kind::ConnectionFailed) {
            spdlog::warn("[mp] the connection to the host is gone");
            lost_.push_back(net_->host_uid());
        } else if (e.kind == LobbyEvent::Kind::Ejected) {
            spdlog::warn("[mp] the host ejected this player ({})", e.reason);
        } else if (e.kind == LobbyEvent::Kind::Data) {
            data_.push_back(std::move(e));
        }
    }
    std::vector<NetMessage> messages = net_->take_game();
    if (!sources_.empty()) {
        std::erase_if(messages, [&](NetMessage& m) {
            const auto source = sources_.find(m.sender);
            if (source == sources_.end()) return true; // plays no part in this game
            m.sender = source->second;
            return false;
        });
    }
    return messages;
}

std::vector<LobbyEvent> LobbyGameTransport::take_data() {
    std::vector<LobbyEvent> data;
    std::swap(data, data_);
    return data;
}

std::vector<u32> LobbyGameTransport::take_lost() {
    return std::exchange(lost_, {});
}

std::string LobbyNet::valid_player_name(u32 uid, const std::string& name) const {
    return sim::valid_player_name(uid, name, impl_->local_uid, impl_->local_name, impl_->peers);
}

std::string valid_player_name(u32 uid, const std::string& name, u32 local_uid,
                              const std::string& local_name, const std::vector<LobbyPeer>& peers) {
    return unique_name(name, [&](const std::string& n) {
        if (uid != local_uid && same_no_case(n, local_name)) return true;
        return std::any_of(peers.begin(), peers.end(), [&](const LobbyPeer& p) {
            return p.uid != uid && same_no_case(p.name, n);
        });
    });
}

} // namespace osc::sim
