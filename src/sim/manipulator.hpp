#pragma once

#include "core/interned_string.hpp"
#include "core/types.hpp"
#include "sim/entity.hpp" // Vector3, Quaternion
#include "sim/pose.hpp"
#include "sim/waitable.hpp"

#include <array>
#include <limits>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace osc::sim {

class AnimCache;
class SimState;
class Unit;
struct SCAData;

/// Base class for all manipulators (rotators, animators, sliders, aim controllers).
/// Manipulators are lightweight C++ objects owned by Units, NOT entities.
/// They use the _c_object lightuserdata pattern for Lua binding.
class Manipulator : public Waitable {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    enum class Kind : u8 {
        Rotate = 1,
        Anim,
        Slide,
        Aim,
        Slaver,
        CollisionDetector,
        FootPlant,
        Storage,
        Thrust,
        BoneEntity,
    };

    ~Manipulator() override = default;

    Kind kind() const { return kind_; }

    Unit* owner() const { return owner_; }
    void set_owner(Unit* u) { owner_ = u; }

    i32 bone_index() const { return bone_index_; }
    void set_bone_index(i32 b);

    i32 precedence() const { return precedence_; }
    void set_precedence(i32 p);

    bool enabled() const { return enabled_; }
    void set_enabled(bool e);

    bool is_destroyed() const { return destroyed_; }
    void mark_destroyed();

    /// Registry ref to this manipulator's Lua table (LUA_NOREF if none).
    /// Whoever frees the manipulator nulls that table's _c_object first
    /// (Unit::detach_manipulator_tables), so scripts that keep the handle --
    /// trash bags Destroy() everything again at unit death -- see a dead
    /// object rather than freed memory.
    int lua_table_ref() const { return lua_table_ref_; }
    void set_lua_table_ref(int ref) { lua_table_ref_ = ref; }

    /// Per-tick update. Called from Unit::tick_manipulators().
    virtual void tick(f32 dt) = 0;

    /// Whether the manipulator has reached its goal (for WaitFor).
    virtual bool is_at_goal() const = 0;

    /// Apply this manipulator to its bones in the unit's pose (see
    /// Unit::bone_pose), on top of the lower-precedence ones before it.
    virtual void apply_pose(PoseLocals& /*pose*/) {}
    virtual void after_pose(const PoseLocals& /*pose*/) {}

    // Waitable interface
    bool is_done() const override;
    bool is_cancelled() const override { return destroyed_; }

protected:
    explicit Manipulator(Kind k) : kind_(k) {}
    void mark_owner_pose_dirty();

    Kind kind_;
    Unit* owner_ = nullptr;
    i32 bone_index_ = 0;
    i32 precedence_ = 0;
    bool enabled_ = true;
    bool destroyed_ = false;
    int lua_table_ref_ = -2; // LUA_NOREF
};

// ---------------------------------------------------------------------------
// RotateManipulator — rotates a bone around an axis
// ---------------------------------------------------------------------------
class RotateManipulator : public Manipulator {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    RotateManipulator() : Manipulator(Kind::Rotate) {}

    void tick(f32 dt) override;
    bool is_at_goal() const override { return signaled_; }

    void set_axis(const Vector3& a);
    const Vector3& axis() const { return axis_; }

    void set_goal(f32 degrees);
    void clear_goal();
    void set_speed(f32 degrees_per_second);
    void set_target_speed(f32 degrees_per_second);
    void set_accel(f32 degrees_per_second_squared);
    void set_current_angle(f32 degrees);
    f32 current_angle() const;
    void set_spin_down(bool sd) { spin_down_ = sd; }
    bool has_goal() const { return has_goal_; }
    void apply_pose(PoseLocals& pose) override;

private:
    Vector3 axis_{0, 1, 0};
    f32 current_angle_ = 0; // radians
    f32 goal_angle_ = 0;    // radians
    f32 speed_ = 0;         // radians per tick
    f32 target_speed_ = 0;  // radians per tick
    f32 accel_ = 0;         // radians per tick per tick
    bool has_goal_ = false;
    bool spin_down_ = false;
    bool signaled_ = true;
};

// ---------------------------------------------------------------------------
// AnimManipulator — plays skeletal animations with SCA bone matrix computation
// ---------------------------------------------------------------------------
class AnimManipulator : public Manipulator {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    AnimManipulator() : Manipulator(Kind::Anim) {}

    void tick(f32 dt) override;
    bool is_at_goal() const override;

