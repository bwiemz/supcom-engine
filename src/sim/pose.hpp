#pragma once

#include "core/types.hpp"
#include "sim/entity.hpp" // Vector3, Quaternion, quat helpers

#include <cmath>
#include <limits>
#include <vector>

namespace osc::sim {

inline Quaternion quat_conjugate(const Quaternion& q) {
    return {-q.x, -q.y, -q.z, q.w};
}

/// A rotation of `radians` about the bone-local axis 'x', 'y' or 'z'.
inline Quaternion quat_axis_angle(char axis, f32 radians) {
    if (radians == 0.0f) {
        switch (axis) {
        case 'x': return {radians, 0.0f, 0.0f, 1.0f};
        case 'z': return {0.0f, 0.0f, radians, 1.0f};
        default: return {0.0f, radians, 0.0f, 1.0f};
        }
    }
    const f32 s = osc::dmath::sin(radians * 0.5f);
    const f32 c = osc::dmath::cos(radians * 0.5f);
    switch (axis) {
    case 'x': return {s, 0, 0, c};
    case 'z': return {0, 0, s, c};
    default: return {0, s, 0, c};
    }
}

/// Moho's EulerRollToQuat: a rotation of `radians` about a bone-local unit axis.
inline Quaternion quat_euler_roll(const Vector3& axis, f32 radians) {
    if (radians == 0.0f) {
        return {axis.x * radians, axis.y * radians, axis.z * radians, 1.0f};
    }
    const f32 s = osc::dmath::sin(radians * 0.5f);
    return {axis.x * s, axis.y * s, axis.z * s, osc::dmath::cos(radians * 0.5f)};
}

/// `local` placed under `parent`: the child's transform in the parent's space.
inline BonePose pose_compose(const BonePose& parent, const BonePose& local) {
    const Vector3 offset = quat_rotate(parent.rotation, local.position);
    return {
        {parent.position.x + offset.x, parent.position.y + offset.y, parent.position.z + offset.z},
        quat_multiply(parent.rotation, local.rotation)};
}

/// The inverse of pose_compose: `world` expressed relative to `parent`.
inline BonePose pose_relative(const BonePose& parent, const BonePose& world) {
    const Quaternion inverse = quat_conjugate(parent.rotation);
    const Vector3 d{world.position.x - parent.position.x, world.position.y - parent.position.y,
                    world.position.z - parent.position.z};
    return {quat_rotate(inverse, d), quat_multiply(inverse, world.rotation)};
}

/// MultQuadVec (0x00452D40): `v` turned by `q` through QuatToMatrix's rows, each summed from zero.
inline Vector3 mult_quad_vec(const Quaternion& q, const Vector3& v) {
    const f32 x2 = q.x * 2.0f, y2 = q.y * 2.0f, z2 = q.z * 2.0f;
    const f32 wx = q.w * x2, wy = q.w * y2, wz = q.w * z2;
    const f32 xx = q.x * x2, xy = q.x * y2, xz = q.x * z2;
    const f32 yy = q.y * y2, yz = q.y * z2, zz = q.z * z2;
    const f32 rows[3][3] = {{1.0f - (zz + yy), xy - wz, xz + wy},
                            {xy + wz, 1.0f - (zz + xx), yz - wx},
                            {xz - wy, yz + wx, 1.0f - (yy + xx)}};
    f32 out[3];
    for (int r = 0; r < 3; ++r) {
        out[r] = ((v.x * rows[r][0] + 0.0f) + v.y * rows[r][1]) + v.z * rows[r][2];
    }
    return {out[0], out[1], out[2]};
}

/// VTransform::Inverse: the conjugate turn, and the offset negated and turned by it.
inline BonePose inverse_moho(const BonePose& t) {
    const Quaternion turn{-t.rotation.x, -t.rotation.y, -t.rotation.z, t.rotation.w};
    return {mult_quad_vec(turn, {-t.position.x, -t.position.y, -t.position.z}), turn};
}

/// VTransform::Compose (0x00549C20): `local` placed under `parent`, each lane summed as Moho's.
inline BonePose compose_moho(const BonePose& local, const BonePose& parent) {
    const Quaternion& l = local.rotation;
    const Quaternion& r = parent.rotation;
    const Vector3 turned = mult_quad_vec(r, local.position);
    return {
        {parent.position.x + turned.x, parent.position.y + turned.y, parent.position.z + turned.z},
        {l.z * r.y + l.w * r.x + l.x * r.w - l.y * r.z,
         l.x * r.z + l.w * r.y + l.y * r.w - l.z * r.x,
         l.y * r.x + l.w * r.z + l.z * r.w - l.x * r.y,
         l.w * r.w - l.x * r.x - l.y * r.y - l.z * r.z}};
}

/// CalculateAttachedTransform (0x0067A020) past the parent's bone: `child` (its own bone, in
/// its frame) taken back off `parent`, the turn made unit length.
inline BonePose attached_moho(const BonePose& child, const BonePose& parent) {
    const Quaternion& p = parent.rotation;
    const Quaternion& c = child.rotation;
    const Quaternion turn{p.y * -c.z + p.w * -c.x + p.x * c.w + p.z * c.y,
                          p.z * -c.x + p.w * -c.y + p.y * c.w + p.x * c.z,
                          p.x * -c.y + p.w * -c.z + p.z * c.w + p.y * c.x,
                          p.w * c.w + p.x * c.x + p.y * c.y + p.z * c.z};
    const Vector3 back =
        mult_quad_vec(turn, {-child.position.x, -child.position.y, -child.position.z});
    return {{back.x + parent.position.x, back.y + parent.position.y, back.z + parent.position.z},
            quat_normalized_moho(turn)};
}

/// Normalized linear interpolation of rotations, the short way round.
inline Quaternion quat_nlerp(const Quaternion& a, const Quaternion& b, f32 t) {
    const f32 dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    const f32 sign = dot < 0 ? -1.0f : 1.0f;
    Quaternion r{a.x + t * (sign * b.x - a.x), a.y + t * (sign * b.y - a.y),
                 a.z + t * (sign * b.z - a.z), a.w + t * (sign * b.w - a.w)};
    const f32 len = std::sqrt(r.x * r.x + r.y * r.y + r.z * r.z + r.w * r.w);
    if (len <= 1e-8f) return a; // near-antipodal: keep the start
    const f32 inv = 1.0f / len;
    return {r.x * inv, r.y * inv, r.z * inv, r.w * inv};
}

/// Moho's QuatLERP, `from` at 0 and `to` at 1.
inline Quaternion quat_lerp_moho(const Quaternion& from, const Quaternion& to, f32 amount) {
    constexpr f32 kSame = 1.0e-6f;
    if (std::fabs(from.x - to.x) <= kSame && std::fabs(from.y - to.y) <= kSame &&
        std::fabs(from.z - to.z) <= kSame && std::fabs(from.w - to.w) <= kSame) {
        return from;
    }
    if (!(amount < 1.0f)) {
        amount = 1.0f;
    }
    if (amount < 0.0f) {
        amount = 0.0f;
    }
    const f32 dot = from.w * to.w + from.x * to.x + from.y * to.y + from.z * to.z;
    const f32 sign = dot < 0.0f ? -1.0f : 1.0f;
    const f32 keep = 1.0f - amount;
    return quat_normalized_moho(
        {from.x * keep + amount * (sign * to.x), from.y * keep + amount * (sign * to.y),
         from.z * keep + amount * (sign * to.z), from.w * keep + amount * (sign * to.w)});
}

/// Moho's SLERP, `from` at 0 and `to` at 1. Its x87 rounds each step to a float but the sines,
/// kept in double here.
inline Quaternion quat_slerp_moho(const Quaternion& from, const Quaternion& to, f32 amount) {
    constexpr f32 kSame = 1.0e-6f;
    if (std::fabs(from.x - to.x) <= kSame && std::fabs(from.y - to.y) <= kSame &&
        std::fabs(from.z - to.z) <= kSame && std::fabs(from.w - to.w) <= kSame) {
        return from;
    }
    if (!(amount < 1.0f)) {
        amount = 1.0f;
    }
    if (amount < 0.0f) {
        amount = 0.0f;
    }
    const f32 dot = from.w * to.w + from.x * to.x + from.y * to.y + from.z * to.z;
    const f32 cosine = dot < 0.0f ? -dot : dot;
    const Quaternion end = dot < 0.0f ? Quaternion{-to.x, -to.y, -to.z, -to.w} : to;
    const f32 keep = 1.0f - amount;
    const auto blend = [&](f32 a, f32 b) {
        return Quaternion{from.x * a + end.x * b, from.y * a + end.y * b, from.z * a + end.z * b,
                          from.w * a + end.w * b};
    };
    if (!(1.0f - cosine > 0.001f)) {
        return quat_normalized_moho(blend(keep, amount));
    }
    const f32 angle = osc::dmath::acos(cosine);
    const auto sine = [](f32 x) { return osc::dmath::sin(static_cast<f64>(x)); };
    const auto inverse = static_cast<f32>(1.0 / sine(angle));
    return blend(static_cast<f32>(sine(angle * keep) * inverse),
                 static_cast<f32>(sine(angle * amount) * inverse));
}

inline Vector3 vec3_lerp(const Vector3& a, const Vector3& b, f32 t) {
    return {a.x + t * (b.x - a.x), a.y + t * (b.y - a.y), a.z + t * (b.z - a.z)};
}

inline Vector3 vec3_scaled(const Vector3& v, f32 s) {
    return {v.x * s, v.y * s, v.z * s};
}

/// Moho's InvalidAimVector.
inline constexpr Vector3 kNoDirection{std::numeric_limits<f32>::quiet_NaN(),
                                      std::numeric_limits<f32>::quiet_NaN(),
                                      std::numeric_limits<f32>::quiet_NaN()};

inline bool has_direction(const Vector3& dir) {
    return !std::isnan(dir.x) && !std::isnan(dir.y) && !std::isnan(dir.z);
}

/// Column-major 4x4 matrix of a rotation and a translation.
inline void pose_to_mat4(f32* out, const BonePose& p) {
    const Quaternion& q = p.rotation;
    const f32 xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    const f32 xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    const f32 wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    out[0] = 1.0f - 2.0f * (yy + zz);
    out[1] = 2.0f * (xy + wz);
    out[2] = 2.0f * (xz - wy);
    out[3] = 0.0f;
    out[4] = 2.0f * (xy - wz);
    out[5] = 1.0f - 2.0f * (xx + zz);
    out[6] = 2.0f * (yz + wx);
    out[7] = 0.0f;
    out[8] = 2.0f * (xz + wy);
    out[9] = 2.0f * (yz - wx);
    out[10] = 1.0f - 2.0f * (xx + yy);
    out[11] = 0.0f;
    out[12] = p.position.x;
    out[13] = p.position.y;
    out[14] = p.position.z;
    out[15] = 1.0f;
}

/// 4x4 column-major matrix product: c = a * b.
inline void mat4_multiply(f32* c, const f32* a, const f32* b) {
    for (int col = 0; col < 4; col++) {
        for (int row = 0; row < 4; row++) {
            c[col * 4 + row] = a[0 * 4 + row] * b[col * 4 + 0] + a[1 * 4 + row] * b[col * 4 + 1] +
                               a[2 * 4 + row] * b[col * 4 + 2] + a[3 * 4 + row] * b[col * 4 + 3];
        }
    }
}

/// A unit's bones as its manipulators leave them this tick: each bone's
/// transform relative to its parent, its offset at the unit's model scale as
/// Moho's CAniPose holds it, starting from the bind pose. The
/// manipulators apply in precedence order, each on top of those before: an
/// animator sets its bones, rotators and aim controllers turn them, sliders
/// move them along their own axes.
struct PoseLocals {
    std::vector<BonePose> local;
    /// Bones whose entry in `local` is in model space, not relative to the
    /// parent bone.
    std::vector<u8> model_space;
    bool any_model_space = false; ///< whether any is
    bool changed = false;

