#include "vfs/directory_mount.hpp"
#include "vfs/path_utils.hpp"

#include <algorithm>
#include <fstream>
#include <string_view>
#include <vector>
#include <spdlog/spdlog.h>

namespace osc::vfs {

namespace {

std::string lowercase(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return s;
}

} // namespace

DirectoryMount::DirectoryMount(std::filesystem::path root)
    : root_(std::move(root)) {}

void DirectoryMount::build_index() const {
    std::error_code ec;
    size_t count = 0;
    for (std::filesystem::recursive_directory_iterator it(root_, ec), end;
         !ec && it != end; it.increment(ec)) {
        auto rel = it->path().lexically_relative(root_);
        // First spelling wins if two entries differ only by case.
        index_.try_emplace(lowercase(rel.generic_string()), rel);
        ++count;
    }
    spdlog::debug("DirectoryMount {}: indexed {} entries", root_.string(), count);
}

std::optional<DirectoryMount::Resolved>
DirectoryMount::resolve(std::string_view relative_path) const {
    std::string path = lowercase(std::string(relative_path));
    std::replace(path.begin(), path.end(), '\\', '/');
    // Windows names no file with a ':', and would take a leading "c:" for a drive.
    if (path.find(':') != std::string::npos) {
        return std::nullopt;
    }

    Resolved resolved;
    resolved.folder_only = !path.empty() && path.back() == '/';
    std::vector<std::string_view> names;
    std::string_view rest(path);
    while (!rest.empty()) {
        const size_t slash = rest.find('/');
        std::string_view name = rest.substr(0, slash);
        const bool last = slash == std::string_view::npos;
        rest = last ? std::string_view() : rest.substr(slash + 1);
        if (name.empty() || name == ".") {
            continue;
        }
        if (name == "..") {
            if (names.empty()) {
                return std::nullopt;
            }
            names.pop_back();
            continue;
        }
        if (last) {
            while (!name.empty() && (name.back() == '.' || name.back() == ' ')) {
                name.remove_suffix(1);
            }
            if (name.empty()) {
                resolved.folder_only = true;
                continue;
            }
        } else if (name.back() == '.') {
            name.remove_suffix(1);
        }
        // Windows names no file with a trailing '.' or ' '.
        if (name.back() == '.' || name.back() == ' ') {
            return std::nullopt;
        }
        names.push_back(name);
    }

    std::string key;
    for (const std::string_view name : names) {
        if (!key.empty()) {
            key += '/';
        }
        key += name;
    }
    if (key.empty()) {
        resolved.path = root_;
        return resolved;
    }
    std::call_once(index_once_, [this] { build_index(); });
    if (auto it = index_.find(key); it != index_.end()) {
        resolved.path = root_ / it->second;
    } else {
        resolved.path = root_ / std::filesystem::path(key);
    }
    return resolved;
}

std::optional<std::vector<char>> DirectoryMount::read_file(
    std::string_view relative_path) const {
    const auto resolved = resolve(relative_path);
    if (!resolved || resolved->folder_only) {
        return std::nullopt;
    }

    // Only regular files: on Linux an ifstream opens a directory, and its
    // tellg() of -1 then became a SIZE_MAX allocation (an empty path
    // resolves to the mount root).
    std::error_code ec;
    if (!std::filesystem::is_regular_file(resolved->path, ec)) {
        return std::nullopt;
    }

    std::ifstream file(resolved->path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        return std::nullopt;
    }

    auto size = file.tellg();
    if (size < 0) {
        return std::nullopt;
    }
    file.seekg(0, std::ios::beg);

    std::vector<char> buffer(static_cast<size_t>(size));
    if (!file.read(buffer.data(), size)) {
        return std::nullopt;
    }

    return buffer;
}

std::optional<std::filesystem::path>
DirectoryMount::disk_path(std::string_view relative_path) const {
    const auto resolved = resolve(relative_path);
    std::error_code ec;
    if (!resolved || resolved->folder_only ||
        !std::filesystem::is_regular_file(resolved->path, ec)) {
        return std::nullopt;
    }
    return resolved->path;
}

bool DirectoryMount::file_exists(std::string_view relative_path) const {
    const auto resolved = resolve(relative_path);
    std::error_code ec;
    return resolved && (resolved->folder_only ? std::filesystem::is_directory(resolved->path, ec)
                                              : std::filesystem::exists(resolved->path, ec));
}

std::vector<std::string> DirectoryMount::find_files(
    std::string_view directory, std::string_view pattern) const {
    const auto dir = resolve(directory);
    std::vector<std::string> results;

    std::error_code ec;
    if (!dir || !std::filesystem::is_directory(dir->path, ec)) {
        return results;
    }

    std::string prefix(directory);
    if (prefix.empty() || prefix.back() != '/') {
        prefix += '/';
    }
    for (std::filesystem::recursive_directory_iterator it(dir->path, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (!it->is_regular_file(ec) ||
            !wildcard_match(pattern, it->path().filename().string())) {
            continue;
        }
        results.push_back(prefix +
                          lowercase(it->path().lexically_relative(dir->path).generic_string()));
    }

    std::sort(results.begin(), results.end());
    return results;
}

std::optional<FileInfo> DirectoryMount::get_file_info(
    std::string_view relative_path) const {
    const auto resolved = resolve(relative_path);
    std::error_code ec;
    if (!resolved || !std::filesystem::exists(resolved->path, ec)) {
        return std::nullopt;
    }

    FileInfo info;
    info.is_folder = std::filesystem::is_directory(resolved->path, ec);
    if (resolved->folder_only && !info.is_folder) {
        return std::nullopt;
    }
    if (!info.is_folder) {
        info.size_bytes = std::filesystem::file_size(resolved->path, ec);
    }
    return info;
}

} // namespace osc::vfs
