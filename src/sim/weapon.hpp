#pragma once

#include "core/interned_string.hpp"
#include "core/types.hpp"
#include "sim/category_expr.hpp"
#include "sim/entity.hpp" // Vector3
#include "sim/pose.hpp"

#include <array>
#include <atomic>
#include <optional>
#include <string>
#include <vector>

struct lua_State;

namespace osc::map {
class Terrain;
}

namespace osc::sim {

class AimManipulator;
class EntityRegistry;
class Projectile;
struct ReconBlip;
class SimRandom;
class SimState;
class Unit;

struct LiveWeaponTrack {
    LiveWeaponTrack();
    LiveWeaponTrack(const LiveWeaponTrack&);
    LiveWeaponTrack(LiveWeaponTrack&&) noexcept;
    LiveWeaponTrack& operator=(const LiveWeaponTrack&) = default;
    LiveWeaponTrack& operator=(LiveWeaponTrack&&) noexcept = default;
    ~LiveWeaponTrack();
};

struct EnemyPick {
    Entity* unit = nullptr;
    const ReconBlip* blip = nullptr;
    explicit operator bool() const { return unit || blip; }
    EntityId key() const;
};

class Weapon : private LiveWeaponTrack {
public:
    /// Whether `ptr` points to a currently alive C++ Weapon instance.
    static bool is_live_instance(const void* ptr);

    // What a weapon's tick reads first, most of it in one cache line; its blueprint's data after.
    EntityId target_entity_id{}; // 0 = no target
    /// The target its unit was last listed a shooter of for it (see sync_shooter).
    EntityId shooter_of{};
    EntityId aim_spot_target{};
    /// The recon blip it targets, target_entity_id being the blip's unit (Moho's CAiTarget on a
    /// blip); 0 for a unit targeted as itself.
    EntityId target_blip{};
    u32 fire_clock = 0;         // ticks until the fire clock is ready again
    u32 target_check_clock = 0; // ticks until the next target scan
    int lua_table_ref = -2;     // LUA_NOREF = Lua ref to weapon Lua table
    i32 weapon_index = 0;       // 0-based index within unit
    bool enabled = true;
    /// ManualFire: fires only at what its unit's launch order names.
    bool manual_fire = false;
    /// A point on the ground it is aimed at instead of a unit (SetTargetGround,
    /// a launch order). Only valid while target_entity_id is 0.
    bool has_ground_target = false;
    /// Moho's entity target with no entity: the target of the ReTargetOnMiss
    /// probe, or a target that is gone, held until the weapon next looks. It
    /// has nothing to aim or fire at, but its script wasn't told it lost its
    /// target (see report_target_change).
    bool target_held = false;
    bool script_class = false; // the Lua object is an instance of a weapon class
    /// SlavedToBody: the unit's hull turns to bring this weapon's target
    /// into its reach (Moho's CalcMoveCommon); it may hold a target outside
    /// its heading arc on a mobile unit, and fires once it is in it.
    bool slaved_to_body = false;
    /// IgnoreIfDisabled: switched off, it can attack nothing (Moho's CanAttackTarget)
    bool ignore_if_disabled = false;
    bool cannot_attack_ground = false; // CannotAttackGround
    /// The ground target is its unit's ground attack order's (Moho's
    /// attacker's desired target): it goes when that order does. One its
    /// script set stays until the script changes it.
    bool ground_from_order = false;
    bool fire_on_death = false;

private:
    mutable u8 cached_aim_count_ = 0;
    mutable bool cached_aim_overflow_ = false;

public:
    Vector3 ground_target;
    std::vector<std::pair<EntityId, i32>> blacklist;

private:
    mutable std::array<AimManipulator*, 2> cached_aims_{};
    mutable u32 cached_aims_manip_ver_ = 0;

public:
    f32 tracking_radius = 1; // TrackingRadius: acquire out to MaxRadius * this
    i32 retarget_cooldown = 0;

