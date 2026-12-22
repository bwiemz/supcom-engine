#pragma once

#include "core/types.hpp"

#include <set>
#include <utility>
#include <vector>

namespace osc::sim {

/// Wire framing for the lobby's TCP connections: each message is a little-endian u32
/// length, then that many bytes. Lockstep frames and drop reports are far
/// smaller than this; a peer that announces more is malformed or hostile (it
/// would have us buffer gigabytes waiting for the rest), and its connection
/// is dropped.
inline constexpr u32 kMaxWireMessage = 4u << 20;

/// Move every whole message at the front of `buf` into `out`, leaving a
/// partial one. False when the next message announces more than
/// kMaxWireMessage (the caller drops the connection).
bool extract_wire_frames(std::vector<u8>& buf, std::vector<std::vector<u8>>& out);

/// A message, and who the connection it came by says sent it. What the bytes
/// say of their sender is only a claim.
struct NetMessage {
    u32 sender = 0;
    std::vector<u8> bytes;
};

/// Abstract message transport for lockstep multiplayer. Messages are opaque
/// byte buffers broadcast to all other peers. The game's is the lobby's
/// connections (LobbyGameTransport); the loopback implementation below drives
/// in-process peers for tests.
class INetTransport {
public:
    virtual ~INetTransport() = default;
    /// Send a message to every other peer.
    virtual void broadcast(const std::vector<u8>& msg) = 0;
    /// Drain and return all messages received since the last call, each with its
    /// sender's command source.
    virtual std::vector<NetMessage> receive() = 0;
};

/// Shared in-process medium connecting several LoopbackTransport endpoints.
class LoopbackHub {
public:
    /// Register an endpoint; returns its id, the command source of the peer
    /// that sends from it.
    int add_endpoint() {
        inboxes_.emplace_back();
        return static_cast<int>(inboxes_.size()) - 1;
    }
    /// Deliver a message to every endpoint except the sender (and those
    /// whose link from it is down).
    void broadcast(int from, const std::vector<u8>& msg) {
        for (int i = 0; i < static_cast<int>(inboxes_.size()); ++i)
            if (i != from && !down_.count({from, i}))
                inboxes_[i].push_back({static_cast<u32>(from), msg});
    }
    /// Cut or restore the one-way link from `from` to `to` (tests: a peer that
    /// dies mid-broadcast reaches some peers and not others).
    void set_link(int from, int to, bool up) {
        if (up) down_.erase({from, to});
        else down_.insert({from, to});
    }
    /// Take all messages queued for an endpoint.
    std::vector<NetMessage> drain(int id) {
        std::vector<NetMessage> out;
        if (id >= 0 && id < static_cast<int>(inboxes_.size()))
            std::swap(out, inboxes_[static_cast<size_t>(id)]);
        return out;
    }

private:
    std::vector<std::vector<NetMessage>> inboxes_;
    std::set<std::pair<int, int>> down_;
};

/// INetTransport backed by a shared LoopbackHub (no real network).
class LoopbackTransport : public INetTransport {
public:
    LoopbackTransport(LoopbackHub& hub, int id) : hub_(&hub), id_(id) {}
    void broadcast(const std::vector<u8>& msg) override { hub_->broadcast(id_, msg); }
    std::vector<NetMessage> receive() override { return hub_->drain(id_); }

private:
    LoopbackHub* hub_;
    int id_;
};

} // namespace osc::sim