    void play_anim(const std::string& anim, bool loop,
                   AnimCache* cache = nullptr);
    void set_rate(f32 rate);
    f32 rate() const { return rate_; }
    /// SetDirectionalAnim: the animation runs backward while its unit backs
    /// up (Moho's CAnimationManipulator: rate negated while the unit's
    /// velocity is against its facing; the Megalith's walk).
    void set_directional(bool on) { directional_ = on; }
    bool directional() const { return directional_; }
    void set_motion_scaled(bool on) { motion_scaled_ = on; }
    bool motion_scaled() const { return motion_scaled_; }
    void set_overwrite_mode(bool on);
    bool overwrite_mode() const { return overwrite_; }
    void set_disable_on_signal(bool on);
    bool disable_on_signal() const { return disable_on_signal_; }
    void set_animation_fraction(f32 frac);
    f32 animation_fraction() const { return duration_ > 0.0f ? time_ / duration_ : 0.0f; }
    f32 animation_duration() const { return duration_; }
    void set_animation_time(f32 time);
    f32 animation_time() const { return time_; }
    const std::string& current_anim() const { return current_anim_; }

    const SCAData* sca_data() const { return sca_data_; }

    /// Per-bone enable/disable (for weapon firing bone animation control).
    void set_bone_enabled(i32 scm_idx, bool enabled, bool with_descendants);
    bool is_bone_enabled(i32 scm_idx) const;

    /// Set cross-fade blend duration for animation transitions.
    void set_blend_time(f32 seconds);
    f32 blend_time() const { return blend_time_; }

    /// As Moho's CAnimationManipulator::ManipulatorUpdate.
    void apply_pose(PoseLocals& pose) override;

private:
    void update_signal();

    std::string current_anim_;
    f32 rate_ = 1.0f;         // Moho's starts at 1: PlayAnim alone plays it
    f32 time_ = 0.0f;
    f32 duration_ = 0.0f;
    bool looping_ = false;
    bool directional_ = false;
    bool motion_scaled_ = false;
    bool signaled_ = false;
    bool overwrite_ = false;
    bool disable_on_signal_ = false;

    const SCAData* sca_data_ = nullptr;
    std::vector<i32> sca_to_scm_map_;  // SCA bone → SCM bone index
    std::unordered_set<i32> disabled_bones_;  // SCM bone indices to skip

    // Cross-fade blending state
    f32 blend_time_ = 0.0f;        // Moho's animator doesn't cross-fade; SetBlendTime opts in
    f32 blend_remaining_ = 0.0f;   // time left in current cross-fade (0 = no blend)
    // The transforms this animator set last (by SCM bone), and at a switch
    // of animation the ones it cross-fades from.
    std::vector<BonePose> last_;
    std::vector<u8> last_set_;
    std::vector<BonePose> blend_from_;
    std::vector<u8> blend_from_set_;
};

// ---------------------------------------------------------------------------
// SlideManipulator — linear bone translation
// ---------------------------------------------------------------------------
class SlideManipulator : public Manipulator {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    SlideManipulator() : Manipulator(Kind::Slide) {}

    void tick(f32 dt) override;
    bool is_at_goal() const override { return signaled_; }

    /// In the unit's model units unless set_world_units came first, as Moho's.
    void set_goal(f32 x, f32 y, f32 z);
    void set_speed(f32 speed);
    void set_acceleration(f32 acceleration);
    void set_deceleration(f32 deceleration);
    void set_world_units(bool wu) { world_units_ = wu; }

    const Vector3& current() const { return current_; }
    const Vector3& goal() const { return goal_; }
    void apply_pose(PoseLocals& pose) override;

private:
    bool decelerates() const;

    Vector3 current_ = {0, 0, 0};
    Vector3 goal_ = {0, 0, 0};
    f32 speed_ = std::numeric_limits<f32>::infinity(); // per tick
    f32 current_speed_ = 0;
    f32 acceleration_ = 0;
    f32 deceleration_ = 0;
    bool world_units_ = false;
    bool signaled_ = true;
};

// ---------------------------------------------------------------------------
// AimManipulator — weapon turret aiming
// ---------------------------------------------------------------------------
class AimManipulator : public Manipulator {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    AimManipulator() : Manipulator(Kind::Aim) {}

    /// Turn heading and pitch toward the target at the arc's slew speeds, within its limits, as
    /// the pose is built; with no target, straight ahead after the reset time. On target within
    /// the tolerance the weapon gave.
    void tick(f32 dt) override;
    bool is_at_goal() const override { return on_target_; }
    void apply_pose(PoseLocals& pose) override;

