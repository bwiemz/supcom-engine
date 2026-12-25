#pragma once

#include "core/types.hpp"
#include "sim/entity.hpp" // Vector3, Quaternion

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace osc::sim {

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
    /// Every bone's index, by name and then index.
    std::vector<i32> by_name;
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
    /// It stands in for a model that couldn't be read, so its names say nothing of the model's.
    bool stand_in = false;

    /// Build what find_bone searches, once `bones` have their names.
    void index_names();

    /// The bone of exactly this name, -1 if there is none. Of several with it, the one Moho's
    /// search meets first.
    i32 find_bone(std::string_view name) const;

    /// Check if a bone index is valid.
    bool is_valid(i32 index) const {
        return index >= 0 && index < static_cast<i32>(bones.size());
    }

    i32 bone_count() const { return static_cast<i32>(bones.size()); }
};

} // namespace osc::sim
