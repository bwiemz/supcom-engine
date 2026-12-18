#include "sim/manipulator.hpp"
#include "sim/anim_cache.hpp"
#include "sim/army_brain.hpp"
#include "sim/bone_data.hpp"
#include "sim/projectile.hpp"
#include "sim/sca_parser.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace osc::sim {

namespace {

/// Moho's NormalizeAngleSignedRadians: the CRT's fmod maps a zero to +0.
f32 signed_angle_moho(f64 a) {
    constexpr f32 kPiF = 3.1415927f;
    constexpr f32 kTwoPiF = 6.2831855f;
    const f64 r = a == 0.0 ? 0.0 : std::fmod(a, static_cast<f64>(kTwoPiF));
    const f32 wrapped = static_cast<f32>(r);
    if (r < -kPiF) {
        return wrapped + kTwoPiF;
    }
    if (wrapped > kPiF) {
        return wrapped - kTwoPiF;
    }
    return wrapped;
}

constexpr f32 kDegreesToRadians = 0.017453292f;
constexpr f32 kDegreesPerSecondToRadiansPerTick = 0.0017453292f;
constexpr f32 kDegreesPerSecondSquaredToRadiansPerTick = 0.00017453294f;
constexpr f32 kSlideRate = 0.1f;

} // namespace

// ---------------------------------------------------------------------------
// Manipulator
// ---------------------------------------------------------------------------

void Manipulator::mark_owner_pose_dirty() {
    if (owner_) {
        owner_->mark_pose_dirty();
    }
}

void Manipulator::set_bone_index(i32 b) {
    if (bone_index_ != b) {
        if (owner_ && !owner_->in_manipulator_tick()) owner_->ensure_pose();
        bone_index_ = b;
        if (owner_) {
            owner_->rebuild_manipulator_flags();
        }
        mark_owner_pose_dirty();
    }
}

void Manipulator::set_precedence(i32 p) {
    if (precedence_ != p) {
        if (owner_ && !owner_->in_manipulator_tick()) {
            owner_->ensure_pose();
        }
        precedence_ = p;
        if (owner_) {
            owner_->mark_pose_order_dirty();
            owner_->mark_pose_dirty();
        }
    }
}

void Manipulator::set_enabled(bool e) {
    if (enabled_ != e) {
        if (owner_ && !owner_->in_manipulator_tick()) {
            owner_->ensure_pose();
        }
        enabled_ = e;
        if (owner_) {
            owner_->rebuild_manipulator_flags();
            owner_->mark_pose_order_dirty();
            owner_->mark_pose_dirty();
        }
    }
}

void Manipulator::mark_destroyed() {
    if (!destroyed_) {
        if (owner_ && !owner_->in_manipulator_tick()) {
            owner_->ensure_pose();
        }
        destroyed_ = true;
        if (owner_) {
            owner_->mark_pose_order_dirty();
            owner_->mark_pose_dirty();
        }
    }
}

// ---------------------------------------------------------------------------
// RotateManipulator
// ---------------------------------------------------------------------------

void RotateManipulator::set_axis(const Vector3& a) {
    if (axis_.x != a.x || axis_.y != a.y || axis_.z != a.z) {
        if (owner_ && !owner_->in_manipulator_tick()) owner_->ensure_pose();
        axis_ = a;
        mark_owner_pose_dirty();
    }
}

void RotateManipulator::set_current_angle(f32 degrees) {
    const f32 angle = degrees * kDegreesToRadians;
    if (current_angle_ != angle) {
        if (owner_ && !owner_->in_manipulator_tick()) {
            owner_->ensure_pose();
        }
        current_angle_ = angle;
        mark_owner_pose_dirty();
    }
}

f32 RotateManipulator::current_angle() const {
    return current_angle_ * 57.29578f;
}

void RotateManipulator::set_goal(f32 degrees) {
    goal_angle_ = degrees * kDegreesToRadians;
    has_goal_ = true;
    signaled_ = goal_angle_ == current_angle_;
}

void RotateManipulator::clear_goal() {
    has_goal_ = false;
}

void RotateManipulator::set_speed(f32 degrees_per_second) {
    speed_ = degrees_per_second * kDegreesPerSecondToRadiansPerTick;
}

void RotateManipulator::set_target_speed(f32 degrees_per_second) {
    target_speed_ = degrees_per_second * kDegreesPerSecondToRadiansPerTick;
    signaled_ = speed_ == target_speed_;
}

void RotateManipulator::set_accel(f32 degrees_per_second_squared) {
    accel_ = degrees_per_second_squared * kDegreesPerSecondSquaredToRadiansPerTick;
}

// Moho's CRotateManipulator::ManipulatorUpdate
void RotateManipulator::tick(f32 /*dt*/) {
    const f32 prev_angle = current_angle_;
    f32 speed = speed_;
    f32 angle = current_angle_;
    bool signal = false;
    if (spin_down_ && accel_ != 0.0f) {
        const f32 slow = target_speed_ * 0.2f;
        if (speed > slow) {
            speed = accel_ > std::fabs(speed) ? slow : std::copysign(accel_, -speed) + speed;
            angle = signed_angle_moho(angle + speed);
        } else if (std::fabs(angle) <= slow) {
            angle *= 0.5f;
            speed = 0.0f;
            signal = true;
        } else {
            angle = signed_angle_moho(angle + slow);
        }
    } else if (has_goal_) {
        const f32 delta = signed_angle_moho(goal_angle_ - angle);
        if (speed >= std::fabs(delta)) {
            angle = goal_angle_;
            signal = true;
        } else {
            angle = std::copysign(speed, delta) + angle;
        }
    } else {
        if (accel_ != 0.0f && speed != target_speed_) {
            const f32 diff = target_speed_ - speed;
            speed = accel_ > std::fabs(diff) ? target_speed_ : std::copysign(accel_, diff) + speed;
        }
        signal = target_speed_ == speed;
        angle = signed_angle_moho(angle + speed);
    }
    speed_ = speed;
    current_angle_ = angle;
    signaled_ = signal;
    if (current_angle_ != prev_angle) {
        mark_owner_pose_dirty();
    }
}

