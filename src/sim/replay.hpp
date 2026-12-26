#pragma once

#include "core/types.hpp"
#include "sim/command_scheduler.hpp"
#include "sim/game_setup.hpp"
#include "sim/sim_random.hpp"

#include <map>
#include <string>
#include <vector>

namespace osc::sim {

/// A recorded match: the ordered stream of scheduled commands plus enough
/// header to re-drive a fresh, deterministic simulation. Because the engine is
/// lockstep-deterministic, re-feeding this command stream reproduces the match
/// exactly (verified against `SimState::compute_sync_checksum`) -- provided
/// the new sim is seeded with `seed` before any of it runs, since boot
/// scripts roll numbers too.
struct Replay {
    // 2: the game's seed; 3: SimCallbacks; 4: the game's setup, the build,
    // and a checksum trail; 5: formation orders; 6: a specific unload's
    // cargo; 7: factory commands (a player's rally orders); 8: a callback's
    // Args as one value (SimCamera's OnCameraFinish); 9: each army's lobby
    // slot; 10: the game's mods; 11: a Script order's table; 12: a campaign
    // operation's flow; 13: a callback's Args as Lua data;
    // 14: the game's random stream; 15: a formation's Move or FormMove;
    // 16: the game's pathing (--moho-pathing); 17: beats, not ticks, and
    // pauses held until a resume command; 18: entity keys; 19: the game's
    // civilian armies; 20: an order's place in its queue (Moho's mIndex);
    // 21: a FormAttack, the order a coordinated attack goes with, a
    // formation's whole orientation, and each source's pause timeouts
    static constexpr u32 kVersion = 21;

    u32 version = kVersion;
    u32 final_beat = 0;               // last beat the recording covers
    u32 command_delay = 0;            // scheduler delay in effect
    u64 seed = SimRandom::kDefaultSeed; // the game's random seed
    std::string victory_condition;    // game-mode context (informational)
    std::string build;                // the build that recorded it
    /// The setup the game started from; a replay without one (before
    /// version 4, or recorded by a bare SimState) can't start a game.
    bool has_setup = false;
    GameSetup setup;
    /// The sync checksum after each beat from `checksum_from` on.
    u32 checksum_from = 0;
    std::vector<u32> checksums;
    /// The pauses each command source may ask for, as the game started
    /// (Moho's replay header: -1 for no limit). Empty: none recorded.
    std::map<u32, i32> pause_timeouts;
    std::vector<ScheduledCommand> commands; // as the sim applied them

    /// Serialize to a self-describing little-endian byte buffer.
    std::vector<u8> serialize() const;

    /// Parse a buffer produced by serialize(). Returns false on bad magic /
    /// version / truncation (out is left in a valid-but-empty state).
    static bool deserialize(const std::vector<u8>& bytes, Replay& out);
};

class SimState;

/// Plays a replay into a sim started from its setup: queues its commands
/// (the game's only input from then on), then checks the sim's checksum
/// after each beat against the recording's.
class ReplayPlayback {
public:
    explicit ReplayPlayback(Replay replay) : replay_(std::move(replay)) {}

    void start(SimState& sim) const;
    /// Start it as a saved game instead: the player takes over after its
    /// last beat (SimState::start_resume). check() works the same.
    void resume(SimState& sim) const;
    /// After a beat: false from the first beat whose checksum differs.
    bool check(const SimState& sim);
    /// Whether the sim has played every recorded beat (or, before version
    /// 17, its game is over).
    bool finished(const SimState& sim) const;
    /// The first beat whose checksum differed (0 = none yet).
    u32 diverged_at() const { return diverged_at_; }
    const Replay& replay() const { return replay_; }

private:
    Replay replay_;
    u32 diverged_at_ = 0;
};

} // namespace osc::sim
