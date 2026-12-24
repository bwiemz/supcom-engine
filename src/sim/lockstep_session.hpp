#pragma once

#include "core/types.hpp"
#include "sim/command_scheduler.hpp"
#include "sim/sim_state.hpp"

#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace osc::sim {

class SimState;
class INetTransport;
class ByteReader;

/// Drives a SimState in deterministic lockstep with remote peers over an
/// INetTransport.
///
/// Strict-lockstep model: each "frame" corresponds to one sim beat, and the sim
/// runs beat B only once every participant has confirmed frame B. A round is
/// two phases so peers exchange symmetrically:
///   1. send_frame()          — broadcast this peer's commands + confirmation
///   2. receive_and_advance() — ingest peers' frames, then beat as far as allowed
/// Each frame message also carries the sender's last beat's checksum, so
/// a divergence between clients is detected (desynced()).
///
/// A peer speaks only for itself. A message counts only when the source it
/// names is the one its connection belongs to (NetMessage::sender); a frame,
/// only when it is that peer's next and its commands are for its beat.
class LockstepSession {
public:
    /// A sim past tick 0 is a saved game each player restored (OE-128): the
    /// session takes up at its next tick, its scheduler's network state
    /// forgotten as the restore left it (CommandScheduler::
    /// forget_network_state).
    LockstepSession(SimState& sim, INetTransport& transport, u32 local_source,
                    const std::vector<u32>& all_sources);

    /// What saves the game when every player has agreed to (a
    /// kSaveGameCallback ran): called between ticks, after the tick it ran
    /// in, with the save's name. Each player writes their own copy.
    void set_save_handler(std::function<void(const std::string&)> handler) {
        save_handler_ = std::move(handler);
    }

    /// Queue a local order for the frame currently being entered. It is applied
    /// to the local sim immediately (scheduled) and broadcast on the next
    /// send_frame().
    void submit_local(const std::vector<EntityId>& unit_ids, const UnitCommand& cmd,
                      bool clear_existing);

    /// Queue a local SimCallback the same way: every peer runs it in the
    /// frame's beat, which it returns.
    u32 submit_local_callback(SimCallbackEntry callback);

    /// Phase 1: broadcast this peer's frame (queued commands + confirmation +
    /// last checksum) and confirm the frame locally.
    void send_frame();

    /// Phase 2: ingest peers' frames (commands + confirmations + checksums),
    /// then advance the sim while every peer has confirmed the next beat, at
    /// most kMaxBeatsPerCall; the rest run in the next calls.
    void receive_and_advance();

    u32 local_source() const { return local_source_; }
    u32 current_frame() const { return next_frame_; }
    bool desynced() const { return desynced_; }
    /// The first desync seen: its beat, and the checksum domains that
    /// differed (SimState::ChecksumParts::kNames), which say where to look.
    u32 desync_beat() const { return desync_beat_; }
    const std::vector<std::string>& desync_domains() const { return desync_domains_; }
    /// The first desync's beat checksums, each domain's folded into one:
    /// this peer's, then the peer's that differed (reported to a matchmaking
    /// client, as Moho's GPGNET_ReportDesync).
    std::pair<u64, u64> desync_hashes() const { return desync_hashes_; }

    // --- Pace (M218h) ---
    /// How many frames a peer runs ahead of its sim: two seconds' worth, as
    /// Moho's issue thread. Frames go out a round at a time, so their lead
    /// over the sim is the network's latency (the delay of a local order
    /// adapts to it); past this, a peer waits for the others, and the game
    /// runs at the slowest peer's pace rather than dropping it.
    static constexpr u32 kMaxLead = 20;
    /// A round brings a beat from each peer: two a call let a peer behind catch up.
    static constexpr u32 kMaxBeatsPerCall = 2;

    // --- Peer drop, by agreement (M198b) ---
    // A peer is dropped only when every survivor has ejected it (below): a
    // silent one is waited for, as Moho's client manager waits, and another
    // survivor's eject is only its report (Moho's ejectedBy). Survivors may
    // hold different last frames from it (it died mid-broadcast). So a
    // survivor that ejects it stops taking its frames and reports the last
    // one it holds, with the peer's recent frames. A survivor reports again
    // when another's report brings it further, and sends one that lags the
    // frames it lacks. Once every survivor reports the same last frame, all
    // apply the frames they missed, release the peer from the gate, and
    // defeat its army in the beat after -- the same beat on every survivor.
    //
    // Peers may go together, one of them having reported another's drop to
    // some survivors only. So a drop also waits until every survivor has
    // ejected all that this one has: none can then learn of a later frame
    // from a peer the others no longer hear.
    /// Sources newly declared dropped since the last call (drained on return).
    std::vector<u32> take_dropped();
    bool has_dropped(u32 src) const;