// ---------------------------------------------------------------------------
// AnimManipulator — skeletal animation with SCA bone matrix computation
// ---------------------------------------------------------------------------


void AnimManipulator::play_anim(const std::string& anim, bool loop,
                                 AnimCache* cache) {
    // Cross-fade from the bones as the current animation left them (only
    // if one is playing with bone data). Materialize deferred poses first so
    // `last_` reflects the latest animation tick.
    if (owner_ && !owner_->in_manipulator_tick()) {
        owner_->ensure_pose();
    }
    if (owner_ && !current_anim_.empty() && sca_data_ && blend_time_ > 0.0f) {
        blend_from_ = last_;
        blend_from_set_ = last_set_;
        blend_remaining_ = blend_time_;
    } else {
        blend_from_.clear();
        blend_from_set_.clear();
        blend_remaining_ = 0.0f;
    }

    if (current_anim_ != anim) {
        current_anim_ = anim;
    }
    looping_ = loop;
    time_ = 0.0f;
    duration_ = 0.0f;
    sca_data_ = nullptr;

    // Try to load SCA data and copy the cached SCA->SCM bone index mapping
    // (zero find_bone() hash lookups; reuses existing vector capacity).
    if (cache && !anim.empty()) {
        sca_data_ = cache->get(anim);
        if (sca_data_) {
            duration_ = sca_data_->duration;
            auto* bd = owner_ ? owner_->bone_data() : nullptr;
            if (bd) {
                const auto& bm = cache->bone_map(sca_data_, *bd);
                sca_to_scm_map_.assign(bm.sca_to_scm.begin(), bm.sca_to_scm.end());
            } else {
                sca_to_scm_map_.clear();
            }
        } else {
            sca_to_scm_map_.clear();
        }
    } else {
        sca_to_scm_map_.clear();
    }
    update_signal();
    mark_owner_pose_dirty();
}

void AnimManipulator::set_rate(f32 rate) {
    if (owner_ && !owner_->in_manipulator_tick()) owner_->ensure_pose();
    rate_ = rate;
    update_signal();
    mark_owner_pose_dirty();
}

void AnimManipulator::set_overwrite_mode(bool on) {
    if (overwrite_ != on) {
        if (owner_ && !owner_->in_manipulator_tick()) {
            owner_->ensure_pose();
        }
        overwrite_ = on;
        mark_owner_pose_dirty();
    }
}

void AnimManipulator::set_disable_on_signal(bool on) {
    if (disable_on_signal_ != on) {
        if (owner_ && !owner_->in_manipulator_tick()) {
            owner_->ensure_pose();
        }
        disable_on_signal_ = on;
        mark_owner_pose_dirty();
    }
}

namespace {

f32 wrap_time(f32 time, f32 duration) {
    if (duration == 0.0f) {
        return 0.0f;
    }
    f32 wrapped = std::fmod(time, duration);
    if ((0.0f > wrapped) != (0.0f > duration)) {
        wrapped += duration;
    }
    return wrapped;
}

f32 clamp_time(f32 time, f32 duration) {
    const f32 capped = std::min(duration, time);
    return capped < 0.0f ? 0.0f : capped;
}

} // namespace

void AnimManipulator::set_animation_fraction(f32 frac) {
    if (!sca_data_) {
        return;
    }
    if (owner_ && !owner_->in_manipulator_tick()) {
        owner_->ensure_pose();
    }
    if (looping_) {
        frac -= std::floor(frac);
    } else {
        frac = 1.0f > frac ? frac : 1.0f;
        frac = 0.0f > frac ? 0.0f : frac;
    }
    time_ = duration_ * frac;
    mark_owner_pose_dirty();
}

void AnimManipulator::set_animation_time(f32 time) {
    if (!sca_data_) {
        return;
    }
    if (owner_ && !owner_->in_manipulator_tick()) {
        owner_->ensure_pose();
    }
    time_ = looping_ ? wrap_time(time, duration_) : clamp_time(time, duration_);
    mark_owner_pose_dirty();
}

void AnimManipulator::tick(f32 dt) {
    const f32 prev_time = time_;
    const f32 prev_blend = blend_remaining_;
    if (sca_data_) {
        f32 rate = directional_ && owner() && owner()->ground_speed() < 0 ? -rate_ : rate_;
        if (motion_scaled_ && owner()) {
            rate *= owner()->anim_motion_scale(dt);
        }
        time_ += rate * dt;
        time_ = looping_ ? wrap_time(time_, duration_) : clamp_time(time_, duration_);
        update_signal();
    }

    // Advance the cross-fade before the pose is taken (Unit::update_pose),
    // so the first tick after play_anim() is not frozen on the old pose.
    if (blend_remaining_ > 0.0f) {
        blend_remaining_ -= dt;
        if (blend_remaining_ < 0.0f) blend_remaining_ = 0.0f;
    }
    if (time_ != prev_time || blend_remaining_ != prev_blend) {
        mark_owner_pose_dirty();
    }
}

// Moho's CAnimationManipulator::UpdateTriggeredState
void AnimManipulator::update_signal() {
    const bool at_start = rate_ < 0.0f && time_ == 0.0f;
    const bool at_end = rate_ > 0.0f && time_ == duration_;
    signaled_ = !sca_data_ || rate_ == 0.0f || (!looping_ && (at_start || at_end));
}

