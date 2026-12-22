#pragma once

#include "sim/bone_data.hpp"

namespace osc::test {

inline sim::BoneData two_target_bones() {
    sim::BoneData bd;
    for (const char* name : {"root", "low", "high"}) {
        sim::BoneInfo b;
        b.name = name;
        b.parent_index = bd.bones.empty() ? -1 : 0;
        bd.name_to_index[name] = static_cast<i32>(bd.bones.size());
        bd.bones.push_back(b);
    }
    bd.target_bones = {1, 2};
    return bd;
}

} // namespace osc::test
