#pragma once

#include "sim/entity.hpp"

namespace osc::sim {

class Unit;

/// Unit::GetBoneLocalTransform.
BonePose unit_bone_local_transform(const Unit& unit, i32 bone);

} // namespace osc::sim