    // Blueprint data (cached from Lua bp table at creation)
    InternedString label;
    f32 max_range = 0;
    f32 min_range = 0;
    f32 rate_of_fire = 1;       // shots per second
    f32 damage = 0;
    f32 damage_radius = 0;
    InternedString damage_type{"Normal"};
    f32 muzzle_velocity = 0;
    /// How long its shots live, overriding their projectile blueprint's
    /// Lifetime (FAF's notes on the engine): ProjectileLifetimeUsesMultiplier
    /// x MaxRadius / MuzzleVelocity, else ProjectileLifetime; 0 leaves it.
    f32 projectile_lifetime = 0;
    f32 projectile_lifetime_multiplier = 0;
    /// BallisticArc: High takes the high of the two arcs gravity allows at its muzzle velocity,
    /// the others the low. Whether it lobs is its projectile's to say.
    enum class Arc : u8 { None, Low, High };
    Arc ballistic_arc = Arc::None;
    bool lead_target = true;                 ///< LeadTarget: aim where a moving target will be
    f32 muzzle_velocity_reduce_distance = 0; // MuzzleVelocityReduceDistance
    /// MuzzleVelocityRandom: each shot's speed is MuzzleVelocity plus a
    /// normal draw times this (Moho's GetMuzzleVelocity).
    f32 muzzle_velocity_random = 0;
    /// UseFiringSolutionInsteadOfAimBone: its shots leave along `aiming_at`, if it has one, not
    /// its muzzle bone (a mech's arm cannon, an AA gun whose barrel can't
    /// pitch as far as it shoots).
    bool use_firing_solution = false;
    struct ProjectilePhysics {
        bool track_target = false;
        bool use_gravity = true;
        f32 max_speed = 0;
        bool straight_down = false; ///< StraightDownOrdinance: it leaves facing down
    };
    std::optional<ProjectilePhysics> projectile_physics;

    /// The launch angle above the horizontal of the arc, high or low, through a point `dist` away
    /// and `rise` above for a shot leaving at `speed`; none out of reach (Moho's
    /// AI_CalculateFiringPitch).
    std::optional<f32> firing_pitch(f32 dist, f32 rise, f32 speed) const;
    /// The speed a shot leaves at for a target `distance` away (Moho's
    /// RUnitBlueprintWeapon::GetMuzzleVelocity): MuzzleVelocity, plus a
    /// normal draw times MuzzleVelocityRandom when `rng` is given, slowed by
    /// sqrt(distance / MuzzleVelocityReduceDistance) within that distance.
    f32 muzzle_speed_at(f32 distance, SimRandom* rng) const;
    /// Where to aim at `target` from a muzzle at `muzzle` facing `muzzle_forward` before its
    /// unit's step.
    Vector3 aim_point(const Entity& target, const Unit& owner, const Vector3& muzzle,
                      const Vector3& muzzle_forward) const;
    /// The way from that muzzle to `target`, or to its ground target with none, or up the arc that
    /// falls onto it; NaN with neither or where no arc reaches (Moho's CAimManipulator::Aim).
    Vector3 aim_direction(const Unit& owner, const Entity* target, const Vector3& muzzle,
                          const Vector3& muzzle_forward) const;
    void aim(AimManipulator& controller, const Unit& owner);
    /// A Death weapon (a commander's explosion): never one a unit attacks
    /// with.
    bool dummy = false;
    /// CountedProjectile: fires missiles its unit stores and builds (M206).
    bool counted_projectile = false;
    bool nuke_weapon = false;        ///< NukeWeapon: its missiles are nukes, else tactical
    i32 max_projectile_storage = 0;  ///< MaxProjectileStorage: the silo builds up to this
    /// TargetType RULEWTT_Projectile: it shoots the other side's projectiles
    /// (missiles, torpedoes), never units (M206b).
    bool targets_projectiles = false;
    bool overcharge = false;         // OverChargeWeapon
    /// IgnoresAlly (RUnitBlueprintWeapon's default true, which no retail or FAF weapon changes):
    /// its shots and its beams go through what flies and isn't its army's enemy (Moho's
    /// Projectile::CheckCollision, UnitWeapon::GetClosestCollision).
    bool ignores_ally = true;
    /// It fires collision beams (a DefaultBeamWeapon made them for it, M206c).
    bool beam = false;
    /// MaximumBeamLength: how far its beams reach (0: its MaxRadius).
    f32 max_beam_length = 0;
    InternedString muzzle_bone_name; // from RackBones[1].MuzzleBones[1]
    /// FiringRandomness r: each shot's launch turned by a heading and a pitch
    /// each drawn N(0, r) degrees (Moho's CreateProjectile).
    f32 firing_randomness = 0;
    uint8_t fire_target_layer_caps = 0xFF; // bitmask: default = all layers
    f32 max_height_diff = 0;               // MaxHeightDiff / ChangeMaxHeightDiff (<= 0: unlimited)
    f32 firing_tolerance = 0.01f;          // FiringTolerance (degrees) / ChangeFiringTolerance
    f32 heading_arc_center = 0;            // HeadingArcCenter (degrees from the unit's facing)
    f32 heading_arc_range = 180;           // HeadingArcRange (degrees either side)
    f32 slaved_arc_range = 1.0f;           // SlavedToBodyArcRange (degrees; Moho's default 1)
    bool turreted = false;                 // Turreted
    /// Moho's UnitWeapon::mBone: its aim controller's muzzle bone, else its pitch, else its yaw
    /// bone (CreateAimController); -1 without one.
    i32 aim_bone = -1;
    InternedString projectile_bp_id;     // ChangeProjectileBlueprint
    InternedString fire_control_label;   // SetFireControl: whose OnTarget gates firing
    bool need_compute_bomb_drop = false; // NeedToComputeBombDrop
    /// AutoInitiateAttackCommand: an idle aircraft attacks what this weapon
    /// picks (Moho's CAcquireTargetTask), and a winged one's fires only at
    /// a quarter of its top speed.
    bool auto_initiate_attack_command = false;
    /// NeedPrep: handed its unit's target by an order, it hears OnGotTarget at
    /// once, so its script readies it (unpacks, opens its bay) before it takes
    /// the target (Moho's CAiAttackerImpl::SetDesiredTarget).
    bool need_prep = false;
    f32 bomb_drop_threshold = 1.5f; // BombDropThreshold (Moho's default)
    // Targeting: SetTargetingPriorities (compiled; a candidate must match
    // one, and earlier ones win), the blueprint's restrictions (empty: none)
    // and how often targets are looked for.
    CategoryList target_priorities;
    CategoryExpr restrict_disallow;        // TargetRestrictDisallow
    CategoryExpr restrict_only_allow;      // TargetRestrictOnlyAllow
    bool above_water_targets_only = false; // AboveWaterTargetsOnly
    bool below_water_targets_only = false; // BelowWaterTargetsOnly
    bool yaw_only_on_target = false;       // YawOnlyOnTarget: its aim controllers ignore the pitch
    bool aims_straight_on_disable = false; // AimsStraightOnDisable: disabled, its aim turns ahead
    bool above_water_fire_only = false;    // AboveWaterFireOnly
    bool always_recheck_target = true;     // AlwaysRecheckTarget
    bool prefers_primary_weapon_target = false; // PrefersPrimaryWeaponTarget
    bool stop_on_primary_weapon_busy = false;   // StopOnPrimaryWeaponBusy
    /// ReTargetOnMiss: its shots and beam checks report where they land
    /// (Moho's CAcquireTargetTask listens), and misses of a target that,
    /// like its unit, stands still turn it to another spot and then away
    /// (see note_impact).
    bool retarget_on_miss = false;
    u32 target_check_period = 30;          // TargetCheckInterval, in ticks
    /// TargetCheckInterval's ticks rounded up, at least 1: its aim controller's reset time
    i32 aim_reset_ticks = 30;
    /// AttackGroundTries: shots at a ground attack's point before the order
    /// goes to the back of the queue, when another follows (Moho's default 3)
    i32 attack_ground_tries = 3;
    int weapon_priorities_ref = -2;    // LUA_NOREF: SetWeaponPriorities Lua table ref
    int blueprint_ref = -2;     // LUA_NOREF = Lua registry ref to weapon bp table
    EntityId owner_entity_id{}; // back-pointer to owning unit

