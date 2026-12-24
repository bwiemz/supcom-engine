#pragma once

#include "vfs/mount_point.hpp"

#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace osc::vfs {

/// Overlay virtual file system. Mounts are searched in order
/// (first-mounted-wins) to match the original engine's patching semantics:
/// FAF mounts patch .nx2 files first, then base .scd files.
///
/// A path is looked up as Moho's CVFSImpl does, but never above a mounted folder.
///
/// Files may be read on any thread while the mounts change: a read goes
/// through the mounts there were when it began, which stay open for it.
class VirtualFileSystem {
public:
    /// Add a mount. Earlier mounts have higher priority.
    void mount(const std::string& mountpoint, std::unique_ptr<MountPoint> source);

    struct Mount {
        std::string mountpoint;
        std::unique_ptr<MountPoint> source;
    };
    /// The init file's mounts, in its order. It runs again for each new Lua
    /// state, and lists the same folders and archives: these take the place
    /// (and so the priority) of the ones it gave before, whose archives close,
    /// and other mounts stay before or after them as they were.
    void set_init_mounts(std::vector<Mount> mounts);

    /// Read a file from the VFS.
    std::optional<std::vector<char>> read_file(std::string_view path) const;

    /// Check if a file exists in the VFS.
    bool file_exists(std::string_view path) const;

    /// Find all files matching a pattern under a directory. A folder's files
    /// are named from `directory` as written (lowercased), an archive's from
    /// the root.
    std::vector<std::string> find_files(
        std::string_view directory, std::string_view pattern) const;

    /// Whether `path` is a file under `directory`, by a listing of the
    /// directory taken once (find_files) rather than a check of every mount.
    /// Script hooks ask it of each mod's hook folder for every script run:
    /// asked of the mounts, each check of a folder on disk went to the disk,
    /// which on Windows took most of a modded game's start. A new mount, or
    /// clear(), drops the listings.
    bool listed_file_exists(std::string_view directory, std::string_view path) const;

    /// Get file info from the VFS.
    std::optional<FileInfo> get_file_info(std::string_view path) const;

    /// The file on disk that read_file(path) reads: the first mount that
    /// holds `path` decides, as Moho's CVFSImpl::FindFile resolves a path.
    /// nullopt when no mount holds it, or when the first that does is an
    /// archive (whose file only read_file can read).
    std::optional<std::filesystem::path> disk_path(std::string_view path) const;

    /// Number of active mounts.
    size_t mount_count() const { return mounts()->size(); }

    /// Clear all mounts (hook directories are kept).
    void clear();

    /// Hook directories from the init script's `hook` table (retail and FAF
    /// both use {'/schook'}). When a script /a/b.lua is run through doscript,
    /// each <hook>/a/b.lua that exists joins its chunk, after it
    /// (lua::run_vfs_script). Stored normalised, in init-script order.
    void set_hook_dirs(const std::vector<std::string>& dirs);
    const std::vector<std::string>& hook_dirs() const { return hook_dirs_; }

    /// Normalize a virtual path: lowercase, forward slashes, collapse .. and .
    /// (a .. above the root is dropped).
    static std::string normalize(std::string_view path);

private:
    struct MountEntry {
        std::string mountpoint; // Normalized, e.g., "/" or "/maps/mymap"
        std::shared_ptr<const MountPoint> source;
        bool from_init = false; // set_init_mounts'
    };
    using MountList = std::vector<MountEntry>;

    /// A list is never changed once here: a change puts a new one in its place.
    struct Mounts {
        std::mutex mutex;
        std::shared_ptr<const MountList> list = std::make_shared<MountList>();
    };
    std::unique_ptr<Mounts> mounts_ = std::make_unique<Mounts>();
    std::shared_ptr<const MountList> mounts() const;
    /// Replace the list with what `change` makes of a copy.
    template <typename Change> void change_mounts(const Change& change);
    std::vector<std::string> hook_dirs_;

    /// listed_file_exists' listings, by normalised directory (scripts load
    /// on more than one thread).
    struct Listings {
        std::mutex mutex;
        std::unordered_map<std::string, std::unordered_set<std::string>> files;
    };
    std::unique_ptr<Listings> listings_ = std::make_unique<Listings>();
    void drop_listings();

    /// The rest of `path` after `mountpoint`, from its '/'; nullopt if it is
    /// not below it.
    static std::optional<std::string> strip_mountpoint(
        std::string_view path, std::string_view mountpoint);
};

} // namespace osc::vfs