bool AnimManipulator::is_at_goal() const {
    return signaled_;
}

void AnimManipulator::set_bone_enabled(i32 scm_idx, bool enabled) {
    if (owner_ && !owner_->in_manipulator_tick()) {
        owner_->ensure_pose();
    }
    if (enabled)
        disabled_bones_.erase(scm_idx);
    else
        disabled_bones_.insert(scm_idx);
    mark_owner_pose_dirty();
}

void AnimManipulator::set_blend_time(f32 seconds) {
    if (blend_time_ != seconds) {
        if (owner_ && !owner_->in_manipulator_tick() && blend_remaining_ > 0.0f) {
            owner_->ensure_pose();
        }
        blend_time_ = seconds;
        if (blend_remaining_ > 0.0f) {
            mark_owner_pose_dirty();
        }
    }
}

bool AnimManipulator::is_bone_enabled(i32 scm_idx) const {
    return disabled_bones_.find(scm_idx) == disabled_bones_.end();
}

void AnimManipulator::apply_pose(PoseLocals& pose) {
    const f32 from_weight =
        blend_remaining_ > 0.0f && blend_time_ > 0.0f ? blend_remaining_ / blend_time_ : 0.0f;
    if (!sca_data_ || !owner_ || sca_data_->frames.empty() || !owner_->bone_data()) {
        // No animation to show (it failed to load): fade the bones the last
        // one held back to what lies beneath, rather than snap.
        for (size_t s = 0; s < blend_from_set_.size() && from_weight > 0.0f; ++s) {
            if (!blend_from_set_[s] || !pose.valid(static_cast<i32>(s))) continue;
            const BonePose& below = pose.local[s];
            pose.set(static_cast<i32>(s),
                     {vec3_lerp(below.position, blend_from_[s].position, from_weight),
                      quat_nlerp(below.rotation, blend_from_[s].rotation, from_weight)});
        }
        return;
    }
    if (signaled_ && disable_on_signal_) {
        return;
    }
    const BoneData* bd = owner_->bone_data();

    const u32 num_frames = sca_data_->num_frames;
    const f32 frame_float =
        duration_ != 0.0f ? (static_cast<f32>(num_frames - 1) / duration_) * time_ : 0.0f;
    const u32 frame_a = static_cast<u32>(frame_float);
    const u32 frame_b = std::min(frame_a + 1, num_frames - 1);
    const f32 t = frame_float - static_cast<f32>(frame_a);
    const auto& fa = sca_data_->frames[frame_a];
    const auto& fb = sca_data_->frames[frame_b];

    const size_t bone_count = static_cast<size_t>(bd->bone_count());
    last_.resize(bone_count);
    last_set_.assign(bone_count, 0);
    for (u32 i = 0; i < sca_data_->num_bones && i < sca_to_scm_map_.size(); i++) {
        const i32 scm = sca_to_scm_map_[i];
        if (scm < 0 || static_cast<size_t>(scm) >= bone_count || !is_bone_enabled(scm) ||
            !pose.valid(scm)) {
            continue;
        }
        const SCABoneFrame& a = fa.bones[i];
        const SCABoneFrame& b = fb.bones[i];
        BonePose local{a.position, a.rotation};
        if (!(0.001f > t)) {
            if (!(0.001f > 1.0f - t)) {
                local = {vec3_lerp(a.position, b.position, t),
                         quat_lerp_moho(a.rotation, b.rotation, t)};
            } else {
                local = {b.position, b.rotation};
            }
        }
        const auto s_idx = static_cast<size_t>(scm);
        if (!overwrite_) {
            const BoneInfo& rest = bd->bones[s_idx];
            BonePose relative =
                compose_moho(local, inverse_moho({rest.local_position, rest.local_rotation}));
            relative.position = vec3_scaled(relative.position, bd->model_scale);
            local = compose_moho(relative, pose.local[s_idx]);
        } else {
            local.position = vec3_scaled(local.position, bd->model_scale);
        }
        if (from_weight > 0.0f && s_idx < blend_from_set_.size() && blend_from_set_[s_idx]) {
            local = {vec3_lerp(local.position, blend_from_[s_idx].position, from_weight),
                     quat_nlerp(local.rotation, blend_from_[s_idx].rotation, from_weight)};
        }
        pose.set(scm, local);
        last_[s_idx] = local;
        last_set_[s_idx] = 1;
    }
}

// ---------------------------------------------------------------------------
// SlideManipulator
// ---------------------------------------------------------------------------

void SlideManipulator::set_goal(f32 x, f32 y, f32 z) {
    goal_ = {x, y, z};
    if (!world_units_ && owner_ && owner_->bone_data()) {
        goal_ = vec3_scaled(goal_, owner_->bone_data()->model_scale);
    }
    signaled_ = std::bit_cast<u32>(goal_.x) == std::bit_cast<u32>(current_.x) &&
                std::bit_cast<u32>(goal_.y) == std::bit_cast<u32>(current_.y) &&
                std::bit_cast<u32>(goal_.z) == std::bit_cast<u32>(current_.z);
}

void SlideManipulator::set_speed(f32 speed) {
    if (!(speed > 0.0f)) {
        speed_ = -1.0f;
        current_speed_ = 0.0f;
        return;
    }
    speed_ = speed * kSlideRate;
    if (!world_units_ && owner_ && owner_->bone_data()) {
        speed_ = owner_->bone_data()->model_scale * speed_;
    }
}

void SlideManipulator::set_acceleration(f32 acceleration) {
    acceleration_ = (acceleration > 0.0f ? acceleration : 0.0f) * kSlideRate;
}

void SlideManipulator::set_deceleration(f32 deceleration) {
    deceleration_ = (deceleration > 0.0f ? deceleration : 0.0f) * kSlideRate;
}