    bool valid(i32 bone) const { return bone >= 0 && static_cast<size_t>(bone) < local.size(); }
    bool in_model_space(size_t bone) const {
        return any_model_space && bone < model_space.size() && model_space[bone] != 0;
    }
    void set(i32 bone, const BonePose& p) {
        if (!valid(bone)) return;
        local[static_cast<size_t>(bone)] = p;
        changed = true;
    }
    void set_model(i32 bone, const BonePose& p) {
        if (!valid(bone)) {
            return;
        }
        model_space.resize(local.size(), 0);
        model_space[static_cast<size_t>(bone)] = 1;
        any_model_space = true;
        set(bone, p);
    }
    void rotate(i32 bone, const Quaternion& q) {
        // A turret or rotator at rest leaves its bone alone, so a unit whose
        // manipulators all rest keeps the (cheaper) bind pose.
        if (!valid(bone) || (q.x == 0 && q.y == 0 && q.z == 0 && q.w == 1)) return;
        auto& b = local[static_cast<size_t>(bone)];
        b.rotation = quat_multiply_moho(b.rotation, q);
        changed = true;
    }
    void slide(i32 bone, const Vector3& offset) {
        if (!valid(bone) || (offset.x == 0 && offset.y == 0 && offset.z == 0)) return;
        auto& b = local[static_cast<size_t>(bone)];
        const Vector3 d = mult_quad_vec(b.rotation, offset);
        b.position = {b.position.x + d.x, b.position.y + d.y, b.position.z + d.z};
        changed = true;
    }
};

} // namespace osc::sim