    /// Which of its target unit's target points it aims at (Moho's
    /// CAiTarget::targetPoint; -1: the unit's centre), and the target it
    /// was picked for: see current_aim_spot and pick_aim_spot.
    i32 aim_spot = -1;
    /// Shots since it last changed target (Moho's mShotsAtTarget): a
    /// ground attack gives way to the next order after AttackGroundTries.
    u32 shots_at_target = 0;
    /// Moho's mAimingAt: the direction the last of its controllers to run turns to, NaN for none.
    Vector3 aiming_at = kNoDirection;
    /// Where a manual weapon's last order sent it. Its script may fire after
    /// the order is gone (a launch cancelled once the silo is opening); the
    /// missile then goes there.
    std::optional<Vector3> last_order_point;
    /// Look for targets again `ticks` ticks on (at least one): Moho's acquire task given that many
    /// pending frames.
    void look_again_in(u32 ticks) { target_check_clock = ticks > 1 ? ticks - 1 : 0; }
    /// A tick its acquire task waits through without looking (Moho's CAcquireTargetTask::Execute).
    void pass_look() {
        if (target_check_clock > 0) {
            --target_check_clock;
        } else {
            target_check_clock = target_check_period > 0 ? target_check_period - 1 : 0;
        }
    }
    /// ReTargetOnMiss's state (Moho's UnitWeapon mUnknown170 and mBlacklist,
    /// its CAcquireTargetTask's mTargetCooldown): misses in a row of a
    /// target standing still, since a hit or a change of target; ticks its
    /// attack order's target is passed over; and the targets it gave up, each
    /// with the target changes it stays given up for, unless it or its unit
    /// moves first.
    i32 retarget_misses = 0;

