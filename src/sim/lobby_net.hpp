#pragma once

// A game lobby's network (M218a): what Moho's CLobby does for FA's lobby
// scripts, over TCP. The host listens and is uid 0; each player who joins
// gets the next uid (1, 2, ...) and a name made unique. Peers reach each
// other through the host, which relays their messages, so every peer reaches
// every other, whatever lies between them. Lua is the binding's business;
// this carries bytes.
//
// The clients also link to each other, as Moho meshes its peers. The host
// tells each where the others are, with a key for the pair; the one with the
// higher uid connects. A game's frames take the link where there is one and
// go through the host where there isn't. Each sender numbers its frames, and
// a receiver takes them only in turn: when a pair's way changes (a link comes
// up or is lost), each asks the other for those after the last it has. So the
// host may leave a game that is on, and the others play on over their links.
//
// Messages are framed as the lockstep's are (a u32 length, extract_wire_
// frames); each is a type byte, then its fields.

#include "core/types.hpp"
#include "sim/net_transport.hpp"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace osc::sim {

/// Another player in the lobby, as this side knows them.
struct LobbyPeer {
    u32 uid = 0;
    std::string name;
    /// The last ping's round trip, in ms: over the link to them, or the
    /// host's (their messages then come through it).
    u32 ping_ms = 0;
    /// When anything last came from them (over the link to them, or from the
    /// host), on poll's clock; -1 if nothing has.
    i64 last_heard_ms = -1;
};

/// Something poll() found.
struct LobbyEvent {
    enum class Kind : u8 {
        ConnectedToHost,  ///< welcomed: the local uid and name, the host's uid
        ConnectionFailed, ///< the host couldn't be reached, or was lost ("HostLeft")
        Ejected,          ///< refused ("LobbyFull") or kicked (the host's reason)
        PeerJoined,       ///< uid, name
        PeerLeft,         ///< uid, name
        Data,             ///< from uid (and name): payload
        PeerEstablished,  ///< the host's: player uid reaches everyone it knows of
    };
    Kind kind{};
    u32 uid = 0;
    std::string name;
    std::string reason;
    std::vector<u8> payload;
};

/// What a lobby's connections run over: TCP, or reliable streams over UDP
/// (M220c: FAF's ICE adapter relays UDP only, and Moho's "UDP" lobby is UDP).
enum class LobbyTransport : u8 { Tcp, Udp };

class LobbyNet {
public:
    /// Everyone: this uid (an addressed message's broadcast target).
    static constexpr u32 kEveryone = 0xFFFFFFFFu;
    /// How long a join waits for the host to answer, in ms.
    static constexpr i64 kJoinTimeoutMs = 10000;
    /// How often each side pings the other, in ms.
    static constexpr i64 kPingIntervalMs = 1000;
    /// How many connections that haven't joined are kept (the oldest goes for
    /// a new one), and how many from one address; each has kJoinTimeoutMs.
    static constexpr size_t kMaxStrangers = 64;
    static constexpr size_t kMaxStrangersFrom = 16;
    /// The host gone from a game, how long two clients may still take to link.
    static constexpr i64 kLinkGraceMs = 5000;
    /// How many of its own frames a client keeps, for a peer whose way to it changes.
    static constexpr size_t kKeptFrames = 1024;

    /// `max_connections`: the players who may join (Moho's maxConnections;
    /// one more is refused with "LobbyFull").
    LobbyNet(std::string local_name, u32 max_connections,
             LobbyTransport transport = LobbyTransport::Tcp);
    ~LobbyNet();
    LobbyNet(const LobbyNet&) = delete;
    LobbyNet& operator=(const LobbyNet&) = delete;

    /// The uid a matchmaking client gave this player (GPGNet, M220b), before
    /// hosting or joining: the host takes it as its own, and a joiner asks
    /// the host for it (one taken is refused, "UidTaken"). Without it, the
    /// host is 0 and numbers the players who join 1, 2, ...
    void set_local_uid(u32 uid);

    /// Listen on `port` (0: any free one) as the host (uid 0, or the one
    /// set). `hosted_time`
    /// goes to each player in their welcome (FA seeds the game with it).
    /// False if the port can't be listened on.
    bool host(u16 port, u64 hosted_time);
    /// Join the host at `address` (dotted IPv4) and `port`. The connection
    /// completes, and the welcome comes, through poll(). False if `address`
    /// is no address or no socket can be made. The other clients' links come
    /// to `local_port` (0, or one that is taken: any); over UDP it is the
    /// lobby's own, where an ICE adapter sends to it, and must be had.
    bool join(const std::string& address, u16 port, u16 local_port = 0);

