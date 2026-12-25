#include "sim/lockstep_session.hpp"
#include "sim/command_codec.hpp"

#include "sim/net_transport.hpp"
#include "sim/sim_state.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

#include <spdlog/spdlog.h>

namespace osc::sim {


LockstepSession::LockstepSession(SimState& sim, INetTransport& transport, u32 local_source,
                                 const std::vector<u32>& all_sources)
    : sim_(sim), transport_(transport), local_source_(local_source), all_sources_(all_sources),
      next_frame_(sim.beat_count() + 1), first_frame_(next_frame_) {
    if (std::find(all_sources_.begin(), all_sources_.end(), local_source) == all_sources_.end())
        all_sources_.push_back(local_source);
    std::sort(all_sources_.begin(), all_sources_.end());
    sim_.command_scheduler().set_lockstep(true);
    for (u32 s : all_sources) sim_.command_scheduler().add_source(s);
    sim_.command_scheduler().add_source(local_source);
    sim_.set_pause_holds(true); // until a peer resumes it
    sim_.set_issuing_source(local_source);
}

u32 LockstepSession::submit_local_command(const char* name) {
    SimCallbackEntry command;
    command.func_name = name;
    return submit_local_callback(std::move(command));
}

u32 LockstepSession::request_pause() {
    return submit_local_command(kRequestPauseCallback);
}

u32 LockstepSession::request_resume() {
    return submit_local_command(kResumeCallback);
}

u32 LockstepSession::request_single_step() {
    return submit_local_command(kSingleStepCallback);
}

void LockstepSession::set_speed_option(i32 rate, bool adjustable) {
    speed_ = rate;
    adjustable_speed_ = adjustable;
}

bool LockstepSession::request_speed(i32 rate) {
    if (!adjustable_speed_) return false;
    const u32 clock = speed_clock_ + 1;
    std::vector<u8> msg;
    ByteWriter w(msg);
    w.u8v(kSpeedMessage);
    w.u32v(local_source_);
    w.u32v(clock);
    w.u32v(static_cast<u32>(rate));
    transport_.broadcast(msg);
    apply_speed(clock, local_source_, rate); // as Moho's, which hears its own
    return true;
}

void LockstepSession::apply_speed(u32 clock, u32 source, i32 rate) {
    if (!adjustable_speed_) return;
    // Serial-number order (RFC 1982): every clock has a newer one
    const u32 ahead = clock - speed_clock_;
    if (ahead > 0x7FFFFFFFu || (ahead == 0 && source >= speed_requester_)) {
        return;
    }
    speed_clock_ = clock;
    speed_requester_ = source;
    speed_ = std::clamp(rate, kMinSpeed, kMaxSpeed); // whoever asked (a peer's message too)
    speed_changes_.push_back({source, speed_});
}

i32 LockstepSession::max_speed(u32 source) const {
    const auto told = max_speeds_.find(source);
    return told == max_speeds_.end() ? kMaxSpeed : told->second;
}

i32 LockstepSession::pace() const {
    i32 pace = speed_;
    for (const auto& [source, most] : max_speeds_)
        if (!has_dropped(source) && !ejecting(source)) pace = std::min(pace, most);
    return pace;
}

void LockstepSession::note_ticks(f64 ms, u32 ticks) {
    timed_ms_ += ms;
    timed_ticks_ += ticks;
    if (timed_ticks_ < kTimedTicks) return;
    const f64 average = std::exchange(timed_ms_, 0) / std::exchange(timed_ticks_, 0);
    constexpr f64 kNormalMs = SimState::SECONDS_PER_TICK * 1000.0;
    // (no time at all: any speed)
    const f64 allowed = average > 0 ? 10.0 * std::log10(kNormalMs / average) : f64{kMaxSpeed};
    const auto most =
        static_cast<i32>(std::clamp(std::floor(allowed), f64{kMinSpeed}, f64{kMaxSpeed}));
    // (an average that wavers about a whole speed doesn't set it to and fro)
    const i32 known = max_speed(local_source_);
    if (most >= known && most <= known + 1) return;
    max_speeds_[local_source_] = most;
    std::vector<u8> msg;
    ByteWriter w(msg);
    w.u8v(kMaxSpeedMessage);
    w.u32v(local_source_);
    w.u32v(static_cast<u32>(most));
    transport_.broadcast(msg);
}

std::vector<LockstepSession::SpeedChange> LockstepSession::take_speed_changes() {
    return std::exchange(speed_changes_, {});
}

std::vector<LockstepSession::Desync> LockstepSession::take_desyncs() {
    return std::exchange(desyncs_, {});
}

namespace {

/// How many rounds `normal` of them at normal speed are, at `speed` (its
/// scale held to 0.1..10: the frame loop runs a few rounds a frame at most)
u32 scaled_rounds(u32 normal, i32 speed) {
    const double scale = std::pow(10.0, std::clamp(speed, -10, 10) * 0.1);
    return std::max<u32>(1, static_cast<u32>(std::lround(normal * scale)));
}

} // namespace

namespace {

/// Whether `c` is one a frame may carry: a peer orders only for itself, and
/// only for its frame's beat (one for a beat already run would run on some
/// peers and not on others). Any other is forged or corrupt.
bool belongs(const ScheduledCommand& c, u32 source, u32 frame) {
    return c.source == source && c.exec_beat == frame;
}

} // namespace

u32 LockstepSession::lead_cap() const {
    return scaled_rounds(kMaxLead, pace());
}

void LockstepSession::submit_local(const std::vector<EntityId>& unit_ids, const UnitCommand& cmd,
                                   bool clear_existing) {
    ScheduledCommand sc;
    sc.exec_beat = next_frame_;
    sc.source = local_source_;
    sc.command = cmd;
    sc.unit_ids = unit_ids;
    sc.clear_existing = clear_existing;
    sim_.command_scheduler().submit(sc); // apply to local sim
    pending_.push_back(std::move(sc));    // and queue for broadcast
}

u32 LockstepSession::submit_local_callback(SimCallbackEntry callback) {
    ScheduledCommand sc;
    sc.exec_beat = next_frame_;
    sc.source = local_source_;
    sc.callback = std::move(callback);
    sim_.command_scheduler().submit(sc); // apply to local sim
    pending_.push_back(std::move(sc));   // and queue for broadcast
    return next_frame_;
}

void LockstepSession::send_frame() {
    // As far ahead of the sim as a peer runs: it waits for the others (its
    // orders wait in pending_)
    if (next_frame_ > sim_.beat_count() + lead_cap()) {
        return;
    }
    std::vector<u8> msg;
    ByteWriter w(msg);
    w.u8v(kFrameMessage);
    w.u32v(local_source_);
    w.u32v(next_frame_);

    // Attach the last beat's checksum for desync detection.
    const u32 last_beat = sim_.beat_count();
    auto it = my_checksums_.find(last_beat);
    // By domain, so a peer that differs can say what differs.
    if (last_beat > 0 && it != my_checksums_.end()) {
        w.u8v(1);
        w.u32v(last_beat);
        for (const u64 part : it->second) w.u64v(part);
    } else {
        w.u8v(0);
        w.u32v(0);
        for (size_t i = 0; i < SimState::ChecksumParts::kCount; ++i) w.u64v(0);
    }

    w.u32v(static_cast<u32>(pending_.size()));
    for (const auto& c : pending_) write_command(w, c);
    transport_.broadcast(msg);

    sim_.command_scheduler().confirm_frame(local_source_, next_frame_);
    pending_.clear();
    ++next_frame_;
}

void LockstepSession::take_max_speed(u32 sender, ByteReader& r) {
    const u32 source = r.u32v();
    const auto most = static_cast<i32>(r.u32v());
    if (r.ok() && source == sender && participant(source) && source != local_source_)
        max_speeds_[source] = std::clamp(most, kMinSpeed, kMaxSpeed);
}

void LockstepSession::take_speed(u32 sender, ByteReader& r) {
    const u32 source = r.u32v();
    const u32 clock = r.u32v();
    const auto rate = static_cast<i32>(r.u32v());
    if (r.ok() && source == sender && participant(source) && source != local_source_ &&
        !has_dropped(source))
        apply_speed(clock, source, rate);
}

void LockstepSession::take_frame(u32 sender, ByteReader& r) {
    const u32 source = r.u32v();
    // Only the game's sources play: a frame from any other (the engine's,
    // whose callbacks defeat armies, among them) would gate the scheduler
    // on a source that never confirms, and carry orders no player gave.
    // A dropped or ejected source's late frames would re-gate the
    // scheduler on it and move the last frame this peer reported
    if (source != sender || !participant(source) || has_dropped(source) || ejecting(source) ||
        source == local_source_) {
        return;
    }
    const u32 frame = r.u32v();
    // Its connection brings each frame once, in order. One again, or past
    // others that never came, would confirm beats whose orders this peer
    // hasn't, or add to one the others have run.
    const auto held = peer_confirmed_.find(source);
    if (frame != (held == peer_confirmed_.end() ? first_frame_ : held->second + 1)) {
        if (out_of_turn_.insert(source).second) // (once: it may send any number)
            spdlog::warn("[lockstep] peer source {} sent frame {} out of turn; ignored", source,
                         frame);
        return;
    }
    const u8 has_cs = r.u8v();
    const u32 cs_beat = r.u32v();
    Parts cs_parts{};
    for (u64& part : cs_parts) part = r.u64v();
    const u32 count = r.u32v();
    // Parse the whole frame before applying any of it: a malformed frame
    // must not leave half its commands scheduled.
    std::vector<ScheduledCommand> commands;
    for (u32 i = 0; i < count && r.ok(); ++i) {
        ScheduledCommand c;
        if (read_command(r, c) && belongs(c, source, frame)) commands.push_back(std::move(c));
        else r.fail();
    }
    if (!r.ok()) return; // malformed frame — ignore
    for (const auto& c : commands) sim_.command_scheduler().submit(c);
    sim_.command_scheduler().confirm_frame(source, frame);
    peer_confirmed_[source] = frame;
    if (has_cs) {
        note_peer_checksum(source, cs_beat, cs_parts);
    }
    // Kept to relay, should this peer drop before every survivor has it.
    auto& kept = recent_frames_[source];
    kept[frame] = std::move(commands);
    while (!kept.empty() && kept.begin()->first + kRelayFrames < frame) kept.erase(kept.begin());
}

void LockstepSession::receive_and_advance() {
    for (const NetMessage& message : transport_.receive()) {
        ByteReader r(message.bytes);
        switch (r.u8v()) {
        case kFrameMessage: take_frame(message.sender, r); break;
        case kDropMessage: take_drop_report(message.sender, r); break;
        case kSpeedMessage: take_speed(message.sender, r); break;
        case kMaxSpeedMessage: take_max_speed(message.sender, r); break;
        default: break;
        }
    }

    // Ejected, this peer's game is over: it neither ticks on nor drops the
    // others, as Moho's ejected client waits
    if (ejected_) return;

    finalize_drops();

    // Beat as far as every peer's confirmations allow.
    while (sim_.command_scheduler().ready_to_run(sim_.beat_count() + 1)) {
        sim_.tick();
        record_local_checksum(sim_.beat_count(), sim_.beat_checksum().values());
        // A save every player agreed to, as the tick it ran in left the game
        if (auto save = sim_.take_save_request(); save && save_handler_) save_handler_(*save);
    }
}

u32 LockstepSession::confirmed_from(u32 source) const {
    const auto confirmed = peer_confirmed_.find(source);
    return confirmed == peer_confirmed_.end() ? first_frame_ - 1 : confirmed->second;
}

namespace {

/// The last of an unbroken run of `frames` from `held` on.
template <typename Frames> u32 unbroken_to(const Frames& frames, u32 held) {
    for (auto it = frames.upper_bound(held); it != frames.end() && it->first == held + 1; ++it)
        ++held;
    return held;
}

} // namespace

void LockstepSession::merge_frames(u32 source, DropVote& vote, Frames&& relayed) const {
    const u32 held = ejecting(source) ? vote.last_frame.at(local_source_) : confirmed_from(source);
    // What this peer had since from the source itself, it keeps apart
    if (!ejecting(source)) vote.frames.erase(vote.frames.begin(), vote.frames.upper_bound(held));
    for (auto& [frame, commands] : relayed)
        // (no survivor can hold a frame further on: it would only take room)
        if (frame > held && frame - held <= kRelayFrames)
            vote.frames.emplace(frame, std::move(commands));
}

size_t LockstepSession::report_drop(u32 source, const DropVote& vote, u32 first, u32 last,
                                    bool newest) {
    // As many as fit one wire message (one over the limit would get this
    // peer dropped as hostile)
    std::vector<std::vector<u8>> encoded;
    size_t room = kMaxWireMessage - 256; // for the report's header, and the lobby's
    const auto add = [&](const auto& frame) {
        std::vector<u8> one;
        ByteWriter fw(one);
        fw.u32v(frame.first);
        fw.u32v(static_cast<u32>(frame.second.size()));
        for (const auto& c : frame.second) write_command(fw, c);
        if (one.size() > room) return false;
        room -= one.size();
        encoded.push_back(std::move(one));
        return true;
    };
    const auto begin = vote.frames.lower_bound(first);
    const auto end = last < first ? begin : vote.frames.upper_bound(last);
    if (newest) {
        for (auto it = end; it != begin && add(*std::prev(it)); --it) {}
        std::reverse(encoded.begin(), encoded.end());
    } else {
        for (auto it = begin; it != end && add(*it); ++it) {}
    }
    std::vector<u8> msg;
    ByteWriter w(msg);
    w.u8v(kDropMessage);
    w.u32v(local_source_);
    w.u32v(source);
    w.u32v(vote.last_frame.at(local_source_));
    w.u32v(static_cast<u32>(encoded.size()));
    for (const auto& one : encoded) msg.insert(msg.end(), one.begin(), one.end());
    transport_.broadcast(msg);
    return encoded.size();
}

void LockstepSession::bring_up(u32 source, DropVote& vote, u32 theirs) {
    const u32 mine = vote.last_frame.at(local_source_);
    if (theirs >= mine || theirs + 1 >= vote.relayed_from) return;
    // Frames neither holds can't come from here: those too old to have been
    // kept, which no peer the lead cap holds can lack
    if (!vote.frames.count(theirs + 1)) {
        spdlog::error("[lockstep] a survivor holds dropped peer {}'s frames up to {}, and this "
                      "peer has kept none after it",
                      source, theirs);
        return;
    }
    const size_t sent = report_drop(source, vote, theirs + 1, mine, false);
    // The rest goes when its next report asks
    if (theirs + 1 + sent >= vote.relayed_from) vote.relayed_from = theirs + 1;
}

void LockstepSession::begin_drop(u32 source) {
    if (source == local_source_ || has_dropped(source) || ejecting(source)) {
        return;
    }
    // Its own reports count no more, as Moho's ProcessEject drops its
    // requests
    for (auto it = drop_votes_.begin(); it != drop_votes_.end();) {
        it->second.last_frame.erase(source);
        it = it->second.last_frame.empty() ? drop_votes_.erase(it) : std::next(it);
    }
    // Nor do its checksums of beats this peer has yet to run: it may have run
    // them with orders no survivor has
    for (auto& [beat, by_source] : peer_checksums_) by_source.erase(source);
    DropVote& vote = drop_votes_[source];
    // The survivors' reports may have brought frames that never reached this
    // peer from the source itself
    const u32 confirmed = confirmed_from(source);
    vote.frames.erase(vote.frames.begin(), vote.frames.upper_bound(confirmed));
    if (auto kept = recent_frames_.find(source); kept != recent_frames_.end())
        vote.frames.merge(kept->second);
    const u32 last = unbroken_to(vote.frames, confirmed);
    vote.last_frame[local_source_] = last;

    // Report it: the last frame this peer holds, and the frames it has kept,
    // the newest first: they are the ones another survivor may have missed
    const auto keeps =
        static_cast<size_t>(std::distance(vote.frames.begin(), vote.frames.upper_bound(last)));
    const size_t sent = report_drop(source, vote, 0, last, true);
    vote.relayed_from = last + 1 - static_cast<u32>(sent);
    if (sent < keeps)
        spdlog::warn("[lockstep] drop report for source {} relays its newest {} of {} frames",
                     source, sent, keeps);
    spdlog::warn("[lockstep] dropping peer source {}: reported its frame {} to the survivors",
                 source, last);
    // One that has reported already may lack older frames than those
    u32 lowest = last;
    for (const auto& [reporter, theirs] : vote.last_frame) lowest = std::min(lowest, theirs);
    bring_up(source, vote, lowest);
}

void LockstepSession::take_drop_report(u32 sender, ByteReader& r) {
    const u32 reporter = r.u32v();
    const u32 source = r.u32v();
    const u32 last = r.u32v();
    const u32 frames = r.u32v();
    // Parse it whole first, as a frame.
    Frames relayed;
    for (u32 i = 0; i < frames && r.ok(); ++i) {
        const u32 frame = r.u32v();
        const u32 count = r.u32v();
        std::vector<ScheduledCommand> commands;
        for (u32 j = 0; j < count && r.ok(); ++j) {
            ScheduledCommand c;
            if (read_command(r, c) && belongs(c, source, frame)) commands.push_back(std::move(c));
            else r.fail();
        }
        relayed.emplace(frame, std::move(commands));
    }
    if (!r.ok() || reporter != sender || !participant(reporter) || !participant(source) ||
        reporter == local_source_ || reporter == source)
        return;
    // One this peer has ejected has no say, even in this peer's own drop
    if (has_dropped(reporter) || ejecting(reporter)) return;
    if (source == local_source_) {
        if (!ejected_)
            spdlog::error("[lockstep] peer {} reports this peer as dropped; the game can't "
                          "continue in sync",
                          reporter);
        ejected_ = true;
        return;
    }
    if (has_dropped(source)) return;
    DropVote& vote = drop_votes_[source];
    vote.last_frame[reporter] = last;
    merge_frames(source, vote, std::move(relayed));
    if (!ejecting(source)) return;
    // Brought further, this peer says so, with what brought it there: the
    // report may have reached no one else
    u32& mine = vote.last_frame.at(local_source_);
    if (const u32 now = unbroken_to(vote.frames, mine); now != mine) {
        const u32 first = std::exchange(mine, now) + 1;
        if (report_drop(source, vote, first, now, false) < now + 1 - first)
            vote.relayed_from = now + 1; // not all of them
    }
    bring_up(source, vote, last);
}

bool LockstepSession::agreed(const DropVote& vote) const {
    const auto mine = vote.last_frame.find(local_source_);
    if (mine == vote.last_frame.end()) return false; // this peer hasn't ejected it
    // By every survivor: every participant neither dropped nor ejected here
    return std::all_of(all_sources_.begin(), all_sources_.end(), [&](u32 s) {
        if (s == local_source_ || has_dropped(s) || ejecting(s)) return true;
        const auto theirs = vote.last_frame.find(s);
        if (theirs == vote.last_frame.end() || theirs->second != mine->second) return false;
        // ...which has ejected all that this one has
        return std::all_of(drop_votes_.begin(), drop_votes_.end(), [&](const auto& other) {
            return !ejecting(other.first) || other.second.last_frame.count(s) > 0;
        });
    });
}

void LockstepSession::finalize_drops() {
    // Finishing one can complete another, so go round until none is
    while (true) {
        const auto done = std::find_if(drop_votes_.begin(), drop_votes_.end(),
                                       [&](const auto& d) { return agreed(d.second); });
        if (done == drop_votes_.end()) return;
        const u32 source = done->first;
        const DropVote vote = std::move(done->second);
        drop_votes_.erase(done);
        finalize_drop(source, vote);
    }
}

void LockstepSession::finalize_drop(u32 source, const DropVote& vote) {
    // This peer ran no beat past the frames it had from the dropped one
    // itself: every survivor applies the same frames, up to the last they
    // agree on, before its defeat.
    const u32 last = vote.last_frame.at(local_source_);
    for (auto it = vote.frames.upper_bound(confirmed_from(source));
         it != vote.frames.end() && it->first <= last; ++it) {
        for (const auto& c : it->second) sim_.command_scheduler().submit(c);
    }
    sim_.command_scheduler().confirm_frame(source, last);
    sim_.command_scheduler().remove_source(source);
    dropped_.push_back(source);
    for (const auto& reporter : vote.last_frame) dropped_by_[source].push_back(reporter.first);
    newly_dropped_.push_back(source);
    recent_frames_.erase(source);

    // Its source ends in the beat after its last frame, on every survivor,
    // by the engine rather than any player (Moho's CommandSourceTerminated):
    // the armies it commanded lose it, and one left with no player is
    // abandoned (SimState::terminate_command_source).
    ScheduledCommand terminated;
    terminated.exec_beat = last + 1;
    terminated.source = kEngineSource;
    terminated.callback = SimCallbackEntry{};
    terminated.callback->func_name = kCommandSourceTerminatedCallback;
    terminated.callback->args["Source"] = static_cast<f64>(source);
    sim_.command_scheduler().submit(std::move(terminated));
    spdlog::warn("[lockstep] peer source {} (army {}) dropped after its frame {}; its source "
                 "ends in beat {}",
                 source, sim_.army_of_source(source), last, last + 1);
}

std::vector<u32> LockstepSession::take_dropped() {
    std::vector<u32> out;
    out.swap(newly_dropped_);
    return out;
}

bool LockstepSession::eject(u32 source) {
    if (ejected_ || source == local_source_ || has_dropped(source) || ejecting(source) ||
        std::find(all_sources_.begin(), all_sources_.end(), source) == all_sources_.end()) {
        return false;
    }
    spdlog::warn("[lockstep] ejecting peer source {}", source);
    begin_drop(source);
    finalize_drops(); // this peer may be its only survivor
    return true;
}

std::vector<u32> LockstepSession::ejectors(u32 source) const {
    std::vector<u32> out;
    if (const auto vote = drop_votes_.find(source); vote != drop_votes_.end()) {
        for (const auto& reporter : vote->second.last_frame) out.push_back(reporter.first);
    } else if (const auto by = dropped_by_.find(source); by != dropped_by_.end()) {
        out = by->second;
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool LockstepSession::has_dropped(u32 src) const {
    return std::find(dropped_.begin(), dropped_.end(), src) != dropped_.end();
}

void LockstepSession::note_peer_checksum(u32 source, u32 beat, const Parts& parts) {
    peer_checksums_[beat][source] = parts;
    auto it = my_checksums_.find(beat);
    if (it != my_checksums_.end()) {
        compare_checksums(beat, source, it->second, parts);
    }
    trim_checksums();
}

void LockstepSession::record_local_checksum(u32 beat, const Parts& parts) {
    my_checksums_[beat] = parts;
    auto it = peer_checksums_.find(beat);
    if (it != peer_checksums_.end()) {
        for (const auto& [source, theirs] : it->second) {
            compare_checksums(beat, source, parts, theirs);
        }
    }
    trim_checksums();
}

void LockstepSession::trim_checksums() {
    const u32 cur = sim_.beat_count();
    if (cur <= kKeepChecksumBeats) return;
    const u32 keep_from = cur - kKeepChecksumBeats;
    std::erase_if(my_checksums_, [keep_from](const auto& kv) { return kv.first < keep_from; });
    std::erase_if(peer_checksums_, [keep_from](const auto& kv) { return kv.first < keep_from; });
}

void LockstepSession::compare_checksums(u32 beat, u32 source, const Parts& mine,
                                        const Parts& theirs) {
    if (mine == theirs) {
        return;
    }
    desyncs_.push_back({beat, source});
    if (desynced_) {
        return;
    }
    desynced_ = true;
    desync_beat_ = beat;
    const auto fold = [](const Parts& parts) {
        u64 h = 0xcbf29ce484222325ull;
        for (const u64 part : parts) h = (h ^ part) * 0x100000001b3ull;
        return h;
    };
    desync_hashes_ = {fold(mine), fold(theirs)};
    std::string names;
    for (size_t i = 0; i < mine.size(); ++i) {
        if (mine[i] == theirs[i]) continue;
        desync_domains_.emplace_back(SimState::ChecksumParts::kNames[i]);
        names += (names.empty() ? "" : ", ") + desync_domains_.back();
    }
    spdlog::error("[lockstep] desync at beat {}: {} differ", beat, names);
}

} // namespace osc::sim