    /// Ticks between shots: 1/RateOfFire, rounded to whole ticks as Moho
    /// does (at least one).
    u32 fire_period() const;

    /// Retail's firing cycle drives this weapon: the engine picks targets and
    /// runs the fire clock, and the weapon's script state machine gets
    /// OnGotTarget/OnLostTarget/OnFire and fires its own racks and salvos (a
    /// silo weapon's script also takes its ammunition; a beam weapon's
    /// switches its beams on; an OverCharge weapon's draws its energy).
    bool fires_through_script() const { return script_class && lua_table_ref >= 0; }

    /// The weapon script's `method(self [, arg])`, if it has one. Returns
    /// its first result's truth (true when there is no such method).
    bool call_script(lua_State* L, const char* method, const char* arg = nullptr) const;

    bool has_target() const { return target_entity_id || has_ground_target || target_blip; }
    const ReconBlip* held_blip(const EntityRegistry& registry) const;
    Vector3 target_offset(const EntityRegistry& registry) const;
    bool aims_at_blip_place(const EntityRegistry& registry) const;
    /// UnitWeapon::CanAttackTarget asks of a blip's unit.
    bool blip_unit_in_sim(const EntityRegistry& registry) const;
    /// The target point it aims at on its target now: -1 (the centre) for
    /// a target it hasn't picked one on yet.
    i32 current_aim_spot() const { return aim_spot_target == target_key() ? aim_spot : -1; }
    /// What its target is as Moho's UnitWeapon::SetTarget tells targets apart: a blip, else a
    /// unit.
    EntityId target_key() const { return target_blip ? target_blip : target_entity_id; }
    /// Pick where on its target to aim (Moho's PickNewTargetAimSpot, which
    /// SetTarget calls on every change of target): one of the target's
    /// target points at random, of those above the water for an
    /// AboveWaterTargetsOnly weapon or below it for a BelowWaterTargetsOnly
    /// one; -1, drawing nothing, with none. Draws from the sim's stream.
    void pick_aim_spot(EntityRegistry& registry, const SimState* sim);
    /// Aim at a point on the ground (dropping any unit target). A new
    /// target starts its shot count again, as Moho's SetTarget does.
    void set_target_ground(const Vector3& at) {
        if (target_entity_id || !has_ground_target || ground_target.x != at.x ||
            ground_target.y != at.y || ground_target.z != at.z) {
            shots_at_target = 0;
            retarget_misses = 0;
        }
        target_entity_id = EntityId();
        target_blip = EntityId();
        has_ground_target = true;
        ground_target = at;
        ground_from_order = false;
        target_held = false;
    }
    /// Aim at a unit (0: at nothing), or at `blip`, the unit's recon blip, dropping any ground
    /// target.
    void set_target_entity(EntityId id, EntityId blip = {}) {
        if (id != target_entity_id || blip != target_blip || has_ground_target) {
            shots_at_target = 0;
            retarget_misses = 0;
        }
        target_entity_id = id;
        target_blip = blip;
        has_ground_target = false;
        ground_from_order = false;
        target_held = false;
    }
    /// ReTargetOnMiss (Moho's CAcquireTargetTask::OnEvent): one of its shots,
    /// or a check of its beam, landed, `missed` or not (see impact_missed).
    /// Anything but a miss starts the count again. A miss while its unit and
    /// target both stand still, the target off the air, makes it aim at
    /// another spot on the target (Moho's HandleRetargetProbeOnListenerTick):
    /// - its first weapon, with an attack order's target: the sixth miss in a
    ///   row passes over that target for 30 ticks instead (its unit mobile);
    /// - otherwise, of its own target: the eleventh gives the target up for
    ///   ten target changes, its script told nothing.
    void note_impact(Unit& owner, bool missed, EntityRegistry& registry, const SimState* sim);
    /// Moho's UnitWeapon::AgeBlacklist, on a change to a new target: each
    /// given-up target counts one change, and goes once its count is out or
    /// once it is gone or has moved.
    void age_blacklist(const EntityRegistry& registry);
    bool blacklisted(EntityId id) const;
    /// Moho's UnitWeapon::CanAttackTarget for a ground target: not
    /// CannotAttackGround, and the weapon hits the layer there (Land where
    /// the terrain is above the water, Water where it is under; neither
    /// where they meet). Without a terrain, the ground is land.
    bool can_attack_ground(const Vector3& at, const map::Terrain* terrain) const;
    /// `at` is within its HeadingArcRange about HeadingArcCenter from the
    /// unit's facing (always, with a range of 180 or more).
    bool in_heading_arc(const Unit& owner, const Vector3& at) const;
    /// Moho's ESolutionStatus, in its order.
    enum class Solution : u8 { Available, InsideMinRange, NoSolution, OutsideMaxRange };
    /// Moho's UnitWeapon::TargetSolutionStatusGun for a target at `at`, `dist2` from its unit.
    Solution solution_status(const Unit& owner, const Vector3& at, f32 dist2) const;
    /// Moho's CAiAttackerImpl::FindBestEnemy: of `candidates`, the enemy within `range` of its unit
    /// it takes on first, or null. Set `may_target_checked` when the caller has already filtered
    /// `candidates` with `may_target` (e.g. via `EntityRegistry::units_in_radius_into`).
    Entity* find_best_enemy(const Unit& owner, const std::vector<Entity*>& candidates, f32 range,
                            bool use_3d, const SimState* sim, const EntityRegistry& registry,
                            bool may_target_checked = false) const;
    /// Like find_best_enemy, when `candidates` has already been filtered with
    /// `passes_enemy_filters` ahead of sorting.
    Entity* find_best_enemy_filtered(const Unit& owner, const std::vector<Entity*>& candidates,
                                     f32 range, bool use_3d, const SimState* sim,
                                     const EntityRegistry& registry) const;
    /// Moho's FindBestEnemy over Unit::mBlipsInRange.
    EnemyPick find_best_enemy_or_blip(const Unit& owner, const std::vector<Entity*>& candidates,
                                      const std::vector<const ReconBlip*>& blips, f32 range,
                                      bool use_3d, const SimState* sim,
                                      const EntityRegistry& registry) const;
    /// CanWeaponAttackEntityTarget for a recon blip.
    bool can_attack_blip(const ReconBlip& blip, const Unit& source) const;
    /// All pure per-candidate enemy filters hoisted ahead of sorting (may_target, do_not_target,
    /// blacklist, cloak/omni targetability, can_attack, passes_over). Set `ignore_blacklist` when
    /// simulating a unit whose blacklist will clear on move before update_targeting runs.
    bool passes_enemy_filters(const Unit& owner, const Unit& enemy, const SimState* sim,
                              const EntityRegistry& registry, bool ignore_blacklist = false) const;
    /// find_best_enemy's first tests of a candidate, each of it alone: alive (not dying), an
    /// enemy of the owner's army, and known to that army. A gather asks them before its sort
    /// (EntityRegistry::units_in_radius_if): fewer to sort, and the same pick.
    static bool may_target(const Unit& owner, const Unit& enemy, const SimState* sim);