    /// Arc limits in degrees (relative to the bones' rest pose) and slew
    /// speeds in degrees per second, as SetFiringArc takes them.
    void set_firing_arc(f32 yaw_min, f32 yaw_max, f32 yaw_speed,
                        f32 pitch_min, f32 pitch_max, f32 pitch_speed);
    /// Snap to a heading and pitch (radians), inside the arc or not.
    void set_heading_pitch(f32 h, f32 p);
    f32 heading() const { return heading_; } // radians
    f32 pitch() const { return pitch_; }     // radians
    bool on_target() const { return on_target_; }
    /// SetResetPoseTime's, in ticks (0: its weapon's)
    void set_reset_pose_ticks(i32 t) { reset_pose_ticks_ = t; }
    void set_aim_heading_offset(f32 degrees);

    void set_yaw_bone(i32 b);
    void set_pitch_bone(i32 b);
    void set_muzzle_bone(i32 b) {
        muzzle_bone_ = b;
        noted_ahead_ = false;
    }
    i32 yaw_bone() const { return yaw_bone_; }
    i32 pitch_bone() const { return pitch_bone_; }

    /// The weapon (index within its unit) this controller aims for, and the
    /// label it was created with (OnStartTracking's argument, SetFireControl's).
    void set_weapon(i32 weapon_index, std::string_view label) {
        weapon_index_ = weapon_index;
        label_ = label;
    }
    i32 weapon_index() const { return weapon_index_; }
    const std::string& label() const { return label_.str(); }

    void set_target(const Vector3& world, f32 tolerance_radians) {
        target_ = world;
        tolerance_ = tolerance_radians;
        has_target_ = true;
        target_gone_ = false;
        weapon_aims_ = false;
    }
    /// Weapon::aim gives it the direction as its unit steps.
    void set_weapon_target(f32 tolerance_radians) {
        set_target({}, tolerance_radians);
        weapon_aims_ = true;
        direction_ = kNoDirection;
    }
    bool takes_direction() const {
        return weapon_aims_ && has_target_ && !target_gone_ && enabled();
    }
    void set_direction(const Vector3& dir) { direction_ = dir; }
    void clear_target() { has_target_ = false; }
    /// Its weapon keeps a target that is dead or gone (Moho's CAiTarget::HasTarget): it holds,
    /// off target.
    void set_target_gone() {
        has_target_ = true;
        target_gone_ = true;
    }
    bool has_target() const { return has_target_; }
    const Vector3& target() const { return target_; }
    /// Its weapon's YawOnlyOnTarget: on target once the heading is, whatever
    /// the pitch (the barrel still turns toward it). Moho copies the weapon's
    /// blueprint into the controller as it is made.
    void set_yaw_only_on_target(bool b) { yaw_only_on_target_ = b; }
    bool yaw_only_on_target() const { return yaw_only_on_target_; }
    /// Its weapon's AimsStraightOnDisable: disabled, it goes on but takes no
    /// target, so after its reset time it turns back to straight ahead
    /// (Moho's CAimManipulator::ManipulatorUpdate); without, a disabled one
    /// isn't run.
    void set_aims_straight_on_disable(bool b);
    bool aims_straight_on_disable() const { return aims_straight_on_disable_; }
    /// CreateBuilderArmController's: the unit's build orders aim it
    void set_builder_arm(bool b);
    bool builder_arm() const { return builder_arm_; }
    bool turns_in_pose() const { return turns_in_pose_; }
    void set_alone(bool b) { alone_ = b; }
    /// It turned in its last step, as its weapon's or builder's script hears when that changes.
    bool tracking() const { return tracking_; }
    bool tracking_untold() const { return tracking_ != told_tracking_; }
    void set_tracking_told() { told_tracking_ = tracking_; }
    bool may_change_tracking() const;
    /// Keep where its reference bone stands and faces: it aims from there in its next turn, as
    /// Moho's from its actor's prior pose.
    void note_pose();
    /// Find that ahead of time, if it aims (Unit::note_arms): what it aims from stays as it was
    /// until note_pose() takes it.
    void note_ahead();
    const Vector3& aim_from() const { return aim_from_; }
    const Vector3& aim_forward() const { return aim_forward_; }

private:
    /// Moho's mResetTime as it tracks: SetResetPoseTime's, else its weapon's
    i32 hold_ticks(const Unit& unit) const;
    Vector3 aim_direction(const Unit& unit) const;
    struct Lane {
        f32 desired;
        f32 step;
        f32 angle;
    };
    Lane lane(const Vector3& dir, bool heading, f32 slew_scale) const;
    i32 reference_bone() const {
        return muzzle_bone_ >= 0 ? muzzle_bone_ : (pitch_bone_ >= 0 ? pitch_bone_ : yaw_bone_);
    }
    /// Moho's CAimManipulator::Track and CBuilderArmManipulator::TrackAimDirection: turn toward
    /// `dir`, in the world or (`ahead`) in the bones' own frames, and tell whether it is there.
    bool track(const Vector3& dir, bool ahead, PoseLocals* pose, f32 slew_scale);
    void turn_bones(PoseLocals& pose, bool heading) const;
    void track_build_aim(PoseLocals& pose);
    void look_ahead(const Unit& unit);