bool SlideManipulator::decelerates() const {
    const f32 dx = goal_.x - current_.x;
    const f32 dy = goal_.y - current_.y;
    const f32 dz = goal_.z - current_.z;
    const f32 remaining = std::sqrt((dx * dx + dz * dz) + dy * dy);
    const f32 rate = deceleration_ * 10.0f;
    const f32 speed = current_speed_ * 10.0f;
    const f32 braking = rate > 0.0f ? (speed * speed) / (rate * 2.0f) : 0.0f;
    return braking > remaining;
}

// Moho's CSlideManipulator::ManipulatorUpdate
void SlideManipulator::tick(f32 /*dt*/) {
    const Vector3 prev = current_;
    const auto capped = [max = speed_](f32 speed) {
        const f32 below = max > speed ? speed : max;
        return 0.0f > below ? 0.0f : below;
    };
    f32 speed = current_speed_;
    if (speed_ > 0.0f) {
        if (deceleration_ > 0.0f && decelerates()) {
            speed = capped(current_speed_ - deceleration_ * kSlideRate);
        } else if (acceleration_ > 0.0f) {
            speed = capped(acceleration_ * kSlideRate + current_speed_);
        } else {
            speed = speed_;
        }
    }
    Vector3 step{goal_.x - current_.x, goal_.y - current_.y, goal_.z - current_.z};
    const f32 length_sq = step.x * step.x + step.y * step.y + step.z * step.z;
    if (speed_ > 0.0f && !(speed * speed >= length_sq)) {
        const f32 scale = speed / std::sqrt(length_sq);
        current_ = {current_.x + step.x * scale, current_.y + step.y * scale,
                    current_.z + step.z * scale};
        current_speed_ = speed;
        signaled_ = false;
    } else {
        current_ = goal_;
        current_speed_ = 0.0f;
        signaled_ = true;
    }
    if (current_.x != prev.x || current_.y != prev.y || current_.z != prev.z) {
        mark_owner_pose_dirty();
    }
}

// ---------------------------------------------------------------------------
// Pose contributions
// ---------------------------------------------------------------------------

namespace {

constexpr f32 kPi = 3.14159265358979f;
constexpr f32 kDegToRad = kPi / 180.0f;

/// An angle difference wrapped to [-pi, pi].
f32 wrap_angle(f32 a) {
    while (a > kPi) a -= 2.0f * kPi;
    while (a < -kPi) a += 2.0f * kPi;
    return a;
}

Vector3 sub(const Vector3& a, const Vector3& b) {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}

/// Move `value` toward `goal` by at most `step`.
f32 approach(f32 value, f32 goal, f32 step) {
    if (goal > value) return std::min(goal, value + step);
    return std::max(goal, value - step);
}

/// A bone's rest frame in world space: its parent as currently posed,
/// composed with the bone's own bind transform (so without its own delta).
BonePose rest_frame_world(const Unit& unit, i32 bone) {
    const BoneInfo& info = unit.bone_data()->bones[static_cast<size_t>(bone)];
    BonePose parent;
    if (info.parent_index >= 0) parent = unit.bone_pose(info.parent_index);
    const Quaternion model_rot = quat_multiply(parent.rotation, info.local_rotation);
    const f32 s = unit.bone_data()->model_scale;
    const Vector3 offset = quat_rotate(parent.rotation, vec3_scaled(info.local_position, s));
    const Vector3 model_pos{parent.position.x + offset.x, parent.position.y + offset.y,
                            parent.position.z + offset.z};
    const Vector3 world = quat_rotate(unit.pending_orientation(), model_pos);
    const Vector3& at = unit.pending_position();
    return {{at.x + world.x, at.y + world.y, at.z + world.z},
            quat_multiply(unit.pending_orientation(), model_rot)};
}

bool descends_from(const BoneData& bd, i32 bone, i32 ancestor) {
    for (i32 b = bd.bones[static_cast<size_t>(bone)].parent_index; b >= 0;
         b = bd.bones[static_cast<size_t>(b)].parent_index) {
        if (b == ancestor) {
            return true;
        }
    }
    return false;
}

} // namespace

void RotateManipulator::apply_pose(PoseLocals& pose) {
    pose.rotate(bone_index_, quat_euler_roll(axis_, current_angle_));
}

void SlideManipulator::apply_pose(PoseLocals& pose) {
    pose.slide(bone_index_, current_);
}

// ---------------------------------------------------------------------------
// StorageManipulator
// ---------------------------------------------------------------------------

void StorageManipulator::tick(f32 /*dt*/) {
    if (!owner_ || owner_->is_being_built()) return;
    const Vector3 prev = current_;
    f32 full = 0;
    if (auto* army = sim_ ? sim_->get_army(owner_->army()) : nullptr) {
        const auto& res = mass_ ? army->economy().mass : army->economy().energy;
        if (res.max_storage > 0) full = res.stored / res.max_storage;
    }
    const f32 empty = 1.0f - full;
    const Vector3 target{empty_.x * empty + full_.x * full, empty_.y * empty + full_.y * full,
                         empty_.z * empty + full_.z * full};
    current_ = {current_.x * 0.9f + target.x * 0.1f, current_.y * 0.9f + target.y * 0.1f,
                current_.z * 0.9f + target.z * 0.1f};
    if (current_.x != prev.x || current_.y != prev.y || current_.z != prev.z) {
        mark_owner_pose_dirty();
    }
}

// ---------------------------------------------------------------------------
// ThrustManipulator
// ---------------------------------------------------------------------------