    /// Send `payload` to one peer, or to kEveryone.
    void send(u32 to, const std::vector<u8>& payload);
    void broadcast(const std::vector<u8>& payload) { send(kEveryone, payload); }
    /// The host: remove a player, telling them `reason`. False for no such
    /// player, or not hosting.
    bool eject(u32 uid, const std::string& reason);

    /// A client, once its own part of joining is done (the scripts have had
    /// its ConnectionToHostEstablished, and sent what they send then): it
    /// tells the host it reaches everyone it knows of, as Moho's clients
    /// report the peers they have established (M220b). The host hears it
    /// after the client's data.
    void report_established();

    /// A client: where a matchmaking client says another is (its ICE adapter's
    /// port for them), rather than where the host sees them.
    void connect_to_peer(u32 uid, const std::string& address, u16 port);
    /// A client: close the link to another, and make none until told where they are again.
    void unlink(u32 uid);
    /// How many other clients this one is linked to.
    size_t links() const;
    /// Where a client's port for them is (0: none).
    u16 link_port() const;

    /// The game starts: a client then outlives its host, playing on with the
    /// clients it is linked to. The host's leaving is a PeerLeft, as is that
    /// of each client there is no link to.
    void start_game();
    /// This side is done with a player the game dropped: the host ejects them
    /// (telling them `reason`), a client closes its link to them (to the host:
    /// its connection).
    void cut_off(u32 uid, const std::string& reason);

    /// A launched game's lockstep frames (M218c), apart from the scripts'
    /// data: to every other player, over the link to them or through the host.
    void send_game(const std::vector<u8>& payload);
    /// The game frames poll() has read since the last call, in order, each with
    /// its sender's uid (the host knows a client by its connection, and says so
    /// as it relays).
    std::vector<NetMessage> take_game();
    /// The host, once the game starts: no more joins (the port stops
    /// listening, as Moho's connector goes to the game).
    void stop_joining();

    /// Accept, read, relay and keep alive; what happened since the last
    /// call. `now_ms`: a monotonic clock in milliseconds.
    std::vector<LobbyEvent> poll(i64 now_ms);

    bool hosting() const;
    /// A client the host has welcomed (and not lost).
    bool joined() const;
    u32 local_uid() const;
    const std::string& local_name() const;
    u32 host_uid() const;
    /// The host's listening port, or the port joined.
    u16 port() const;
    /// The host's, or (a client's) from its welcome.
    u64 hosted_time() const;
    /// The other players (never this side).
    const std::vector<LobbyPeer>& peers() const;
    const LobbyPeer* peer(u32 uid) const;

    /// Moho's MakeValidPlayerName: at most 24 characters (none: "Player"),
    /// and a number appended while the name is another player's (not
    /// `uid`'s), case aside.
    std::string valid_player_name(u32 uid, const std::string& name) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// LobbyNet::valid_player_name for a lobby known by its parts: the local
/// player's uid and name, and the other players (none once launched: Moho's
/// LaunchGame deletes its peers).
std::string valid_player_name(u32 uid, const std::string& name, u32 local_uid,
                              const std::string& local_name, const std::vector<LobbyPeer>& peers);

/// A launched game's connections (M218c): the lobby's, carrying the
/// lockstep's frames, as Moho's LaunchGame hands its peers' connections to
/// the game. Receiving polls the lobby, which keeps its keepalive going.
class LobbyGameTransport : public INetTransport {
public:
    /// `clock`: poll's monotonic milliseconds.
    LobbyGameTransport(std::unique_ptr<LobbyNet> net, std::function<i64()> clock);
    void broadcast(const std::vector<u8>& msg) override;
    std::vector<NetMessage> receive() override;
    /// The command source each player's uid plays: what any other sends is
    /// dropped. Unset, a uid is its player's source.
    void set_sources(std::map<u32, u32> sources) { sources_ = std::move(sources); }
    const LobbyNet& net() const { return *net_; }

    /// The game's messages outside the lockstep (chat, M218d): to one
    /// player, and what came since the last call (their Data events).
    void send_data(u32 to, const std::vector<u8>& payload) { net_->send(to, payload); }
    /// A player the game dropped is cut off (M218e), as Moho closes an
    /// ejected client's connection.
    void disconnect(u32 uid) { net_->cut_off(uid, "KickedByHost"); }
    std::vector<LobbyEvent> take_data();
    /// The players whose connection closed since the last call, by uid.
    std::vector<u32> take_lost();

private:
    std::unique_ptr<LobbyNet> net_;
    std::function<i64()> clock_;
    std::map<u32, u32> sources_; ///< uid -> command source
    std::vector<LobbyEvent> data_;
    std::vector<u32> lost_;
};

} // namespace osc::sim
