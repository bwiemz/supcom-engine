#include "lua/network_saves.hpp"

#include <algorithm>
#include <string>
#include <system_error>

#include <spdlog/spdlog.h>

namespace osc::lua {

namespace fs = std::filesystem;

namespace {

/// Rename `path` to the first "<name> (n)" that is free, beside it.
bool keep_aside(const fs::path& path) {
    for (int n = 1; n < 1000; ++n) {
        fs::path to = path.parent_path() / path.stem();
        to += " (" + std::to_string(n) + ")";
        to += path.extension();
        std::error_code ec;
        if (fs::exists(to, ec) || ec) continue;
        fs::rename(path, to, ec);
        if (ec) return false;
        spdlog::warn("Network game: another game's '{}' is kept as '{}'", path.string(),
                     to.string());
        return true;
    }
    return false;
}

} // namespace

void NetworkSaves::begin_game(const fs::path& save) {
    *this = NetworkSaves{};
    if (!save.empty()) files_.push_back(save);
}

bool NetworkSaves::ours(const fs::path& path) const {
    return std::any_of(files_.begin(), files_.end(), [&](const fs::path& file) {
        // (one file by two spellings, where names ignore case)
        std::error_code ec;
        return file == path || fs::equivalent(file, path, ec);
    });
}

std::string NetworkSaves::make_way(const fs::path& path, bool local, u32 tick) {
    if (local) return {}; // the player was asked before replacing a file
    if (remote_saved_ && tick < last_remote_tick_ + kMinRemoteTicks)
        return "another player's save was just made";
    if (ours(path)) return {};
    if (remote_files_ >= kMaxRemoteFiles) return "other players have made enough saves here";
    std::error_code ec;
    if (fs::exists(path, ec) && !keep_aside(path))
        return "another game's save has that name, and can't be renamed";
    return {};
}

void NetworkSaves::wrote(const fs::path& path, bool local, u32 tick) {
    if (!local) {
        remote_saved_ = true;
        last_remote_tick_ = tick;
    }
    if (ours(path)) return;
    files_.push_back(path);
    if (!local) ++remote_files_;
}

} // namespace osc::lua