    // First what each tick asks of every arm, to know whether there is work for it.
    i32 yaw_bone_ = -1;
    i32 pitch_bone_ = -1;
    i32 muzzle_bone_ = -1;
    i32 weapon_index_ = -1;
    bool has_target_ = false;
    bool target_gone_ = false;
    bool weapon_aims_ = false;
    bool on_target_ = false;
    bool builder_arm_ = false;
    bool tracking_ = false;
    bool told_tracking_ = false;
    bool yaw_only_on_target_ = false;
    bool aims_straight_on_disable_ = false;
    bool pitch_led_ = false; // its pitch turned their one bone before its heading
    bool alone_ = false;
    bool turns_in_pose_ = false;
    bool settled_ = false;
    bool noted_ahead_ = false; // transient: note_ahead() looked, for its unit's arms_noted()
    f32 tolerance_ = 0;
    i32 reset_ticks_ = 0; // mResetTime
    i32 reset_pose_ticks_ = 0;
    f32 heading_ = 0; // radians, from the rest pose
    f32 pitch_ = 0;
    f32 aim_heading_offset_ = 0; // radians
    InternedString label_;
    Vector3 target_;
    Vector3 direction_ = kNoDirection;
    Vector3 aim_from_;
    Vector3 aim_forward_{0.0f, 0.0f, 1.0f};
    Vector3 ahead_from_; // transient, as noted_ahead_
    Vector3 ahead_forward_;
    // Arc in radians; speeds in radians per second.
    f32 yaw_min_ = -3.14159265f, yaw_max_ = 3.14159265f, yaw_speed_ = 3.14159265f;
    f32 pitch_min_ = -1.5707963f, pitch_max_ = 1.5707963f, pitch_speed_ = 3.14159265f;
};

// ---------------------------------------------------------------------------
// SlaverManipulator — turns a bone as another has turned from its bind pose
// (CreateSlaver; faf-re CSlaveManipulator)
// ---------------------------------------------------------------------------
class SlaverManipulator : public Manipulator {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    SlaverManipulator() : Manipulator(Kind::Slaver) {}

    /// Moho reads the master from CAniActor's prior pose.
    void tick(f32 dt) override;
    bool is_at_goal() const override { return at_goal_; }
    void apply_pose(PoseLocals& pose) override { pose.rotate(slave_bone_, current_); }
    void after_pose(const PoseLocals& pose) override;

    void set_slave_bone(i32 b);
    void set_master_bone(i32 b);
    i32 slave_bone() const { return slave_bone_; }
    i32 master_bone() const { return master_bone_; }
    void set_max_rate(f32 degrees_per_second);

private:
    i32 slave_bone_ = 0;
    i32 master_bone_ = 0;
    Quaternion master_turn_{};
    Quaternion current_{};
    f32 max_rate_rad_ = -1.0f;
    bool at_goal_ = true;
};

// ---------------------------------------------------------------------------
// CollisionDetectorManipulator — Moho's CCollisionManipulator (0x637C90)
// ---------------------------------------------------------------------------
/// Watches bones as the unit's pose moves them, and tells the unit's script
/// (Unit::check_collision_detectors). It is made disabled: retail's units
/// enable theirs while they move. Without a terrain check a watched bone
/// collides once it drops below kFootHeight in the unit's own frame
/// (OnAnimCollision, once until it rises again: a walker's footfall); with
/// one, once it drops below the surface, the water's if higher
/// (OnAnimTerrainCollision), and again as it comes back above
/// (OnNotAnimTerrainCollision).
class CollisionDetectorManipulator : public Manipulator {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    CollisionDetectorManipulator() : Manipulator(Kind::CollisionDetector) {}

    /// The height in the unit's frame a bone collides below.
    static constexpr f32 kFootHeight = 0.1f;

    struct Watch {
        i32 bone = -1;
        bool below_foot_height = false; ///< told OnAnimCollision
        bool below_surface = false;     ///< told OnAnimTerrainCollision
    };

    void tick(f32 /*dt*/) override {}
    bool is_at_goal() const override { return true; }