namespace {

Vector3 normalized_or_zero(const Vector3& v) {
    const f32 len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (len <= 1e-6f) {
        return {};
    }
    return {v.x / len, v.y / len, v.z / len};
}

Quaternion shortest_arc(const Vector3& from, const Vector3& to) {
    const Vector3 half = normalized_or_zero({from.x + to.x, from.y + to.y, from.z + to.z});
    const f32 w = from.x * half.x + from.y * half.y + from.z * half.z;
    if (w == 0.0f) {
        if (std::fabs(from.x) < std::fabs(from.y)) {
            const f32 inv = 1.0f / std::sqrt(from.y * from.y + from.z * from.z);
            return {0.0f, from.z * inv, -from.y * inv, 0.0f};
        }
        const f32 inv = 1.0f / std::sqrt(from.x * from.x + from.z * from.z);
        return {-from.z * inv, 0.0f, from.x * inv, 0.0f};
    }
    return {from.y * half.z - from.z * half.y, from.z * half.x - from.x * half.z,
            from.x * half.y - from.y * half.x, w};
}

// faf-re BlendOrientationDeltaByMaxAngle, shared by CThrustManipulator and
// CSlaveManipulator
bool turn_at_most(Quaternion& orientation, const Quaternion& target, f32 max_angle) {
    Quaternion delta = quat_multiply(quat_conjugate(orientation), target);
    if (delta.w < 0.0f) {
        delta = {-delta.x, -delta.y, -delta.z, -delta.w};
    }
    const f32 angle = 2.0f * osc::dmath::acos(std::min(delta.w, 1.0f));
    if (angle <= max_angle) {
        orientation = target;
        return true;
    }
    const Vector3 axis = normalized_or_zero({delta.x, delta.y, delta.z});
    const f32 s = osc::dmath::sin(max_angle * 0.5f);
    const Quaternion step{axis.x * s, axis.y * s, axis.z * s, osc::dmath::cos(max_angle * 0.5f)};
    orientation = quat_multiply(orientation, step);
    return false;
}

Quaternion bone_model_rotation(const PoseLocals& pose, const BoneData& bd, i32 bone) {
    Quaternion q = pose.local[static_cast<size_t>(bone)].rotation;
    for (i32 b = bone;;) {
        const auto i = static_cast<size_t>(b);
        if (i < pose.model_space.size() && pose.model_space[i]) {
            break;
        }
        const i32 parent = bd.bones[i].parent_index;
        if (parent < 0 || parent >= b || !pose.valid(parent)) {
            break;
        }
        q = quat_multiply(pose.local[static_cast<size_t>(parent)].rotation, q);
        b = parent;
    }
    return q;
}

} // namespace

void ThrustManipulator::set_rest(const Vector3& rest) {
    if (owner_ && !owner_->in_manipulator_tick()) owner_->ensure_pose();
    rest_ = rest;
    orientation_ = shortest_arc(rest_, {0.0f, 1.0f, 0.0f});
    mark_owner_pose_dirty();
}

void ThrustManipulator::set_thrusting_param(const Vector3& cap_min, const Vector3& cap_max,
                                            f32 turn_force_mult, f32 turn_speed) {
    if (owner_ && !owner_->in_manipulator_tick()) owner_->ensure_pose();
    cap_min_ = cap_min;
    cap_max_ = cap_max;
    turn_force_mult_ = turn_force_mult;
    turn_speed_ = turn_speed;
    mark_owner_pose_dirty();
}

void ThrustManipulator::tick(f32 dt) {
    if (!owner_ || owner_->is_being_built() || dt <= 0.0f) {
        return;
    }
    const Vector3 v = owner_->velocity();
    Vector3 accel{};
    if (has_last_velocity_) {
        accel = {(v.x - last_velocity_.x) / dt, (v.y - last_velocity_.y) / dt,
                 (v.z - last_velocity_.z) / dt};
    }
    last_velocity_ = v;
    has_last_velocity_ = true;
    const f32 mass = owner_->load_metric();
    force_ = {accel.x * mass, (accel.y + Projectile::GRAVITY) * mass, accel.z * mass};
}

Quaternion ThrustManipulator::turn_toward(const Vector3& local_force) {
    const Vector3 capped{std::min(cap_max_.x, std::max(cap_min_.x, local_force.x)),
                         std::min(cap_max_.y, std::max(cap_min_.y, local_force.y)),
                         std::min(cap_max_.z, std::max(cap_min_.z, local_force.z))};
    turn_at_most(orientation_, shortest_arc(rest_, normalized_or_zero(capped)), turn_speed_);
    return orientation_;
}

void ThrustManipulator::apply_pose(PoseLocals& pose) {
    const BoneData* bd = owner_ ? owner_->bone_data() : nullptr;
    if (!bd || owner_->is_being_built() || !pose.valid(bone_index_) ||
        static_cast<size_t>(bone_index_) >= bd->bones.size()) {
        return;
    }
    const Quaternion world =
        quat_multiply(owner_->pending_orientation(), bone_model_rotation(pose, *bd, bone_index_));
    pose.rotate(bone_index_, turn_toward(quat_rotate(quat_conjugate(world), force_)));
}

// ---------------------------------------------------------------------------
// SlaverManipulator
// ---------------------------------------------------------------------------

void SlaverManipulator::set_slave_bone(i32 b) {
    if (slave_bone_ != b) {
        if (owner_ && !owner_->in_manipulator_tick()) owner_->ensure_pose();
        slave_bone_ = b;
        mark_owner_pose_dirty();
    }
}

void SlaverManipulator::set_master_bone(i32 b) {
    if (master_bone_ != b) {
        if (owner_ && !owner_->in_manipulator_tick()) owner_->ensure_pose();
        master_bone_ = b;
        mark_owner_pose_dirty();
    }
}