    /// Speculative per-weapon target search and fire-readiness computed on a worker
    /// thread before serial commit. Consumed in O(1) only when epochs and weapon state match.
    struct SpeculativeTarget {
        const Weapon* weapon = nullptr;
        EntityId assumed_current_target{};
        EntityId best_id{};
        u64 query_digest = 0;
        bool has_target_scan = false;
        bool is_projectile_scan = false;
        bool needs_pose_epoch = false;
        bool has_can_fire = false;
        bool can_fire_result = false;
        EntityId can_fire_target{};
    };
    struct SpeculativePlan {
        const SpeculativeTarget* entries = nullptr;
        size_t count = 0;
        const std::atomic<u64>* world_epoch = nullptr;
        u64 snapshot_world_epoch = 0;
        const u64* proj_epoch = nullptr;
        u64 snapshot_proj_epoch = 0;
        u64 snapshot_proj_shooter_epoch = 0;
        u32 snapshot_owner_epoch = 0;
        u32 snapshot_pose_epoch = 0;
        u64* legacy_mutation_epoch = nullptr;
    };
    /// Compute speculative unit-target spatial searches for all eligible weapons on `owner`
    /// (pure read-only; safe to call concurrently across distinct units once registry target_grid
    /// and captors indexes are pre-warmed). Returns number of entries written into `out`.
    static size_t speculate_unit_targets(const Unit& owner, const EntityRegistry& registry,
                                         const SimState* sim, SpeculativeTarget* out,
                                         size_t max_out);
    /// Fast digest of query-relevant Weapon config fields (catches direct Lua binding writes).
    u64 query_digest() const;
    /// Bump monotonic version after mutating `target_priorities` so `query_digest()` stays O(1).
    void note_target_priorities_changed() { ++target_priorities_version_; }
    /// Install/clear the active thread-local speculative plan during serial commit.
    static void set_speculative_plan(const SpeculativePlan* plan);
    /// Legacy fallback notification when running without SimState::target_world_epoch_.
    static void note_world_mutated();
    /// The target is within MaxRadius (it may be tracked from farther) and
    /// outside MinRadius, horizontally.
    bool in_firing_range(const Unit& owner, const Entity& target) const;
    bool in_firing_range(const Unit& owner, const Vector3& at) const;
    /// A CannotAttackGround weapon aimed at the ground (its script's
    /// SetTargetGround) holds its fire, as Moho's fire task does.
    bool ground_fire_barred() const {
        return cannot_attack_ground && has_ground_target && !target_entity_id;
    }
    /// One of the weapons an attack order is carried out with: not a death,
    /// dummy or launch-order (ManualFire) weapon.
    bool attacks_on_order() const { return !fire_on_death && !dummy && !manual_fire; }
    /// Aim at nothing now, its script told OnLostTarget at once if it had a
    /// target, a held one too (Moho's UnitWeapon::SetTarget with a cleared
    /// target).
    void drop_target(lua_State* L);
    /// Moho's UnitWeapon::SetTarget keeps its targets' shooter lists: a change of target takes
    /// its unit off the old target's list and puts it on the new one's (Projectile::shooters),
    /// neither of them when it is gone. Called when its target may have changed.
    void sync_shooter(const Unit& owner, EntityRegistry& registry);
    /// Where it is aiming: its target unit's position or its ground target.
    /// Nothing without a target, or when its target is gone.
    std::optional<Vector3> target_point(const EntityRegistry& registry) const;

