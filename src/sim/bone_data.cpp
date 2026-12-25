#include "sim/bone_data.hpp"

#include <algorithm>
#include <numeric>

namespace osc::sim {

void BoneData::index_names() {
    by_name.resize(bones.size());
    std::iota(by_name.begin(), by_name.end(), 0);
    std::sort(by_name.begin(), by_name.end(), [this](i32 a, i32 b) {
        const int order =
            bones[static_cast<size_t>(a)].name.compare(bones[static_cast<size_t>(b)].name);
        return order != 0 ? order < 0 : a < b;
    });
}

// CAniSkel::FindBoneIndex
i32 BoneData::find_bone(std::string_view name) const {
    size_t low = 0;
    size_t high = by_name.size();
    while (low < high) {
        const size_t middle = (low + high) / 2;
        const i32 bone = by_name[middle];
        const int order = name.compare(bones[static_cast<size_t>(bone)].name);
        if (order == 0) {
            return bone;
        }
        if (order < 0) {
            high = middle;
        } else {
            low = middle + 1;
        }
    }
    return -1;
}

} // namespace osc::sim