    // --- Eject (EjectSessionClient, M218e) ---
    /// This peer ejects `source` (a player's choice, or its connection
    /// closed): it reports the drop, which the survivors agree once each has
    /// ejected it. False for this peer itself, one dropped or ejected here
    /// already, no participant, or once this peer is ejected.
    bool eject(u32 source);
    /// The survivors that have ejected `source` (Moho's ejectedBy), this one
    /// or others: while its drop is agreed, and once it is. Sorted.
    std::vector<u32> ejectors(u32 source) const;
    /// Whether a survivor reports this peer dropped: its game is over, and
    /// it no longer ticks or drops anyone.
    bool ejected() const { return ejected_; }

    // --- Pause (M218f) ---
    // A pause, its resume and a single step are commands every peer runs in
    // the same beat (SimState::request_pause); paused, frames and beats go
    // on without ticks, as Moho's.
    u32 request_pause();
    u32 request_resume();
    u32 request_single_step();

    // --- Game speed (M218i) ---
    // Moho's: the lobby's GameSpeed fixes it ('normal' +0, 'fast' +4) or
    // lets the players change it ('adjustable'). A change is a message every
    // peer applies, the newest (by its clock) winning, a tie going to the
    // lower source, so all come to the same speed. A round is a tick's time
    // at that speed: the lead cap is counted in rounds scaled to it, so it
    // keeps its time.
    /// The game's speed option: its speed, and whether players may change it.
    void set_speed_option(i32 rate, bool adjustable);
    /// This peer asks for `rate` (-10 to +50): false if the speed is fixed.
    bool request_speed(i32 rate);
    /// The game's speed: 10^(speed/10) times normal.
    i32 speed() const { return speed_; }
    /// The speed the game runs at (Moho's GetSimRate): speed(), lowered to the
    /// slowest player's greatest, so that no one falls behind and catches up in fits.
    i32 pace() const;
    /// The greatest speed `source` can run the game at, as it last told (Moho's
    /// maxSP); kMaxSpeed until it has.
    i32 max_speed(u32 source) const;
    /// This peer's last `ticks` ticks took `ms`. Every kTimedTicks of them it
    /// tells the others what speed their average allows, if that is less than
    /// they know, or more by over one.
    void note_ticks(f64 ms, u32 ticks);
    static constexpr i32 kMinSpeed = -10;
    static constexpr i32 kMaxSpeed = 50;
    static constexpr u32 kTimedTicks = 30;
    struct SpeedChange {
        u32 source; ///< who asked
        i32 rate;
    };
    /// The changes this peer applied since the last call (Moho's
    /// NoteGameSpeedChanged), drained.
    std::vector<SpeedChange> take_speed_changes();

    struct Desync {
        u32 beat;
        u32 source;
    };
    /// Moho's SSyncData::mDesyncs, drained.
    std::vector<Desync> take_desyncs();

    /// Number of recent beats retained in checksum history before trimming.
    static constexpr u32 kKeepChecksumBeats = 128;
    /// Total entries currently held across local and peer checksum maps.
    size_t checksum_history_size() const { return my_checksums_.size() + peer_checksums_.size(); }

private:
    static constexpr u8 kFrameMessage = 0;
    static constexpr u8 kDropMessage = 1;
    static constexpr u8 kSpeedMessage = 4;
    static constexpr u8 kMaxSpeedMessage = 5;
    /// How many of a peer's latest frames are kept to relay if it drops. One
    /// peer may hold up to twice the greatest lead cap (200 rounds) more of
    /// its frames than another.
    static constexpr u32 kRelayFrames = 512;

    using Frames = std::map<u32, std::vector<ScheduledCommand>>; // frame -> commands

