#pragma once

#include "core/types.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/unit_command.hpp"

#include <algorithm>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

namespace osc::sim {

/// A player / AI / network command scheduled to execute in a specific sim beat.
/// This is the unit of deterministic replay and lockstep exchange: fed the same
/// stream, every client applies the same orders in the same beats.
/// The source of commands the engine itself issues on every peer at once (a
/// dropped player's defeat): never a lockstep participant, so the gate
/// doesn't wait on it, and it sorts after every player within a beat.
inline constexpr u32 kEngineSource = 0xFFFFFFFFu;

struct ScheduledCommand {
    u32 exec_beat = 0;          // beat in which the order is applied
    u32 source = 0;             // originating command source (player / peer / AI)
    u64 sequence = 0;           // submission order — deterministic tiebreak
    UnitCommand command;        // the order payload
    std::vector<EntityId> unit_ids; // entities that receive the order
    bool clear_existing = true; // replace the queue (fresh order) vs append (queued)
    /// A UI script's SimCallback instead of a unit order: run in the sim at
    /// exec_beat on every peer (see SimState::run_sim_callback).
    std::optional<SimCallbackEntry> callback;
};

/// Beat-keyed command buffer for deterministic — and lockstep-ready — command
/// execution. Commands are submitted for a future beat and dispatched in a
/// canonical order when that beat runs.
///
/// Single-player: one local source, non-lockstep, so `ready_to_run` is always
/// true and nothing ever stalls. Multiplayer: set lockstep and every peer must
/// `confirm_frame` each beat (an explicit empty confirmation is allowed) before
/// that beat may run — the classic "waiting for players" gate.
class CommandScheduler {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    /// Submit a command. Its sequence is assigned here (monotonic) and its
    /// source is registered as a participant.
    void submit(ScheduledCommand cmd) {
        if (cmd.source != kEngineSource) register_source(cmd.source);
        cmd.sequence = next_sequence_++;
        by_beat_[cmd.exec_beat].push_back(std::move(cmd));
    }

    /// Register a participating source without submitting a command, so that
    /// `ready_to_run` waits for its confirmations in lockstep mode.
    void add_source(u32 source) { register_source(source); }

    void set_sources(const std::vector<u32>& sources) {
        sources_.clear();
        for (const u32 source : sources) {
            register_source(source);
        }
    }

    /// Stop treating `source` as a participant (e.g. a dropped peer), so
    /// `ready_to_run` no longer waits on its confirmations.
    void remove_source(u32 source) {
        auto it = std::lower_bound(sources_.begin(), sources_.end(), source);
        if (it != sources_.end() && *it == source) sources_.erase(it);
        confirmed_frame_.erase(source);
    }

    /// Mark that `source` has submitted every command through `beat`.
    void confirm_frame(u32 source, u32 beat) {
        register_source(source);
        u32& c = confirmed_frame_[source];
        if (beat > c) {
            c = beat;
        }
    }

    /// True if the given beat may safely run: in non-lockstep mode always true;
    /// in lockstep mode, true once every known source has confirmed >= beat.
    bool ready_to_run(u32 beat) const {
        if (!lockstep_) return true;
        for (u32 s : sources_) {
            auto it = confirmed_frame_.find(s);
            if (it == confirmed_frame_.end() || it->second < beat) {
                return false;
            }
        }
        return true;
    }

    /// Dispatch (and remove) all commands due in `beat`, in canonical order
    /// (by source, then submission sequence), invoking `apply` for each.
    void dispatch_due(u32 beat, const std::function<void(const ScheduledCommand&)>& apply) {
        auto it = by_beat_.find(beat);
        if (it == by_beat_.end()) {
            return;
        }
        // Taken out first: applying one (a SimCallback runs scripts) may
        // submit more commands.
        std::vector<ScheduledCommand> due = std::move(it->second);
        by_beat_.erase(it);
        sort_canonical(due);
        for (const auto& c : due) apply(c);
    }

    /// Peek the (canonically ordered) commands pending for a beat.
    std::vector<ScheduledCommand> commands_for(u32 beat) const {
        auto it = by_beat_.find(beat);
        if (it == by_beat_.end()) {
            return {};
        }
        std::vector<ScheduledCommand> v = it->second;
        sort_canonical(v);
        return v;
    }

    /// Every command not yet dispatched, beat by beat, each beat's in
    /// canonical order: what a saved game carries so orders given before
    /// the save still run after a load.
    std::vector<ScheduledCommand> pending() const {
        std::vector<ScheduledCommand> out;
        for (const auto& [beat, cmds] : by_beat_) {
            std::vector<ScheduledCommand> v = cmds;
            sort_canonical(v);
            out.insert(out.end(), std::make_move_iterator(v.begin()),
                       std::make_move_iterator(v.end()));
        }
        return out;
    }

    /// A network game resumed from its save (each player restores their own
    /// copy, OE-128): every order pending and every confirmation goes. Each
    /// copy was taken as its player's frames stood when the agreed tick ran,
    /// so what lay past it differs between players; they agree again from
    /// the next frame, the orders given in the last moment before the save
    /// lost.
    void forget_network_state() {
        by_beat_.clear();
        confirmed_frame_.clear();
        sources_.clear();
    }

    void set_lockstep(bool on) { lockstep_ = on; }
    bool lockstep() const { return lockstep_; }

    /// Earliest beat that still has pending commands (0 if none).
    u32 next_pending_beat() const { return by_beat_.empty() ? 0u : by_beat_.begin()->first; }

    u64 submitted() const { return next_sequence_; }

    size_t pending_count() const {
        size_t n = 0;
        for (const auto& [beat, cmds] : by_beat_) {
            n += cmds.size();
        }
        return n;
    }

    void clear() {
        by_beat_.clear();
        confirmed_frame_.clear();
        sources_.clear();
        next_sequence_ = 0;
    }

private:
    void register_source(u32 s) {
        auto it = std::lower_bound(sources_.begin(), sources_.end(), s);
        if (it == sources_.end() || *it != s) sources_.insert(it, s);
    }

    /// The source a kCommandSourceTerminatedCallback ends; -1 for any other command.
    static f64 ended_source(const ScheduledCommand& c) {
        if (c.source != kEngineSource || !c.callback ||
            c.callback->func_name != kCommandSourceTerminatedCallback)
            return -1;
        const auto it = c.callback->args.find("Source");
        const f64* source = it == c.callback->args.end() ? nullptr : std::get_if<f64>(&it->second);
        return source && *source >= 0 ? *source : -1;
    }

    static void sort_canonical(std::vector<ScheduledCommand>& v) {
        std::stable_sort(v.begin(), v.end(),
                         [](const ScheduledCommand& a, const ScheduledCommand& b) {
                             if (a.source != b.source) return a.source < b.source;
                             // Peers may agree two players' drops in either order: those
                             // ending in one beat end by their number on every peer
                             const f64 ended_a = ended_source(a);
                             const f64 ended_b = ended_source(b);
                             if (ended_a != ended_b) return ended_a < ended_b;
                             return a.sequence < b.sequence;
                         });
    }

    std::map<u32, std::vector<ScheduledCommand>> by_beat_;  // ordered by exec beat
    std::unordered_map<u32, u32> confirmed_frame_;          // source -> confirmed beat
    std::vector<u32> sources_;                              // participants (sorted, unique)
    u64 next_sequence_ = 0;
    bool lockstep_ = false;
};

} // namespace osc::sim
