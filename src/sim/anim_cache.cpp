#include "sim/anim_cache.hpp"
#include "sim/bone_data.hpp"
#include "vfs/virtual_file_system.hpp"

#include <spdlog/spdlog.h>

#include <optional>
#include <utility>

namespace osc::sim {

AnimCache::AnimCache(vfs::VirtualFileSystem* vfs) : vfs_(vfs) {}

const SCAData* AnimCache::get(std::string_view vfs_path) {
    // Check cache (zero-allocation transparent lookup)
    auto it = cache_.find(vfs_path);
    if (it != cache_.end()) return it->second.get();

    // Check failed set (don't retry)
    if (failed_.find(vfs_path) != failed_.end()) return nullptr;

    std::string path_str(vfs_path);
    // Read .sca file from VFS (none: only injected animations exist)
    auto file_data = vfs_ ? vfs_->read_file(path_str) : std::nullopt;
    if (!file_data) {
        spdlog::debug("AnimCache: VFS read failed for '{}'", path_str);
        failed_.insert(std::move(path_str));
        return nullptr;
    }

    // Parse SCA
    auto sca = parse_sca(*file_data);
    if (!sca) {
        spdlog::debug("AnimCache: SCA parse failed for '{}'", path_str);
        failed_.insert(std::move(path_str));
        return nullptr;
    }

    spdlog::debug("AnimCache: loaded {} frames, {} bones from '{}'", sca->num_frames,
                  sca->num_bones, path_str);

    auto ptr = std::make_unique<SCAData>(std::move(*sca));
    auto* raw = ptr.get();
    cache_.emplace(std::move(path_str), std::move(ptr));
    return raw;
}

const AnimBoneMap& AnimCache::bone_map(const SCAData* sca, const BoneData& bones) {
    const BoneMapKey key{sca, &bones, bones.bones.size(), bones.bones.data()};
    if (auto it = bone_maps_.find(key); it != bone_maps_.end()) {
        return it->second;
    }
    AnimBoneMap bm;
    if (sca) {
        bm.sca_to_scm.assign(sca->num_bones, -1);
        bm.scm_to_sca.assign(static_cast<size_t>(bones.bone_count()), -1);
        for (u32 i = 0; i < sca->num_bones; ++i) {
            const i32 scm = bones.find_bone(sca->bone_names[i]);
            bm.sca_to_scm[i] = scm;
            if (scm >= 0) {
                bm.scm_to_sca[static_cast<size_t>(scm)] = static_cast<i32>(i);
            }
        }
    }
    return bone_maps_.emplace(key, std::move(bm)).first->second;
}

} // namespace osc::sim