    /// A drop being agreed: each survivor's report of the dropped peer's last
    /// frame it holds (this one's own once it ejects the peer), and that
    /// peer's frames, merged from every report.
    struct DropVote {
        std::map<u32, u32> last_frame; // reporter -> frame
        Frames frames;
        /// The survivors have been sent every frame from this one to the last this peer holds.
        u32 relayed_from = 0;
    };

    SimState& sim_;
    INetTransport& transport_;
    u32 local_source_;
    std::vector<u32> all_sources_;
    std::unordered_map<u32, Frames> recent_frames_;
    std::map<u32, DropVote> drop_votes_; // sources being dropped, by source
    u32 next_frame_ = 1;                 // frame currently accepting input
    u32 first_frame_ = 1;                // the session's, every peer's first
    std::function<void(const std::string&)> save_handler_;
    std::vector<ScheduledCommand> pending_; // local commands for next_frame_
    using Parts = std::array<u64, SimState::ChecksumParts::kCount>;
    std::unordered_map<u32, Parts> my_checksums_; // beat -> local checksum, by domain
    std::unordered_map<u32, std::map<u32, Parts>> peer_checksums_; // beat -> source -> checksum
    u32 desync_beat_ = 0;
    std::vector<std::string> desync_domains_;
    std::pair<u64, u64> desync_hashes_{};
    bool desynced_ = false;
    std::vector<Desync> desyncs_;
    std::unordered_map<u32, u32> peer_confirmed_; // source -> last confirmed frame
    std::set<u32> out_of_turn_;                   // sources logged for a frame out of turn
    std::vector<u32> dropped_;                    // sources already declared dropped
    std::vector<u32> newly_dropped_;              // drained by take_dropped()
    std::map<u32, std::vector<u32>> dropped_by_;  // a dropped source's reporters
    bool ejected_ = false;                        // a survivor reports this peer dropped
    i32 speed_ = 0;
    bool adjustable_speed_ = false;
    u32 speed_clock_ = 0;     // the applied change's clock (Moho's mGameSpeedClock)
    u32 speed_requester_ = 0; // and who asked for it
    std::vector<SpeedChange> speed_changes_;
    std::map<u32, i32> max_speeds_; ///< by source, this peer's own too
    f64 timed_ms_ = 0;              ///< note_ticks', since the last average
    u32 timed_ticks_ = 0;

    u32 submit_local_command(const char* name);
    /// Apply a change if it is the newest (a tie: the lower source's).
    void apply_speed(u32 clock, u32 source, i32 rate);
    /// kMaxLead, in rounds at the game's speed.
    u32 lead_cap() const;

    bool ejecting(u32 source) const {
        const auto vote = drop_votes_.find(source);
        return vote != drop_votes_.end() && vote->second.last_frame.count(local_source_) > 0;
    }
    /// One of the game's command sources. A message naming any other (the
    /// engine's kEngineSource among them) is forged or corrupt.
    bool participant(u32 source) const {
        return std::binary_search(all_sources_.begin(), all_sources_.end(), source);
    }
    void take_frame(u32 sender, ByteReader& r);
    void take_speed(u32 sender, ByteReader& r);
    void take_max_speed(u32 sender, ByteReader& r);
    void begin_drop(u32 source);
    void take_drop_report(u32 sender, ByteReader& r);
    /// The last frame this peer had from `source` itself.
    u32 confirmed_from(u32 source) const;
    /// Take a report's frames that follow what this peer holds of `source`.
    void merge_frames(u32 source, DropVote& vote, Frames&& relayed) const;
    /// Report `source`'s last frame this peer holds, with its frames from
    /// `first` to `last` that fit one wire message: the newest of them, or the
    /// oldest. Returns how many went.
    size_t report_drop(u32 source, const DropVote& vote, u32 first, u32 last, bool newest);
    /// Send a survivor whose last frame of `source` is `theirs` the ones after it, unless they
    /// are already on their way.
    void bring_up(u32 source, DropVote& vote, u32 theirs);
    bool agreed(const DropVote& vote) const;
    void finalize_drops();
    void finalize_drop(u32 source, const DropVote& vote);

    void note_peer_checksum(u32 source, u32 beat, const Parts& parts);
    void record_local_checksum(u32 beat, const Parts& parts);
    /// Compare a beat's checksums; on the first desync, note its domains.
    void compare_checksums(u32 beat, u32 source, const Parts& mine, const Parts& theirs);
    void trim_checksums();
};

} // namespace osc::sim
