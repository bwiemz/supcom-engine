#include "sim/attach_transform.hpp"

#include "sim/bone_data.hpp"
#include "sim/pose.hpp"
#include "sim/unit.hpp"

namespace osc::sim {

BonePose unit_bone_local_transform(const Unit& unit, i32 bone) {
    if (const BoneData* bones = unit.bone_data(); bones && bones->is_valid(bone)) {
        // To the world and back, as Moho has it: the lanes round with the unit's place and turn.
        return compose_moho(unit.bone_world_transform(bone),
                            inverse_moho({unit.pending_position(), unit.pending_orientation()}));
    }
    return {{0.0f, bone == -1 ? unit.size_y() * 0.5f : 0.0f, 0.0f}, Quaternion{}};
}

} // namespace osc::sim