void SlaverManipulator::set_max_rate(f32 degrees_per_second) {
    max_rate_rad_ = degrees_per_second * kDegToRad;
}

void SlaverManipulator::tick(f32 dt) {
    const Quaternion prev = current_;
    if (max_rate_rad_ < 0.0f) {
        current_ = master_turn_;
        at_goal_ = true;
    } else {
        at_goal_ = turn_at_most(current_, master_turn_, max_rate_rad_ * dt);
    }
    if (current_.x != prev.x || current_.y != prev.y || current_.z != prev.z ||
        current_.w != prev.w) {
        mark_owner_pose_dirty();
    }
}

void SlaverManipulator::after_pose(const PoseLocals& pose) {
    const BoneData* bd = owner_ ? owner_->bone_data() : nullptr;
    if (!bd || !pose.valid(master_bone_) || !bd->is_valid(master_bone_)) {
        return;
    }
    const Quaternion& rest = bd->bones[static_cast<size_t>(master_bone_)].local_rotation;
    const Quaternion& now = pose.local[static_cast<size_t>(master_bone_)].rotation;
    if (now.x == rest.x && now.y == rest.y && now.z == rest.z && now.w == rest.w) {
        master_turn_ = {};
        return;
    }
    master_turn_ = quat_multiply(quat_conjugate(rest), now);
}

// ---------------------------------------------------------------------------
// AimManipulator
// ---------------------------------------------------------------------------

void AimManipulator::set_firing_arc(f32 yaw_min, f32 yaw_max, f32 yaw_speed, f32 pitch_min,
                                    f32 pitch_max, f32 pitch_speed) {
    yaw_min_ = yaw_min * kDegToRad;
    yaw_max_ = yaw_max * kDegToRad;
    yaw_speed_ = yaw_speed * kDegToRad;
    pitch_min_ = pitch_min * kDegToRad;
    pitch_max_ = pitch_max * kDegToRad;
    pitch_speed_ = pitch_speed * kDegToRad;
}

void AimManipulator::set_heading_pitch(f32 h, f32 p) {
    const f32 prev_h = heading_;
    const f32 prev_p = pitch_;
    const bool full_circle = yaw_max_ - yaw_min_ >= 2.0f * kPi - 1e-4f;
    const f32 next_h = full_circle ? wrap_angle(h) : std::clamp(h, yaw_min_, yaw_max_);
    const f32 next_p = std::clamp(p, pitch_min_, pitch_max_);
    if (next_h != prev_h || next_p != prev_p) {
        if (owner_ && !owner_->in_manipulator_tick()) owner_->ensure_pose();
        heading_ = next_h;
        pitch_ = next_p;
        mark_owner_pose_dirty();
    }
}

void AimManipulator::set_yaw_bone(i32 b) {
    if (yaw_bone_ != b) {
        if (owner_ && !owner_->in_manipulator_tick()) owner_->ensure_pose();
        yaw_bone_ = b;
        if (owner_) owner_->rebuild_manipulator_flags();
        mark_owner_pose_dirty();
    }
}

void AimManipulator::set_pitch_bone(i32 b) {
    if (pitch_bone_ != b) {
        if (owner_ && !owner_->in_manipulator_tick()) owner_->ensure_pose();
        pitch_bone_ = b;
        if (owner_) owner_->rebuild_manipulator_flags();
        mark_owner_pose_dirty();
    }
}

void AimManipulator::set_aims_straight_on_disable(bool b) {
    if (aims_straight_on_disable_ != b) {
        if (owner_ && !owner_->in_manipulator_tick()) owner_->ensure_pose();
        aims_straight_on_disable_ = b;
        if (owner_) {
            owner_->rebuild_manipulator_flags();
            owner_->mark_pose_order_dirty();
            owner_->mark_pose_dirty();
        }
    }
}

void AimManipulator::set_builder_arm(bool b) {
    if (builder_arm_ != b) {
        if (owner_ && !owner_->in_manipulator_tick()) owner_->ensure_pose();
        builder_arm_ = b;
        if (owner_) {
            owner_->rebuild_manipulator_flags();
            owner_->mark_pose_order_dirty();
            owner_->mark_pose_dirty();
        }
    }
}

i32 AimManipulator::hold_ticks(const Unit& unit) const {
    if (reset_pose_ticks_ > 0) {
        return reset_pose_ticks_;
    }
    const auto& weapons = unit.weapons();
    if (weapon_index_ >= 0 && static_cast<size_t>(weapon_index_) < weapons.size()) {
        const Weapon* direct = weapons[static_cast<size_t>(weapon_index_)].get();
        if (direct->weapon_index == weapon_index_) {
            return direct->aim_reset_ticks;
        }
    }
    for (const auto& weapon : weapons) {
        if (weapon->weapon_index == weapon_index_) {
            return weapon->aim_reset_ticks;
        }
    }
    return 1;
}

