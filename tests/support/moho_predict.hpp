#pragma once

#include "core/dmath.hpp"
#include "sim/flight_math.hpp"
#include "sim/unit.hpp"

namespace osc::test {

/// SPhysBody::GetImpulse's y: `momentum` on the rows of VAxes3(`q`), times the inverse inertia,
/// and back.
inline f32 impulse_y(const sim::Quaternion& q, const sim::Vector3& momentum,
                     const sim::Vector3& inv) {
    const f32 w2 = q.w * 2.0f, x2 = q.x * 2.0f, y2 = q.y * 2.0f, z2 = q.z * 2.0f;
    const f32 xx = x2 * q.x, yy = y2 * q.y, zz = z2 * q.z;
    const f32 xw = w2 * q.x, wy = w2 * q.y, wz = w2 * q.z;
    const f32 xy = y2 * q.x, xz = z2 * q.x, yz = z2 * q.y;
    const sim::Vector3 vx{1.0f - (zz + yy), wz + xy, xz - wy};
    const sim::Vector3 vy{xy - wz, 1.0f - (zz + xx), xw + yz};
    const sim::Vector3 vz{wy + xz, yz - xw, 1.0f - (yy + xx)};
    const sim::Vector3& m = momentum;
    const f32 x = inv.x * (((m.x * vx.x) + (m.y * vx.y)) + (m.z * vx.z));
    const f32 y = inv.y * (((m.z * vy.z) + (m.y * vy.y)) + (m.x * vy.x));
    const f32 z = inv.z * (((m.z * vz.z) + (m.y * vz.y)) + (m.x * vz.x));
    return ((vz.y * z) + (vy.y * y)) + (vx.y * x);
}

/// Unit::PredictAheadBomb from `at`, by `velocity` a tick and GetImpulse's y.
inline sim::Vector3 predict_ahead_bomb(sim::Vector3 at, sim::Vector3 velocity, f32 impulse,
                                       f32 precision) {
    const f32 half = (impulse * 0.1f) * 0.5f;
    const f32 y = dmath::sin(half);
    const f32 w = dmath::cos(half);
    const f32 wy = w * (y * 2.0f);
    const f32 yy = y * (y * 2.0f);
    f32 left = precision * 10.0f;
    while (left > 0.0f) {
        velocity = {(velocity.x * (1.0f - yy) + velocity.y * 0.0f) + velocity.z * wy, velocity.y,
                    (velocity.x * -wy + velocity.y * 0.0f) + velocity.z * (1.0f - yy)};
        f32 x = velocity.x;
        f32 z = velocity.z;
        if (left <= 1.0f) {
            x *= left;
            z *= left;
        }
        at.x += x;
        at.z += z;
        left -= 1.0f;
    }
    return at;
}

/// PredictAheadBomb for `u` on the air layer: by its last two committed positions and its body.
inline sim::Vector3 predict_flier(const sim::Unit& u, f32 precision) {
    const sim::Vector3& p = u.position();
    const sim::Vector3& was = u.last_position();
    return predict_ahead_bomb(
        p, {p.x - was.x, p.y - was.y, p.z - was.z},
        impulse_y(u.pending_orientation(), u.air_spin(), u.body_mass().inv_inertia), precision);
}

/// `u` committed at `was`, then at `now` facing `facing`.
inline void move_a_tick(sim::Unit& u, const sim::Vector3& was, const sim::Vector3& now,
                        const sim::Quaternion& facing) {
    u.set_position(was);
    u.set_flight_orientation(facing);
    u.advance_coords();
    u.set_position(now);
    u.advance_coords();
}

} // namespace osc::test
