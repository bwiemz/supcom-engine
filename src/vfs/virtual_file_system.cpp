#include "vfs/virtual_file_system.hpp"

#include <algorithm>
#include <iterator>
#include <set>
#include <spdlog/spdlog.h>
#include <utility>

namespace osc::vfs {

std::string VirtualFileSystem::normalize(std::string_view path) {
    std::string result(path);

    // Forward slashes
    std::replace(result.begin(), result.end(), '\\', '/');

    // Lowercase
    std::transform(result.begin(), result.end(), result.begin(),
                   [](unsigned char c) { return std::tolower(c); });

    // Collapse // into /
    std::string collapsed;
    collapsed.reserve(result.size());
    for (size_t i = 0; i < result.size(); i++) {
        if (result[i] == '/' && !collapsed.empty() && collapsed.back() == '/') {
            continue;
        }
        collapsed += result[i];
    }
    result = collapsed;

    // Collapse /./
    while (true) {
        auto pos = result.find("/./");
        if (pos == std::string::npos) break;
        result.erase(pos, 2);
    }

    // Collapse /../
    while (true) {
        auto pos = result.find("/../");
        if (pos == std::string::npos) break;
        if (pos == 0) {
            result.erase(0, 3);
            continue;
        }
        auto parent = result.rfind('/', pos - 1);
        if (parent == std::string::npos) {
            result.erase(0, pos + 4);
        } else {
            result.erase(parent, pos - parent + 3);
        }
    }

    // Ensure leading slash
    if (result.empty() || result[0] != '/') {
        result = "/" + result;
    }

    // Remove trailing slash (unless it's just "/")
    if (result.size() > 1 && result.back() == '/') {
        result.pop_back();
    }

    return result;
}

bool VirtualFileSystem::mounted_below(std::string_view mountpoint, std::string_view directory) {
    if (directory == "/") return mountpoint != "/";
    return mountpoint.size() > directory.size() &&
           mountpoint.compare(0, directory.size(), directory) == 0 &&
           mountpoint[directory.size()] == '/';
}

std::optional<std::string> VirtualFileSystem::strip_mountpoint(
    std::string_view path, std::string_view mountpoint) {
    // Root mount matches everything
    if (mountpoint == "/") {
        return std::string(path);
    }

    // Check if path starts with mountpoint
    if (path.size() >= mountpoint.size() &&
        path.compare(0, mountpoint.size(), mountpoint) == 0) {
        // The character after mountpoint must be '/' or end of string
        if (path.size() == mountpoint.size()) {
            return std::string("/");
        }
        if (path[mountpoint.size()] == '/') {
            return std::string(path.substr(mountpoint.size()));
        }
    }

    return std::nullopt;
}

void VirtualFileSystem::mount(const std::string& mountpoint, std::unique_ptr<MountPoint> source) {
    auto mp = normalize(mountpoint);
    spdlog::debug("VFS: mounting at '{}'", mp);
    change_mounts([&](MountList& list) { list.push_back({std::move(mp), std::move(source)}); });
}

void VirtualFileSystem::set_init_mounts(std::vector<Mount> mounts) {
    change_mounts([&](MountList& list) {
        const auto from_init = [](const MountEntry& entry) { return entry.from_init; };
        const auto first = std::find_if(list.begin(), list.end(), from_init);
        const auto at = first - list.begin();
        list.erase(std::remove_if(first, list.end(), from_init), list.end());
        MountList entries;
        entries.reserve(mounts.size());
        for (Mount& mount : mounts) {
            auto mp = normalize(mount.mountpoint);
            spdlog::debug("VFS: mounting at '{}'", mp);
            entries.push_back({std::move(mp), std::move(mount.source), true});
        }
        list.insert(list.begin() + at, std::make_move_iterator(entries.begin()),
                    std::make_move_iterator(entries.end()));
    });
}

std::shared_ptr<const VirtualFileSystem::MountList> VirtualFileSystem::mounts() const {
    const std::lock_guard lock(mounts_->mutex);
    return mounts_->list;
}

template <typename Change> void VirtualFileSystem::change_mounts(const Change& change) {
    std::shared_ptr<const MountList> old; // its archives close after the lock
    {
        const std::lock_guard lock(mounts_->mutex);
        auto list = std::make_shared<MountList>(*mounts_->list);
        change(*list);
        old = std::exchange(mounts_->list, std::move(list));
    }
    drop_listings();
}

void VirtualFileSystem::drop_listings() {
    const std::lock_guard lock(listings_->mutex);
    listings_->files.clear();
}

bool VirtualFileSystem::listed_file_exists(std::string_view directory,
                                           std::string_view path) const {
    std::string dir = normalize(directory);
    const std::string file = normalize(path);
    const std::lock_guard lock(listings_->mutex);
    auto it = listings_->files.find(dir);
    if (it == listings_->files.end()) {
        const auto found = find_files(dir, "*");
        it = listings_->files
                 .emplace(std::move(dir),
                          std::unordered_set<std::string>(found.begin(), found.end()))
                 .first;
    }
    return it->second.contains(file);
}

std::optional<std::vector<char>> VirtualFileSystem::read_file(
    std::string_view path) const {
    auto norm = normalize(path);
    const auto list = mounts();

    // Search mounts in order (first-mounted-wins) — FAF mounts patches
    // before base game content, so earlier mounts have higher priority.
    for (const auto& entry : *list) {
        auto remainder = strip_mountpoint(norm, entry.mountpoint);
        if (remainder) {
            auto data = entry.source->read_file(*remainder);
            if (data) return data;
        }
    }

    return std::nullopt;
}

bool VirtualFileSystem::file_exists(std::string_view path) const {
    auto norm = normalize(path);
    const auto list = mounts();

    for (const auto& entry : *list) {
        auto remainder = strip_mountpoint(norm, entry.mountpoint);
        if (remainder && entry.source->file_exists(*remainder)) {
            return true;
        }
    }

    return false;
}

std::vector<std::string> VirtualFileSystem::find_files(
    std::string_view directory, std::string_view pattern) const {
    auto norm_dir = normalize(directory);
    const auto list = mounts();
    std::set<std::string> seen;
    std::vector<std::string> results;

    // Search all mounts; first-mounted entries take priority for dedup
    for (const auto& entry : *list) {
        auto remainder = strip_mountpoint(norm_dir, entry.mountpoint);
        // A mount below the directory is in it whole: retail's init file
        // mounts each of the player's mods and maps at /mods/<name> and
        // /maps/<name>, which DiskFindFiles('/mods', ...) must find.
        if (!remainder && mounted_below(entry.mountpoint, norm_dir)) remainder = "/";
        if (!remainder) continue;

        auto found = entry.source->find_files(*remainder, pattern);
        for (auto& f : found) {
            // Reconstruct the full virtual path
            std::string full_path;
            if (entry.mountpoint == "/") {
                full_path = f;
            } else {
                full_path = normalize(entry.mountpoint + f);
            }

            if (!seen.contains(full_path)) {
                seen.insert(full_path);
                results.push_back(std::move(full_path));
            }
        }
    }

    return results;
}

std::optional<FileInfo> VirtualFileSystem::get_file_info(
    std::string_view path) const {
    auto norm = normalize(path);
    const auto list = mounts();

    for (const auto& entry : *list) {
        auto remainder = strip_mountpoint(norm, entry.mountpoint);
        if (remainder) {
            auto info = entry.source->get_file_info(*remainder);
            if (info) return info;
        }
    }

    return std::nullopt;
}

std::optional<std::filesystem::path> VirtualFileSystem::disk_path(std::string_view path) const {
    auto norm = normalize(path);
    const auto list = mounts();

    for (const auto& entry : *list) {
        auto remainder = strip_mountpoint(norm, entry.mountpoint);
        if (remainder && entry.source->file_exists(*remainder)) {
            return entry.source->disk_path(*remainder);
        }
    }

    return std::nullopt;
}

void VirtualFileSystem::clear() {
    change_mounts([](MountList& list) { list.clear(); });
}

void VirtualFileSystem::set_hook_dirs(const std::vector<std::string>& dirs) {
    hook_dirs_.clear();
    for (auto& dir : dirs) {
        auto norm = normalize(dir);
        if (norm != "/") hook_dirs_.push_back(std::move(norm));
    }
}

} // namespace osc::vfs