void AimManipulator::tick(f32 dt) {
    const Unit* unit = owner_;
    if (builder_arm_) {
        if (!unit || !unit->bone_data()) {
            on_target_ = has_target_;
        }
        return;
    }
    const bool bones = unit && unit->bone_data() && unit->bone_data()->is_valid(yaw_bone_);
    const bool pitches = bones && unit->bone_data()->is_valid(pitch_bone_);
    const bool full_circle = yaw_max_ - yaw_min_ >= 2.0f * kPi - 1e-4f;

    // Disabled (run only for AimsStraightOnDisable), it takes no target
    const bool tracks = has_target_ && enabled();

    // No bones to turn: nothing to wait for.
    if (!bones) {
        on_target_ = tracks;
        tracking_ = false;
        return;
    }
    if (tracks && unsolved_) {
        reset_ticks_ = hold_ticks(*unit);
        on_target_ = false;
        return;
    }

    f32 want_heading = 0;
    f32 want_pitch = 0;
    bool reachable = true;
    if (tracks) {
        reset_ticks_ = hold_ticks(*unit);
        // The target in the yaw bone's rest frame: heading about its Y axis
        // from its forward (+Z); pitch from the pitch bone, once turned.
        const BonePose yaw = rest_frame_world(*unit, yaw_bone_);
        const Quaternion to_local = quat_conjugate(yaw.rotation);
        const Vector3& reference = yaw.position;
        const auto elevated = [&](const Vector3& d) {
            const f32 flat = std::sqrt(d.x * d.x + d.z * d.z);
            if (!elevation_ || flat <= 0.0f) {
                return d;
            }
            const f32 across = osc::dmath::cos(*elevation_) / flat;
            return Vector3{d.x * across, osc::dmath::sin(*elevation_), d.z * across};
        };
        const Vector3 v = quat_rotate(to_local, elevated(sub(target_, reference)));
        want_heading = osc::dmath::atan2(v.x, v.z);
        const Vector3 from = pitches ? unit->bone_world_position(pitch_bone_) : yaw.position;
        // Moho's CAimManipulator::CheckTracking: the pitch in the pitch bone's
        // frame as the animation left it.
        Quaternion barrel{};
        if (pitches && descends_from(*unit->bone_data(), pitch_bone_, yaw_bone_)) {
            const Quaternion yaw_posed = unit->bone_pose(yaw_bone_).rotation;
            const Quaternion pitch_posed = unit->bone_pose(pitch_bone_).rotation;
            barrel = quat_multiply(quat_multiply(quat_conjugate(yaw_posed), pitch_posed),
                                   quat_axis_angle('x', pitch_));
        }
        const Vector3 w =
            quat_rotate(quat_conjugate(barrel),
                        quat_rotate(quat_axis_angle('y', -want_heading),
                                    quat_rotate(to_local, elevated(sub(target_, from)))));
        want_pitch = osc::dmath::atan2(w.y, std::sqrt(w.x * w.x + w.z * w.z));
        if (!full_circle) {
            // Measured about the arc's centre, so an arc across +-180 deg
            // (a rear turret) still contains the headings it should.
            const f32 centre = 0.5f * (yaw_min_ + yaw_max_);
            want_heading = centre + wrap_angle(want_heading - centre);
            reachable = want_heading >= yaw_min_ && want_heading <= yaw_max_;
            want_heading = std::clamp(want_heading, yaw_min_, yaw_max_);
        }
        if (pitches) {
            // YawOnlyOnTarget: the pitch is no part of being on target (Moho's
            // CAimManipulator::CheckTracking skips the pitch lane's test).
            if (!yaw_only_on_target_)
                reachable = reachable && want_pitch >= pitch_min_ && want_pitch <= pitch_max_;
            want_pitch = std::clamp(want_pitch, pitch_min_, pitch_max_);
        }
    } else {
        // Hold the pose for the reset time, then return to rest.
        on_target_ = false;
        if (reset_ticks_ > 0) {
            --reset_ticks_;
            return;
        }
        want_heading = full_circle ? 0.0f : std::clamp(0.0f, yaw_min_, yaw_max_);
        want_pitch = std::clamp(0.0f, pitch_min_, pitch_max_);
        if (heading_ == want_heading && (!pitches || pitch_ == want_pitch)) {
            return;
        }
    }

    const f32 prev_h = heading_;
    const f32 prev_p = pitch_;
    const f32 heading_left =
        full_circle ? wrap_angle(want_heading - heading_) : want_heading - heading_;
    if (full_circle) {
        heading_ = wrap_angle(heading_ + approach(0.0f, heading_left, yaw_speed_ * dt));
    } else {
        heading_ = approach(heading_, want_heading, yaw_speed_ * dt);
    }
    if (pitches) {
        pitch_ = approach(pitch_, want_pitch, pitch_speed_ * dt);
    }
    if (heading_ != prev_h || pitch_ != prev_p) {
        mark_owner_pose_dirty();
    }

    if (!tracks) return;
    const f32 heading_error =
        std::fabs(full_circle ? wrap_angle(want_heading - heading_) : want_heading - heading_);
    const f32 pitch_error = pitches && !yaw_only_on_target_ ? std::fabs(want_pitch - pitch_) : 0.0f;
    on_target_ = reachable && heading_error <= tolerance_ && pitch_error <= tolerance_;
}

void AimManipulator::apply_pose(PoseLocals& pose) {
    if (builder_arm_) {
        track_build_aim(pose);
        return;
    }
    if (yaw_bone_ < 0) return;
    pose.rotate(yaw_bone_, quat_axis_angle('y', heading_));
    // Pitch turns the barrel's forward (+Z) up: about local X, negated. On
    // a single-bone turret it follows the yaw on the same bone.
    if (pitch_bone_ >= 0) pose.rotate(pitch_bone_, quat_axis_angle('x', -pitch_));
}