    /// Moho's CanFire: a target within MaxRadius, the weapon enabled, its
    /// fire control on target (see fire_control), the unit free (not Busy),
    /// an aircraft on the Air layer, a NeedUnpack unit Immobile (unpacked),
    /// and above water if it must be, a winged bomber at its release point
    /// (bomb_ready), and a silo weapon's missile ready (HasSiloAmmo).
    /// `sim`: for the water's surface (none: a map without water).
    bool can_fire(const Unit& owner, const EntityRegistry& registry,
                  const SimState* sim = nullptr) const;

    /// A winged aircraft's bomb (NeedToComputeBombDrop): only in a run
    /// (MakingAttackRun), and only where a bomb dropped now, with the
    /// aircraft's velocity, lands on `at` -- or where a moving target will
    /// be, by its PredictAheadForBombDrop (Moho's UnitWeapon::CanFire).
    bool bomb_ready(const Unit& owner, const Vector3& at, const EntityRegistry& registry) const;
    /// A winged aircraft's AutoInitiateAttackCommand weapon fires only at a
    /// quarter of its top speed or more (Moho's UnitWeapon::CanFire).
    bool winged_speed_ok(const Unit& owner) const;

    /// Whether this weapon may shoot `target` from where `owner` stands: an
    /// enemy (by alliance, when `sim` is given), targetable, on a layer the
    /// weapon can hit, allowed by its restrictions, and in range. Range is a
    /// cylinder, as Moho's is: horizontal distance within the min and max
    /// radius, and height within MaxHeightDiff when that is set.
    /// Priorities are not checked: an attack order can pick any such unit. An attack order's
    /// target (`ordered`) may be of any army, or cloaked: Moho's CanAttackTarget asks neither.
    bool can_target(const Unit& owner, const Entity& target, const SimState* sim,
                    bool ordered = false, const Vector3& offset = {}) const;
    /// can_target, wherever the target is.
    bool can_pick(const Unit& owner, const Entity& target, const SimState* sim,
                  bool ordered = false) const;
    /// Moho's CanWeaponAttackEntityTarget (layer caps, side of the water, restrictions):
    /// SetTargetEntity's gate and, for the automatic fire step, CFireWeaponTask's. With `rng`, a
    /// target on the seabed draws for its target point, as Moho's does.
    bool can_attack(const Entity& target, const SimState* sim, SimRandom* rng = nullptr) const;
    /// Moho's UnitWeapon::CanAttackTarget(holder's target, this).
    bool can_attack_target_of(const Unit& owner, const Weapon& holder,
                              const EntityRegistry& registry, const SimState* sim) const;

    /// The aim controller whose OnTarget gates this weapon's fire: the one
    /// SetFireControl named, else the first created for it; null when the
    /// weapon has none (it then fires without aiming).
    const AimManipulator* fire_control(const Unit& owner) const;

    /// Moho's attacker stage: CFireWeaponTask, then CAcquireTargetTask.
    void update(Unit& owner, EntityRegistry& registry, lua_State* L,
                const SimState* sim = nullptr);
    /// A ManualFire weapon's tick, after its unit's orders: an OverCharge takes its order's target
    /// and fires; any other only aims at the target it has (its launch order fires it).
    void fire_at_order(Unit& owner, EntityRegistry& registry, lua_State* L, const SimState* sim);
    /// A launch order's shot: Moho's UnitWeapon::SetTarget, at `ground` or else at the entity
    /// (0 or gone: at nothing), then UnitWeapon::Fire.
    void fire_launch(Unit& owner, EntityId target_id, EntityId blip,
                     const std::optional<Vector3>& ground, EntityRegistry& registry, lua_State* L,
                     const SimState* sim);

