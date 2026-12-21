// A stopped surface unit's hull turned to its weapons' work, as Moho's
// CUnitMotion::CalcMoveCommon turns it (faf-re unit/CUnitMotion.cpp:
// 2746-2838): toward the target of its first SlavedToBody weapon, with
// hysteresis, or AttackAngle off it; with none, the way its parked attack
// order asked (the attack task's SetFacing).

#include "sim/unit.hpp"

#include "core/dmath.hpp"
#include "sim/entity_registry.hpp"
#include "sim/flight_math.hpp"
#include "sim/path_spline.hpp"
#include "sim/pose.hpp"
#include "sim/weapon.hpp"

#include <cmath>
#include <limits>
#include <optional>

namespace osc::sim {

namespace {

constexpr f32 kPi = 3.14159265358979f;
constexpr f32 kDegToRad = kPi / 180.0f;

f32 wrap(f32 a) {
    while (a > kPi) a -= 2.0f * kPi;
    while (a <= -kPi) a += 2.0f * kPi;
    return a;
}

/// BuildSteeringParamsFromTransform's forward and way, z flipped.
struct Steering {
    f32 forward_x;
    f32 forward_z;
    f32 delta_x;
    f32 delta_z;
};

Steering steering(const Quaternion& q, const Vector3& at, const Vector3& aim) {
    f32 fx = ((q.x * q.z) + (q.w * q.y)) * 2.0f;
    f32 fz = -(1.0f - (((q.x * q.x) + (q.y * q.y)) * 2.0f));
    const f32 length = std::sqrt(fx * fx + fz * fz);
    if (length > 1.0e-6f) {
        const f32 inv = 1.0f / length;
        fx *= inv;
        fz *= inv;
    } else {
        fx = 0.0f;
        fz = 0.0f;
    }
    return {fx, fz, aim.x - at.x, -(aim.z - at.z)};
}

Quaternion turned(const Steering& s, f32 rate) {
    f32 hx = 0.0f;
    f32 hz = 0.0f;
    path::rotate_toward(rate, s.forward_x, s.forward_z, s.delta_x, s.delta_z, hx, hz);
    const f32 rows[3][3] = {{-hz, 0.0f, -hx}, {0.0f, 1.0f, 0.0f}, {hx, 0.0f, -hz}};
    return matrix_to_quat_moho(rows);
}

} // namespace

f32 Unit::steering_turn_rate() const {
    const f32 degrees = is_hover() ? drive_.turn_facing_degrees : drive_.turn_degrees;
    return (degrees * turn_mult_) * 0.0017453292f;
}

Quaternion Unit::heading_toward(const Vector3& at, const Vector3& aim) const {
    return turned(steering(pending_orientation(), at, aim), steering_turn_rate());
}

bool Unit::steer_toward(const Vector3& aim, bool turn) {
    // RotateCommonMoveTransformTowardDestination.
    const Steering s = steering(pending_orientation(), pending_position(), aim);
    const f32 distance = std::sqrt((s.delta_x * s.delta_x) + (s.delta_z * s.delta_z));
    f32 tx = std::numeric_limits<f32>::max();
    f32 tz = std::numeric_limits<f32>::max();
    if (distance != 0.0f) {
        const f32 inv = 1.0f / distance;
        tx = s.delta_x * inv;
        tz = s.delta_z * inv;
    }
    if (!(0.99989998f > (s.forward_z * tz) + (s.forward_x * tx))) {
        return false;
    }
    if (turn) {
        set_orientation(turned(s, steering_turn_rate()));
    }
    return true;
}

Vector3 Unit::attack_angle_aim(const Vector3& target) const {
    // ApplyCommonMoveAttackAngle.
    const Vector3& p = pending_position();
    const Vector3 to{target.x - p.x, target.y - p.y, target.z - p.z};
    Vector3 n{};
    const f32 length = std::sqrt((to.x * to.x) + (to.y * to.y) + (to.z * to.z));
    if (length > 0.0f) {
        const f32 inv = 1.0f / length;
        n = {to.x * inv, inv * to.y, inv * to.z};
    }
    const Quaternion& q = pending_orientation();
    const f32 fx = ((q.x * q.z) + (q.w * q.y)) * 2.0f;
    const f32 fz = 1.0f - (((q.x * q.x) + (q.y * q.y)) * 2.0f);
    const f32 half = (((n.z * fx) - (fz * n.x)) > 0.0f ? attack_angle_ * 0.017453292f
                                                       : attack_angle_ * -0.017453292f) *
                     0.5f;
    const f32 sine = osc::dmath::sin(half);
    const Quaternion roll{0.0f * sine, sine, 0.0f * sine, osc::dmath::cos(half)};
    const Vector3 r = mult_quad_vec(roll, n);
    return {p.x + r.x, p.y + r.y, p.z + r.z};
}

f32 attack_angle_heading(f32 bearing, f32 heading, f32 attack_angle) {
    // ApplyCommonMoveAttackAngle: the target AttackAngle off the bow, on the
    // side it already lies (dead ahead, the right).
    const f32 err = wrap(bearing - heading);
    return wrap(bearing + (err >= 0.0f ? -attack_angle : attack_angle));
}

const Weapon* Unit::slaved_weapon(const EntityRegistry& registry, Vector3& at) const {
    if (weapons_.empty()) {
        return nullptr;
    }
    // The target of the first slaved weapon that has one (HasSlavedTarget).
    for (const auto& w : weapons_) {
        if (!w->slaved_to_body || !w->has_target()) {
            continue;
        }
        if (const std::optional<Vector3> point = w->target_point(registry)) {
            at = *point;
            return w.get();
        }
    }
    return nullptr;
}

bool Unit::track_slaved_arc(const Weapon& slaved, const Vector3& at) {
    // Turning once it is SlavedToBodyArcRange off, until under half that.
    const Vector3& p = pending_position();
    const f32 bearing = osc::dmath::atan2(at.x - p.x, at.z - p.z);
    const f32 off = std::fabs(wrap(bearing - quat_yaw(pending_orientation())));
    const f32 arc = slaved.slaved_arc_range * kDegToRad;
    if (slaved_turning_) {
        if (off < arc * 0.5f) {
            slaved_turning_ = false;
        }
    } else if (off > arc) {
        slaved_turning_ = true;
    }
    return slaved_turning_;
}

std::optional<Vector3> Unit::hover_node_aim(const EntityRegistry& registry) {
    Vector3 at;
    const Weapon* slaved = slaved_weapon(registry, at);
    if (!slaved) {
        slaved_turning_ = false;
        return std::nullopt;
    }
    if (attack_angle_ > 0.0f) {
        return at;
    }
    if (slaved->slaved_arc_range < 180.0f) {
        track_slaved_arc(*slaved, at);
        return at;
    }
    return std::nullopt;
}

void Unit::face_weapons_work(const EntityRegistry& registry, bool held) {
    turned_in_place_ = false;
    // Aircraft, flying or landed, move by CalcMoveAir alone; a unit being
    // built, dying, carried or attached, or rising to a transport, is turned
    // by none of this.
    if (can_fly() || is_being_built() || dying_ || parent_entity_id() || beam_up_ticks_ > 0 ||
        has_unit_state(UnitState::Attached)) {
        return;
    }
    // Driven along a path, it faces the path; a new goal overwrites a parked
    // attack's facing (Moho's SetTarget, mFormationVec).
    if (drove_) {
        if (navigator_.busy()) {
            attack_facing_ = {};
        }
        return;
    }

    Vector3 at;
    const Weapon* slaved = slaved_weapon(registry, at);

    std::optional<Vector3> aim;
    if (!slaved) {
        slaved_turning_ = false;
    } else if (attack_angle_ > 0.0f) {
        aim = attack_angle_aim(at);
    } else if (slaved->slaved_arc_range < 180.0f) {
        if (!track_slaved_arc(*slaved, at)) {
            return;
        }
        aim = at;
    }
    // With nothing slaved to face, an idle unit faces the way its parked
    // attack asked.
    if (!aim && !navigator_.busy() && (attack_facing_.x != 0.0f || attack_facing_.z != 0.0f)) {
        const Vector3& p = pending_position();
        aim = Vector3{p.x + attack_facing_.x, p.y + attack_facing_.y, p.z + attack_facing_.z};
    }
    if (!aim) {
        return;
    }
    turned_in_place_ = steer_toward(*aim, !held);
}

} // namespace osc::sim
