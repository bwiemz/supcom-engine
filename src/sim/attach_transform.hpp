#pragma once

#include "sim/entity.hpp"

namespace osc::sim {

class Unit;

/// Unit::GetBoneLocalTransform.
BonePose unit_bone_local_transform(const Unit& unit, i32 bone);

/// TransportGetPickupUnitPos before it takes the cell.
Vector3 pickup_wait_point(const Unit& transport, i32 bone, const Vector3& centre,
                          const Quaternion& facing);

/// The heading of TransportGetAttachFacing.
f32 bone_heading(const Unit& platform, i32 bone);

/// The heading of TransportReserveStorage's facing as CUnitCarrierLand flattens it.
f32 storage_heading(const Unit& carrier, i32 bone);

} // namespace osc::sim