    /// Fire the weapon at current target. Returns true if fired.
    /// Fire one projectile from `spawn_pos` at `target` (when null: at its
    /// ground target, where a manual weapon's last order sent it, or along
    /// the owner's facing): the weapon's muzzle
    /// velocity and spread, the projectile blueprint's physics, the weapon's
    /// damage. It leaves as `muzzle` (its muzzle bone's world rotation, when
    /// known) is turned; a silo weapon's missile steers itself. It is registered
    /// and given its script object (OnCreate runs), and a launch order the
    /// weapon serves is marked fired. Returns it.
    Projectile* launch(Unit& owner, const Vector3& spawn_pos, const Entity* target,
                       EntityRegistry& registry, lua_State* L, bool in_water,
                       std::optional<Quaternion> muzzle = std::nullopt);
    bool try_fire(Unit& owner, EntityRegistry& registry, lua_State* L,
                  const SimState* sim = nullptr);

    /// What it was aiming at: the script hears when that changes.
    struct TargetMark {
        EntityId entity{};
        bool ground = false;
        Vector3 point;
        bool held = false;
        EntityId blip{};
        bool operator==(const TargetMark& o) const {
            return entity == o.entity && blip == o.blip && ground == o.ground && held == o.held &&
                   (!ground ||
                    (point.x == o.point.x && point.y == o.point.y && point.z == o.point.z));
        }
    };
    TargetMark target_mark() const {
        return {target_entity_id, has_ground_target, ground_target, target_held, target_blip};
    }
    TargetMark blip_lane_mark;
    /// Moho's MaintainTargetBlip, once its target has changed (UnitWeapon::SetTarget).
    void keep_target_blip(Unit& owner, const EntityRegistry& registry, const SimState* sim);
    /// After a script's UnitWeapon::SetTarget (SetTargetEntity, SetTargetGround, ResetTarget,
    /// TransferTarget): its unit's place among the shooters, and its script's event.
    void script_target_changed(Unit& owner, EntityRegistry& registry, lua_State* L,
                               const TargetMark& previous, const SimState* sim);

private:
    void update_targeting(Unit& owner, EntityRegistry& registry, const SimState* sim);
    /// Moho's CAcquireTargetTask for a weapon that shoots projectiles (TargetType
    /// RULEWTT_Projectile), on its TargetCheckInterval: without AlwaysRecheckTarget it keeps a
    /// target it can hit now; otherwise it takes track_to_target's pick, or with none drops its
    /// target unless its unit was ordered to attack something.
    void acquire_projectile(const Unit& owner, EntityRegistry& registry, const SimState* sim);
    /// Moho's CAiAttackerImpl::TrackToTarget: nothing while its silo is empty or its unit is
    /// stunned or Busy; else the nearest enemy projectile, horizontally, that it can hit now (an
    /// Available solution: within MaxRadius, outside MinRadius, in its heading arc and height)
    /// and that has fewer units shooting at it than its DesiredShooterCap. TrackingRadius only
    /// widens the search, so it takes nothing more.
    Projectile* track_to_target(const Unit& owner, const EntityRegistry& registry,
                                const SimState* sim, bool* had_dead_shooters = nullptr) const;
    void fire_step(Unit& owner, EntityRegistry& registry, lua_State* L, const SimState* sim,
                   const Entity*& cached_target, EntityId& cached_target_id);
    void acquire_step(Unit& owner, EntityRegistry& registry, lua_State* L, const SimState* sim,
                      const Entity*& cached_target, EntityId& cached_target_id);
    void update_aim_impl(Unit& owner, const Entity* cached_target);
    /// CAiTarget::HasTarget, `target` its unit: a blip while the sim holds it (unasked without
    /// `sim`), the unit dying or not; a unit until it dies.
    bool target_alive(const Entity& target, const SimState* sim) const;
    /// Tell the script of a change from `previous` as Moho's UnitWeapon::SetTarget does:
    /// OnGotTarget for a target after none, OnLostTarget (a manual weapon's OnHaltFire first) for
    /// none after a target, nothing for one target after another. False if the script killed
    /// its unit or took the weapon's script away.
    bool report_target_change(const Unit& owner, lua_State* L, const TargetMark& previous,
                              bool halt_manual = true);
    void fire_scripted(Unit& owner, EntityRegistry& registry, lua_State* L, const SimState* sim);
    void fire_direct(Unit& owner, EntityRegistry& registry, lua_State* L, const SimState* sim);
    /// A manual weapon's target: what its unit's launch order names, if the
    /// order is for this weapon; else none.
    void take_order_target(const Unit& owner, const EntityRegistry& registry);
    /// Tell this weapon's aim controllers whether they have a target.
    void update_aim(Unit& owner, EntityRegistry& registry);
    bool lobs() const {
        return projectile_physics && !projectile_physics->track_target &&
               projectile_physics->use_gravity;
    }
    struct Lead {
        Vector3 at;
        f32 speed;
    };
    Lead lead(const Entity& target, const Vector3& from, const Vector3& muzzle_forward) const;
    /// CAiTarget::GetTargetPosGun of a blip with no unit.
    std::optional<Vector3> blip_place_point(const EntityRegistry& registry) const;
    /// Straight to `to`, or up the arc a shot leaving at `speed` falls onto it by.
    Vector3 way(const Vector3& from, const Vector3& to, f32 speed) const;
    /// Moho's GetTargetPosGun.
    Vector3 point_on(const Entity& target) const;
    /// Moho's GetVelocity of its target's entity: the blip's own when it holds one.
    Vector3 target_velocity(const Entity& target) const;
    /// Internal find_best_enemy implementation; `filters_checked` skips pure filters already
    /// hoisted into the spatial-grid predicate (`update_targeting`), and `current_key` overrides
    /// `target_key()` for read-only speculative evaluation.
    EnemyPick find_best_enemy_impl(const Unit& owner, const std::vector<Entity*>& candidates,
                                   const std::vector<const ReconBlip*>& blips, f32 range,
                                   bool use_3d, const SimState* sim, const EntityRegistry& registry,
                                   bool may_target_checked, bool filters_checked,
                                   EntityId current_key) const;
    /// Cached muzzle bone lookup (SimThread-only; guarded by owner.bone_data()).
    i32 resolve_muzzle_bone(const Unit& owner) const;