namespace {

constexpr u32 kOffTarget = 1;
constexpr u32 kHeadingMoves = 2;

/// Moho's COORDS_Pitch(Vector3): the arc cosine by its fast polynomial, less pi/2.
f32 coords_pitch(const Vector3& v) {
    const f32 length = std::sqrt((v.x * v.x + v.y * v.y) + v.z * v.z);
    const f32 y = v.y / length;
    const f32 root = std::sqrt(1.0f - y);
    const f32 poly = y * (((y * -0.018729299f) + 0.074261002f) * y - 0.21211439f) + 1.5707288f;
    return root * poly - 1.5707964f;
}

/// A bone's composite turn in the pose being built, composed as VTransform::Compose.
Quaternion composite_turn(const Unit& unit, const PoseLocals& pose, i32 bone) {
    const auto i = static_cast<size_t>(bone);
    const i32 parent = unit.bone_data()->bones[i].parent_index;
    const bool model = i < pose.model_space.size() && pose.model_space[i] != 0;
    const Quaternion up = model || parent < 0 || static_cast<size_t>(parent) >= i
                              ? unit.pending_orientation()
                              : composite_turn(unit, pose, parent);
    return compose_moho({{}, pose.local[i].rotation}, {{}, up}).rotation;
}

void turn_bone(PoseLocals& pose, i32 bone, const Quaternion& q) {
    if (q.x == 0 && q.y == 0 && q.z == 0 && q.w == 1) {
        return;
    }
    auto& b = pose.local[static_cast<size_t>(bone)];
    b.rotation = quat_multiply_moho(b.rotation, q);
    pose.changed = true;
}

} // namespace

u32 AimManipulator::track_lane(PoseLocals& pose, const Vector3& dir, bool heading, bool world,
                               f32 slew_scale) {
    Vector3 t = dir;
    if (!world) {
        const Quaternion o = composite_turn(*owner_, pose, heading ? yaw_bone_ : pitch_bone_);
        t = mult_quad_vec({-o.x, -o.y, -o.z, o.w}, dir);
    }
    const f32 lo = heading ? yaw_min_ : pitch_min_;
    const f32 hi = heading ? yaw_max_ : pitch_max_;
    const f32 centre = signed_angle_moho(static_cast<f32>((static_cast<f64>(lo) + hi) * 0.5));
    const f32 half_arc = static_cast<f32>(std::fabs(static_cast<f64>(hi) - lo) * 0.5);
    f32 desired;
    if (heading) {
        desired = osc::dmath::atan2(t.x, t.z);
    } else {
        const f32 half = centre * 0.5f;
        const Vector3 p =
            mult_quad_vec({osc::dmath::sin(half), 0.0f, 0.0f, osc::dmath::cos(half)}, t);
        desired = centre - coords_pitch(p);
    }
    f32& angle = heading ? heading_ : pitch_;
    f32 step;
    if (!(half_arc >= 3.1405928f)) {
        f32 c = signed_angle_moho(desired - centre);
        if (!(half_arc > c)) {
            c = half_arc;
        }
        if (-half_arc > c) {
            c = -half_arc;
        }
        step = (c + centre) - angle;
    } else {
        step = signed_angle_moho(desired - angle);
    }
    const f32 slew = (heading ? yaw_speed_ : pitch_speed_) * 0.1f * slew_scale;
    if (std::fabs(step) > slew) {
        step = std::copysign(slew, step);
    }
    angle = signed_angle_moho(step + angle);
    u32 bits = 0;
    if (heading) {
        if (std::fabs(step) > 9.99999975e-06f) {
            bits |= kHeadingMoves;
        }
        if (std::fabs(signed_angle_moho(angle - desired)) > 0.261799395f) {
            bits |= kOffTarget;
        }
    }
    return bits;
}

void AimManipulator::note_pose() {
    if (const Unit* unit = owner_) {
        aim_from_ = unit->bone_world_position(
            muzzle_bone_ >= 0 ? muzzle_bone_ : (pitch_bone_ >= 0 ? pitch_bone_ : yaw_bone_));
    }
}

void AimManipulator::track_build_aim(PoseLocals& pose) {
    was_tracking_ = tracking_;
    const Unit* unit = owner_;
    if (!unit || !unit->bone_data()) {
        return;
    }
    const BoneData& bd = *unit->bone_data();
    Vector3 dir{0.0f, 0.0f, 1.0f};
    if (has_target_) {
        const f32 dx = target_.x - aim_from_.x;
        const f32 dy = target_.y - aim_from_.y;
        const f32 dz = target_.z - aim_from_.z;
        const f32 length = std::sqrt((dz * dz + dx * dx) + dy * dy);
        dir = {0.0f, 0.0f, 0.0f};
        if (length > 0.0f) {
            const f32 inv = 1.0f / length;
            dir = {dx * inv, dy * inv, dz * inv};
        }
    }
    const bool world = !has_target_;
    const f32 slew_scale = has_target_ ? 1.0f : 0.25f;
    u32 bits = 0;
    if (bd.is_valid(yaw_bone_)) {
        bits = track_lane(pose, dir, true, world, slew_scale);
        const f32 half = heading_ * 0.5f;
        turn_bone(pose, yaw_bone_, {0.0f, osc::dmath::sin(half), 0.0f, osc::dmath::cos(half)});
    }
    if (bd.is_valid(pitch_bone_)) {
        bits |= track_lane(pose, dir, false, world, slew_scale);
        const f32 half = -pitch_ * 0.5f;
        turn_bone(pose, pitch_bone_, {osc::dmath::sin(half), 0.0f, 0.0f, osc::dmath::cos(half)});
    }
    tracking_ = (bits & kHeadingMoves) != 0;
    if (has_target_) {
        on_target_ = (bits & kOffTarget) == 0;
    }
}

// ---------------------------------------------------------------------------
// BoneEntityManipulator
// ---------------------------------------------------------------------------

void BoneEntityManipulator::apply_pose(PoseLocals& pose) {
    const Entity* target = sim_ ? sim_->entity_registry().find(target_id_) : nullptr;
    if (!owner_ || !target || target->destroyed()) {
        pose.set_model(bone_index_, {{0.0f, -10000.0f, 0.0f}, Quaternion{}});
        return;
    }
    const BonePose world = target->bone_world_transform(target_bone_);
    pose.set_model(
        bone_index_,
        pose_relative({owner_->pending_position(), owner_->pending_orientation()}, world));
}

} // namespace osc::sim
