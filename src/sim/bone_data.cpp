#include "sim/bone_data.hpp"

namespace osc::sim {

i32 BoneData::find_bone(std::string_view name) const {
    const auto it = name_to_index.find(name);
    return (it != name_to_index.end()) ? it->second : -1;
}

} // namespace osc::sim