    // Transient SimThread-only caches (never mutated during parallel speculation).
    u32 target_priorities_version_ = 0;
    mutable const BoneData* cached_muzzle_bd_ = nullptr;
    mutable i32 cached_muzzle_bone_idx_ = -2;
    mutable const AimManipulator* cached_fire_control_ = nullptr;
    mutable u32 cached_fc_manip_ver_ = 0;
    mutable std::string cached_fc_label_;
};

/// Moho's UserUnit::CanAttackTarget
bool can_attack_target(const Unit& unit, const Unit& target, bool range_check);

/// Whether a shot or beam check at a target missed it, as ReTargetOnMiss
/// hears it (Moho's Projectile::Impact and CollisionBeamEntity::CheckCollision
/// with CAiTarget::ImpactDidHitEntity): `hit` is what it struck (null: the
/// ground, the water or the air), `kind` the impact type its OnImpact hears.
/// - An entity target is struck only by hitting it, or something attached to
///   it (a held one, with no entity, by anything attached to nothing).
/// - A ground target is struck only by landing on the ground, the water or in
///   the air.
/// - With neither, nothing misses.
/// What isn't struck is a miss unless it was a shield, or, for a shot
/// (`projectile`), another projectile.
bool impact_missed(const Weapon::TargetMark& target, const Entity* hit, const char* kind,
                   bool projectile);

/// Parse pipe-separated layer string ("Land|Water|Air") into bitmask.
inline uint8_t parse_layer_caps(const std::string& caps) {
    if (caps == "None" || caps.empty()) return 0x00;
    uint8_t mask = 0;
    size_t start = 0;
    while (start < caps.size()) {
        size_t end = caps.find('|', start);
        if (end == std::string::npos) end = caps.size();
        auto token = caps.substr(start, end - start);
        if (token == "Land")        mask |= 0x01;
        else if (token == "Water")  mask |= 0x02;
        else if (token == "Seabed") mask |= 0x04;
        else if (token == "Sub")    mask |= 0x08;
        else if (token == "Air")    mask |= 0x10;
        start = end + 1;
    }
    return mask;
}

/// Map a layer string ("Land", "Water", etc.) to a single-bit mask.
inline uint8_t layer_to_bit(const std::string& layer) {
    if (layer == "Land")   return 0x01;
    if (layer == "Water")  return 0x02;
    if (layer == "Seabed") return 0x04;
    if (layer == "Sub")    return 0x08;
    if (layer == "Air")    return 0x10;
    return 0x00;
}

} // namespace osc::sim
