#pragma once

#include "sim/sca_parser.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace osc::vfs {
class VirtualFileSystem;
}

namespace osc::sim {

struct BoneData;
struct BoneInfo;

/// Cached bidirectional bone index map between a parsed SCAData and a shared BoneData.
struct AnimBoneMap {
    std::vector<i32> sca_to_scm;
    std::vector<i32> scm_to_sca;
};

/// Lazy-loading animation cache keyed by VFS path.
/// Parses .sca files on first access and caches both parsed data and SCA<->SCM bone maps.
class AnimCache {
public:
    explicit AnimCache(vfs::VirtualFileSystem* vfs);

    /// Get parsed SCA data for a VFS path. Returns nullptr on failure.
    const SCAData* get(std::string_view vfs_path);

    /// Get or compute the cached SCA<->SCM bone index mapping for (sca, bones).
    const AnimBoneMap& bone_map(const SCAData* sca, const BoneData& bones);

    /// Inject pre-built SCA data for testing (no VFS read).
    void inject(const std::string& path, SCAData data) {
        bone_maps_.clear();
        failed_.erase(path);
        cache_[path] = std::make_unique<SCAData>(std::move(data));
    }

private:
    struct TransparentStringHash {
        using is_transparent = void;
        size_t operator()(std::string_view sv) const noexcept {
            return std::hash<std::string_view>{}(sv);
        }
    };
    struct TransparentStringEq {
        using is_transparent = void;
        bool operator()(std::string_view a, std::string_view b) const noexcept { return a == b; }
    };

    struct BoneMapKey {
        const SCAData* sca = nullptr;
        const BoneData* bones = nullptr;
        size_t bone_count = 0;
        const BoneInfo* bones_data = nullptr;
        bool operator==(const BoneMapKey&) const = default;
    };

    struct BoneMapKeyHash {
        size_t operator()(const BoneMapKey& k) const noexcept {
            size_t h = std::hash<const void*>{}(k.sca);
            h ^= std::hash<const void*>{}(k.bones) + 0x9e3779b97f4a7c15ull + (h << 6u) + (h >> 2u);
            h ^= std::hash<size_t>{}(k.bone_count) + 0x9e3779b97f4a7c15ull + (h << 6u) + (h >> 2u);
            h ^= std::hash<const void*>{}(k.bones_data) + 0x9e3779b97f4a7c15ull + (h << 6u) +
                 (h >> 2u);
            return h;
        }
    };

    vfs::VirtualFileSystem* vfs_;
    std::unordered_map<std::string, std::unique_ptr<SCAData>, TransparentStringHash,
                       TransparentStringEq>
        cache_;
    std::unordered_set<std::string, TransparentStringHash, TransparentStringEq> failed_;
    std::unordered_map<BoneMapKey, AnimBoneMap, BoneMapKeyHash> bone_maps_;
};

} // namespace osc::sim