    /// WatchBone: a bone the unit hasn't is not watched.
    void watch_bone(i32 bone_idx) {
        if (bone_idx >= 0) watched_.push_back({bone_idx});
    }
    std::vector<Watch>& watched() { return watched_; }
    const std::vector<Watch>& watched() const { return watched_; }
    /// EnableTerrainCheck: test the watched bones against the surface
    /// instead (FAF's crashing aircraft).
    void set_terrain_check(bool on) { terrain_check_ = on; }
    bool terrain_check() const { return terrain_check_; }

private:
    std::vector<Watch> watched_;
    bool terrain_check_ = false;
};

// ---------------------------------------------------------------------------
// FootPlantManipulator — IK foot placement on terrain
// ---------------------------------------------------------------------------
class FootPlantManipulator : public Manipulator {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    FootPlantManipulator() : Manipulator(Kind::FootPlant) {}

    void tick(f32 /*dt*/) override {} // IK deferred
    bool is_at_goal() const override { return true; }

    void set_foot_bone(i32 b) { foot_bone_ = b; }
    void set_knee_bone(i32 b) { knee_bone_ = b; }
    void set_hip_bone(i32 b) { hip_bone_ = b; }
    void set_straight_legs(bool s) { straight_legs_ = s; }
    void set_max_foot_fall(f32 m) { max_foot_fall_ = m; }

private:
    i32 foot_bone_ = 0;
    i32 knee_bone_ = 0;
    i32 hip_bone_ = 0;
    bool straight_legs_ = true;
    f32 max_foot_fall_ = 0;
};

// ---------------------------------------------------------------------------
// StorageManipulator — moves a bone as its army's mass or energy storage
// fills (CreateStorageManip: storage buildings' tanks, pods and lifts)
// ---------------------------------------------------------------------------
class StorageManipulator : public Manipulator {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    /// `empty` and `full`: the bone's offset, in its own frame, at empty and
    /// at full storage. It starts at `empty`.
    StorageManipulator(SimState* sim, bool mass, const Vector3& empty, const Vector3& full)
        : Manipulator(Kind::Storage), sim_(sim), mass_(mass), empty_(empty), full_(full),
          current_(empty) {}

    /// A tenth of the way toward the offset for the army's stored fraction,
    /// each tick, as Moho's CStorageManipulator eases it; held while the
    /// unit is being built.
    void tick(f32 dt) override;
    bool is_at_goal() const override { return true; }
    void apply_pose(PoseLocals& pose) override { pose.slide(bone_index_, current_); }

    const Vector3& current() const { return current_; }

private:
    SimState* sim_;
    bool mass_;
    Vector3 empty_;
    Vector3 full_;
    Vector3 current_;
};

// ---------------------------------------------------------------------------
// BoneEntityManipulator — holds a unit's bone on another entity's bone
// ---------------------------------------------------------------------------
class BoneEntityManipulator : public Manipulator {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    BoneEntityManipulator(SimState* sim, EntityId target_id, i32 target_bone)
        : Manipulator(Kind::BoneEntity), sim_(sim), target_id_(target_id),
          target_bone_(target_bone) {}

    void tick(f32 /*dt*/) override {}
    bool is_at_goal() const override { return true; }
    /// With the target gone the bone is parked below the map, as Moho's is.
    void apply_pose(PoseLocals& pose) override;

private:
    SimState* sim_;
    EntityId target_id_{};
    i32 target_bone_;
};

// ---------------------------------------------------------------------------
// ThrustManipulator — turns an engine bone toward its unit's thrust
// (CreateThrustController: UEF transports' engines; faf-re CThrustManipulator)
// ---------------------------------------------------------------------------
class ThrustManipulator : public Manipulator {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    ThrustManipulator() : Manipulator(Kind::Thrust) {}

    /// `rest`: the bone's forward (+Z) in its bind pose, relative to its parent.
    void set_rest(const Vector3& rest);
    void set_thrusting_param(const Vector3& cap_min, const Vector3& cap_max, f32 turn_force_mult,
                             f32 turn_speed);

    /// The force the unit flies by: its mass times its change of velocity
    /// against gravity.
    void tick(f32 dt) override;
    bool is_at_goal() const override { return true; }
    void apply_pose(PoseLocals& pose) override;

private:
    Quaternion turn_toward(const Vector3& local_force);

    Vector3 cap_min_{-100.0f, -100.0f, -100.0f};
    Vector3 cap_max_{100.0f, 100.0f, 100.0f};
    f32 turn_force_mult_ = 1.0f;
    f32 turn_speed_ = 0.3f;
    Vector3 rest_{0, 0, 1};
    Quaternion orientation_{};
    Vector3 force_{};
    Vector3 last_velocity_{};
    bool has_last_velocity_ = false;
};

} // namespace osc::sim
