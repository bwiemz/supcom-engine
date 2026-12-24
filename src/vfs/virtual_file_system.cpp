#include "vfs/virtual_file_system.hpp"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <set>
#include <spdlog/spdlog.h>
#include <utility>

namespace osc::vfs {

namespace {

std::string lowercase(std::string_view path) {
    std::string out(path);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

/// A path every mount answers as written; only a folder resolves the others.
bool plain(std::string_view path) {
    if (path.empty() || path[0] != '/' || path.find('\\') != std::string_view::npos) {
        return false;
    }
    if (path == "/") {
        return true;
    }
    std::string_view rest = path.substr(1);
    while (true) {
        const size_t slash = rest.find('/');
        const std::string_view name = rest.substr(0, slash);
        if (name.empty() || name == "." || name == "..") {
            return false;
        }
        if (slash == std::string_view::npos) {
            return name.back() != '.' && name.back() != ' ';
        }
        rest = rest.substr(slash + 1);
    }
}

} // namespace

std::string VirtualFileSystem::normalize(std::string_view path) {
    std::string lowered = lowercase(path);
    std::replace(lowered.begin(), lowered.end(), '\\', '/');

    std::string result;
    std::string_view rest(lowered);
    while (!rest.empty()) {
        const size_t slash = rest.find('/');
        const std::string_view part = rest.substr(0, slash);
        rest = slash == std::string_view::npos ? std::string_view() : rest.substr(slash + 1);
        if (part == "..") {
            if (!result.empty()) {
                result.erase(result.rfind('/'));
            }
        } else if (!part.empty() && part != ".") {
            result += '/';
            result += part;
        }
    }
    if (result.empty()) {
        result = "/";
    }
    return result;
}

std::optional<std::string> VirtualFileSystem::strip_mountpoint(
    std::string_view path, std::string_view mountpoint) {
    if (mountpoint == "/") {
        if (path.starts_with('/')) {
            return std::string(path);
        }
        return std::nullopt;
    }
    if (path.size() > mountpoint.size() && path.starts_with(mountpoint) &&
        path[mountpoint.size()] == '/') {
        return std::string(path.substr(mountpoint.size()));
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
    const std::string file = lowercase(path);
    if (!plain(file)) {
        return file_exists(file);
    }
    std::string dir = lowercase(directory);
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
    const std::string norm = lowercase(path);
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
    const std::string norm = lowercase(path);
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
    std::string dir = lowercase(directory);
    if (dir.empty() || dir.back() != '/') {
        dir += '/';
    }
    const auto list = mounts();
    std::set<std::string> seen;
    std::vector<std::string> results;

    // Search all mounts; first-mounted entries take priority for dedup
    for (const auto& entry : *list) {
        const std::string mountpoint =
            entry.mountpoint == "/" ? entry.mountpoint : entry.mountpoint + '/';
        std::string remainder;
        if (dir.starts_with(mountpoint)) {
            remainder = dir.substr(mountpoint.size() - 1);
        } else if (mountpoint.starts_with(dir)) {
            // A mount below the directory is in it whole: retail's init file
            // mounts each of the player's mods and maps at /mods/<name> and
            // /maps/<name>, which DiskFindFiles('/mods', ...) must find.
            remainder = "/";
        } else {
            continue;
        }

        auto found = entry.source->find_files(remainder, pattern);
        for (auto& f : found) {
            std::string full_path = entry.mountpoint == "/" ? std::move(f) : entry.mountpoint + f;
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
    const std::string norm = lowercase(path);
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
    const std::string norm = lowercase(path);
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
