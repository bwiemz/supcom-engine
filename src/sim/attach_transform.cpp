#include "sim/attach_transform.hpp"

#include "core/dmath.hpp"
#include "sim/bone_data.hpp"
#include "sim/flight_math.hpp"
#include "sim/pose.hpp"
#include "sim/transport_slots.hpp"
#include "sim/unit.hpp"

namespace osc::sim {

namespace {

f32 heading_or_own(const Vector3& facing, const Unit& unit) {
    if (facing.x == 0.0f && facing.z == 0.0f) {
        return quat_yaw(unit.pending_orientation());
    }
    return dmath::atan2(facing.x, facing.z);
}

} // namespace

BonePose unit_bone_local_transform(const Unit& unit, i32 bone) {
    if (const BoneData* bones = unit.bone_data(); bones && bones->is_valid(bone)) {
        // To the world and back, as Moho has it: the lanes round with the unit's place and turn.
        return compose_moho(unit.bone_world_transform(bone),
                            inverse_moho({unit.pending_position(), unit.pending_orientation()}));
    }
    return {{0.0f, bone == -1 ? unit.size_y() * 0.5f : 0.0f, 0.0f}, Quaternion{}};
}

Vector3 pickup_wait_point(const Unit& transport, i32 bone, const Vector3& centre,
                          const Quaternion& facing) {
    if (const TransportSlots* slots = transport.built_transport_slots();
        slots && slots->attach_point_count() == 1) {
        return centre;
    }
    const Vector3 out = mult_quad_vec(facing, unit_bone_local_transform(transport, bone).position);
    return {centre.x + out.x * 2.0f, centre.y, centre.z + out.z * 2.0f};
}

f32 bone_heading(const Unit& platform, i32 bone) {
    Vector3 ahead =
        mult_quad_vec(unit_bone_local_transform(platform, bone).rotation, {0.0f, 0.0f, 1.0f});
    ahead.y = 0.0f;
    return heading_or_own(normalized_moho(mult_quad_vec(platform.orientation(), ahead)), platform);
}

f32 storage_heading(const Unit& carrier, i32 bone) {
    Vector3 ahead = forward_moho(carrier.bone_world_transform(bone).rotation);
    ahead.y = 0.0f;
    wm3_normalize(ahead);
    return heading_or_own(ahead, carrier);
}

} // namespace osc::sim
