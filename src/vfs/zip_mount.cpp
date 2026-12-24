#include "vfs/zip_mount.hpp"
#include "vfs/path_utils.hpp"

#include <algorithm>
#include <spdlog/spdlog.h>
#include <minizip/unzip.h>

namespace osc::vfs {

std::string ZipMount::normalize_key(std::string_view path) {
    std::string result(path);
    // Forward slashes
    std::replace(result.begin(), result.end(), '\\', '/');
    // Lowercase
    std::transform(result.begin(), result.end(), result.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    // Strip leading slash
    if (!result.empty() && result[0] == '/') {
        result.erase(0, 1);
    }
    return result;
}

ZipMount::ZipMount(const std::filesystem::path& archive_path)
    : archive_path_(archive_path) {
    zip_handle_ = unzOpen(archive_path.string().c_str());
    if (!zip_handle_) {
        spdlog::error("Failed to open ZIP archive: {}", archive_path.string());
        return;
    }

    // Read central directory
    static constexpr u32 kMaxEntryNameLen = 4096;
    int ret = unzGoToFirstFile(static_cast<unzFile>(zip_handle_));
    while (ret == UNZ_OK) {
        unz_file_info file_info{};
        if (unzGetCurrentFileInfo(static_cast<unzFile>(zip_handle_), &file_info, nullptr, 0,
                                  nullptr, 0, nullptr, 0) == UNZ_OK &&
            file_info.size_filename > 0 && file_info.size_filename <= kMaxEntryNameLen) {
            std::string name(file_info.size_filename, '\0');
            if (unzGetCurrentFileInfo(static_cast<unzFile>(zip_handle_), &file_info, name.data(),
                                      static_cast<uLong>(name.size()), nullptr, 0, nullptr,
                                      0) == UNZ_OK) {
                // Trim any embedded/trailing NULs without reading past the buffer.
                if (const size_t nul = name.find('\0'); nul != std::string::npos) {
                    name.resize(nul);
                }
                // Skip directories (entries ending with /)
                if (!name.empty() && name.back() != '/') {
                    ZipEntryInfo entry;
                    entry.uncompressed_size = file_info.uncompressed_size;
                    unz64_file_pos pos{};
                    if (unzGetFilePos64(static_cast<unzFile>(zip_handle_), &pos) == UNZ_OK) {
                        entry.dir_offset = pos.pos_in_zip_directory;
                        entry.file_index = pos.num_of_file;
                        entries_[normalize_key(name)] = entry;
                    }
                }
            }
        }

        ret = unzGoToNextFile(static_cast<unzFile>(zip_handle_));
    }

    spdlog::debug("ZIP mount {}: {} files indexed",
                  archive_path.filename().string(), entries_.size());
}

ZipMount::~ZipMount() {
    if (zip_handle_) {
        unzClose(static_cast<unzFile>(zip_handle_));
    }
}

std::optional<std::vector<char>> ZipMount::read_file(
    std::string_view relative_path) const {
    if (!zip_handle_) return std::nullopt;

    auto key = normalize_key(relative_path);
    auto it = entries_.find(key);
    if (it == entries_.end()) {
        return std::nullopt;
    }

    // Lock for the entire locate→open→read→close sequence (zip_handle_ is stateful)
    std::lock_guard<std::mutex> lock(zip_mutex_);

    // Straight to its entry: unzLocateFile scans the central directory, a read per entry
    unz64_file_pos pos{it->second.dir_offset, it->second.file_index};
    if (unzGoToFilePos64(static_cast<unzFile>(zip_handle_), &pos) != UNZ_OK) {
        return std::nullopt;
    }

    // Guard against zip bombs (e.g. a tiny entry claiming 4 GB uncompressed):
    // cap maximum entry size and read in bounded chunks instead of trusting
    // file_info.uncompressed_size for an upfront allocation.
    static constexpr u64 kMaxZipEntryBytes = 512ULL * 1024ULL * 1024ULL;
    static constexpr size_t kChunkBytes = 64 * 1024;
    const u64 expected_size = it->second.uncompressed_size;
    if (expected_size > kMaxZipEntryBytes) {
        spdlog::warn("ZIP mount {}: refusing oversized entry '{}' ({} bytes)",
                     archive_path_.filename().string(), relative_path, expected_size);
        return std::nullopt;
    }

    if (unzOpenCurrentFile(static_cast<unzFile>(zip_handle_)) != UNZ_OK) {
        return std::nullopt;
    }

    std::vector<char> buffer;
    buffer.reserve(static_cast<size_t>(std::min<u64>(expected_size, kChunkBytes)));
    char chunk[kChunkBytes];
    bool ok = true;
    for (;;) {
        const int bytes_read =
            unzReadCurrentFile(static_cast<unzFile>(zip_handle_), chunk, sizeof(chunk));
        if (bytes_read < 0) {
            ok = false;
            break;
        }
        if (bytes_read == 0) {
            break;
        }
        if (buffer.size() + static_cast<size_t>(bytes_read) > kMaxZipEntryBytes ||
            buffer.size() + static_cast<size_t>(bytes_read) > expected_size) {
            spdlog::warn("ZIP mount {}: entry '{}' exceeded declared/max size",
                         archive_path_.filename().string(), relative_path);
            ok = false;
            break;
        }
        buffer.insert(buffer.end(), chunk, chunk + bytes_read);
    }
    unzCloseCurrentFile(static_cast<unzFile>(zip_handle_));

    if (!ok || static_cast<u64>(buffer.size()) != expected_size) {
        return std::nullopt;
    }

    return buffer;
}

bool ZipMount::file_exists(std::string_view relative_path) const {
    return entries_.contains(normalize_key(relative_path));
}

std::vector<std::string> ZipMount::find_files(
    std::string_view directory, std::string_view pattern) const {
    std::vector<std::string> results;

    // Moho's EnumerateFiles takes no '\\' here for a '/'.
    std::string dir_key(directory.starts_with('/') ? directory.substr(1) : directory);
    std::transform(dir_key.begin(), dir_key.end(), dir_key.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (!dir_key.empty() && dir_key.back() != '/') {
        dir_key += '/';
    }

    for (const auto& [key, entry] : entries_) {
        if (!dir_key.empty() && key.compare(0, dir_key.size(), dir_key) != 0) {
            continue;
        }
        const auto slash = key.rfind('/');
        const std::string_view filename =
            slash == std::string::npos ? std::string_view(key)
                                       : std::string_view(key).substr(slash + 1);
        if (wildcard_match(pattern, filename)) {
            results.push_back("/" + key);
        }
    }

    // entries_ is unordered; sort so results (and therefore blueprint load
    // order) are identical on every platform and standard library.
    std::sort(results.begin(), results.end());
    return results;
}

std::optional<FileInfo> ZipMount::get_file_info(
    std::string_view relative_path) const {
    auto key = normalize_key(relative_path);
    auto it = entries_.find(key);
    if (it == entries_.end()) {
        return std::nullopt;
    }

    FileInfo info;
    info.size_bytes = it->second.uncompressed_size;
    info.is_folder = false;
    return info;
}

} // namespace osc::vfs
