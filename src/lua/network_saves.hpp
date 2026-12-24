#pragma once

#include "core/types.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace osc::lua {

/// Where this player's copies of a network game's saves (OE-128) may go. The
/// player asking for a save says its name, and every player's copy needs it
/// (a lobby resumes the game by it). So another player's request may replace
/// only this game's own saves; any other file it would replace is kept,
/// renamed.
class NetworkSaves {
public:
    /// How many files other players' requests may make in one game.
    static constexpr size_t kMaxRemoteFiles = 8;
    /// How long after one of their saves the next may come.
    static constexpr u32 kMinRemoteTicks = 100;

    /// A game starts: resumed from `save` (its own to replace), or a new one ("").
    void begin_game(const std::filesystem::path& save);
    /// Make way for a save at `path`, which this player (`local`) or another
    /// asked for on `tick`. Empty when it may be written, else why not.
    std::string make_way(const std::filesystem::path& path, bool local, u32 tick);
    /// It was written.
    void wrote(const std::filesystem::path& path, bool local, u32 tick);

private:
    bool ours(const std::filesystem::path& path) const;

    std::vector<std::filesystem::path> files_; ///< this game's saves
    size_t remote_files_ = 0;                  ///< those other players' requests made
    bool remote_saved_ = false;
    u32 last_remote_tick_ = 0;
};

} // namespace osc::lua
