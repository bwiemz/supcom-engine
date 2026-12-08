#pragma once

#include "core/types.hpp"
#include "sim/entity.hpp" // Vector3, Quaternion

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace osc::sim {

/// Transparent ASCII case-insensitive hash for bone names (zero heap allocation on lookup).
struct BoneNameHash {
    using is_transparent = void;
    size_t operator()(std::string_view name) const noexcept {
        size_t h = 14695981039346656037ull;
        for (const char ch : name) {
            auto c = static_cast<unsigned char>(ch);
            if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + ('a' - 'A'));
            h ^= c;
            h *= 1099511628211ull;
        }
        return h;
    }
};

/// Transparent ASCII case-insensitive equality for bone names.
struct BoneNameEq {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            auto ca = static_cast<unsigned char>(a[i]);
            auto cb = static_cast<unsigned char>(b[i]);
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca + ('a' - 'A'));
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb + ('a' - 'A'));
            if (ca != cb) return false;
        }
        return true;
    }
};

struct MeshBounds {
    Vector3 lo, hi;
};

struct BoneInfo {
    std::string name;
    Vector3 local_position;    // relative to parent
    Quaternion local_rotation; // relative to parent
    i32 parent_index = -1;     // -1 = root
    Vector3 world_position;    // pre-computed: accumulated from root
    Quaternion world_rotation; // pre-computed: accumulated from root
    std::array<f32, 16> inverse_bind_pose = {
        1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}; // column-major
    /// inverse_bind_pose as Moho's CAniSkel keeps it (SAniSkelBone::mBoneTransform).
    BonePose inverse_bind{};
    /// Its vertices in its own frame, and its origin (CAniSkel::UpdateBoneBounds).
    MeshBounds box{};
};

/// Shared bone data for all units of the same blueprint.
struct BoneData {
    std::vector<BoneInfo> bones;
    std::unordered_map<std::string, i32, BoneNameHash, BoneNameEq>
        name_to_index; // lowercase → index
    /// The blueprint's Display.UniformScale. Bones (and their animations)
    /// are in the model's own units; a bone's place in the world is its
    /// model position times this (a Striker's muzzle is 5.65 model units
    /// ahead, 0.4 in the world).
    f32 model_scale = 1.0f;
    /// The blueprint's AI.TargetBones, each resolved here (-1: the mesh has
    /// no such bone): the points on a unit of this kind that weapons aim
    /// at (Moho's target points, Unit::GetTargetPoint).
    std::vector<i32> target_bones;
    /// The LOD0 mesh's vertices' box, in the model's own units
    std::optional<MeshBounds> mesh_bounds;

    /// Look up bone index by name (case-insensitive, zero-allocation). Returns -1 if not found.
    i32 find_bone(std::string_view name) const;

    /// Check if a bone index is valid.
    bool is_valid(i32 index) const {
        return index >= 0 && index < static_cast<i32>(bones.size());
    }

    i32 bone_count() const { return static_cast<i32>(bones.size()); }
};

} // namespace osc::sim
