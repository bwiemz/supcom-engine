#pragma once

#include "sim/entity.hpp"

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

struct lua_State;

namespace osc::map { class Terrain; }

namespace osc::sim {

class EntityRegistry;
class LineColliderGrid;
struct ReconBlip;
class SimRandom;
class SimState;
struct ProjectilePhysicsTemplate;

/// Snapshot of every projectile field read by a ballistic step + collision sweep,
/// compared bit-for-bit at commit to catch any direct Lua field mutation.
struct ProjectileFlightInputs {
    Vector3 from;
    Quaternion facing;
    Vector3 velocity;
    Vector3 angular_velocity;
    f32 acceleration = 0.0f;
    f32 ballistic_accel = 0.0f;
    f32 max_speed = 0.0f;
    f32 turn_rate = 0.0f;
    f32 detonate_above_height = 0.0f;
    f32 detonate_below_height = 0.0f;
    f32 detonate_above_override = -1.0f;
    f32 detonate_below_override = -1.0f;
    Vector3 target_position;
    Vector3 zig_zag_offset;
    f32 max_zig_zag = 0.0f;
    f32 zig_zag_freq = 0.0f;
    i32 target_point = -1;
    u32 zig_zag_next_tick = 0;
    EntityId launcher_id{};
    EntityId target_entity_id{};
    EntityId target_blip{};
    i32 army = -1;
    u16 flags = 0;

    bool exact_equals(const ProjectileFlightInputs& o) const;
};

struct ProjectileLineHit {
    f32 distance = 0.0f;
    EntityId id{};
    Vector3 at;

    friend bool operator<(const ProjectileLineHit& a, const ProjectileLineHit& b) {
        return a.distance < b.distance || (a.distance == b.distance && a.id < b.id);
    }
};

/// Where a step meets the ground: how far along it, and what part of it that is.
struct GroundHit {
    Vector3 at;
    f32 distance = 0;
    f32 interpolation = 0;
};

/// Result of a pure read-only parallel flight + collision sweep for a ballistic or
/// tracking, unattached projectile (consumed serially in EntityId/walk order).
struct ProjectileSpeculativeStep {
    static constexpr size_t kMaxInlineHits = 4;

    ProjectileFlightInputs inputs;
    u64 snapshot_epoch = 0;
    u32 assumed_enemy_mask = 0;
    bool checked_enemy_mask = false;
    bool valid = false;

    Vector3 next_velocity;
    Vector3 next_pos;
    Quaternion next_facing;
    Vector3 next_angular_velocity;
    Vector3 next_target_position;
    bool next_has_target_position = false;
    bool has_spec_target_entity = false;
    Vector3 spec_target_pos;
    bool spec_has_target_vel = false;
    Vector3 spec_target_vel;

    std::optional<GroundHit> ground;
    bool has_water_crossing = false;

    Vector3 sweep_min;
    Vector3 sweep_max;
    f32 moved = 0.0f;
    std::array<ProjectileLineHit, kMaxInlineHits> hits{};
    u8 hit_count = 0;
    bool hits_overflowed = false;

    bool has_detonate_burst = false;
    Vector3 detonate_at;
    f32 detonate_interpolation = 0.0f;
};

/// What a projectile's blueprint says of it as a target (M206b), shared by
/// every projectile of the blueprint.
struct ProjectileBlueprintInfo {
    /// Its Categories, and ALLPROJECTILES.
    std::unordered_set<std::string> categories;
    /// DesiredShooterCap: a weapon picking a projectile to shoot down passes
    /// over one with this many units shooting at it (Moho's TrackToTarget).
    /// REntityBlueprint's default is 3 (retail's /synclog beat 0).
    u32 desired_shooter_cap = 3;
    bool camera_follows = false;
    f32 camera_follow_timeout = 1.0f;
};

class Projectile : public Entity {
public:
    bool is_projectile() const override { return true; }

    /// What category tests see (EntityCategoryContains, weapons'
    /// restrictions): its blueprint's categories and ALLPROJECTILES.
    const std::unordered_set<std::string>& categories() const;
    /// Its blueprint's DesiredShooterCap (REntityBlueprint's default, with none read).
    u32 desired_shooter_cap() const {
        return info_ ? info_->desired_shooter_cap : ProjectileBlueprintInfo{}.desired_shooter_cap;
    }
    void set_blueprint_info(std::shared_ptr<const ProjectileBlueprintInfo> info) {
        info_ = std::move(info);
    }
    /// Its layer, for weapons' layer caps: Water below the surface, Air above.
    const char* layer() const { return in_water ? "Water" : "Air"; }
    /// The units shooting at it, in id order (Moho's Entity::mShooters): a unit is listed when
    /// one of its weapons takes it as its target, and comes off when one of its weapons that
    /// had it changes target, though another may still hold it (UnitWeapon::SetTarget's
    /// AddShooter and RemoveShooter). A unit dead or gone still appears until a count prunes it.
    std::vector<EntityId> shooters;
    void add_shooter(EntityId unit) {
        const auto at = std::lower_bound(shooters.begin(), shooters.end(), unit);
        if (at == shooters.end() || *at != unit) shooters.insert(at, unit);
    }
    void remove_shooter(EntityId unit) {
        const auto at = std::lower_bound(shooters.begin(), shooters.end(), unit);
        if (at != shooters.end() && *at == unit) shooters.erase(at);
    }

    /// Moho's gravity, in world units per second squared.
    static constexpr f32 GRAVITY = 4.9f;
    /// Moho's RProjectileBlueprintPhysics::Lifetime default, in seconds.
    static constexpr f32 DEFAULT_LIFETIME = 15.0f;

    Vector3 velocity;
    /// Moho's CAiTarget::GetEntity.
    EntityId target_entity_id{};
    /// Moho's CAiTarget on a recon blip.
    EntityId target_blip{};
    /// Which of its target unit's target points it homes on (its weapon's
    /// aim spot; -1: the unit's centre).
    i32 target_point = -1;
    Vector3 target_position;
    /// target_position is somewhere it was sent (a weapon's aim, a ground
    /// target, where its target was): a tracking shot flies there.
    bool has_target_position = false;
    EntityId launcher_id{};
    /// ReTargetOnMiss: the launcher's weapon that hears where it lands, and
    /// the target unit it was fired at (Moho binds its impact broadcaster to
    /// the weapon's acquire task when the weapon has a target entity); -1 for
    /// none.
    i32 impact_listener_weapon = -1;
    EntityId impact_listener_target{};
    f32 damage_amount = 0;
    f32 damage_radius = 0;
    std::string damage_type = "Normal";
    /// Fired by a weapon with no script, which passes its OnImpact no DamageData: the engine deals
    /// its damage.
    bool engine_damage = false;
    /// Moho's mLifetimeEnd: it fuzes after its step on this tick.
    u32 lifetime_end = static_cast<u32>(DEFAULT_LIFETIME * 10.0f);
    void set_lifetime(f32 seconds, u32 now);

    // Physics (set by Lua via SetMaxSpeed/SetAcceleration/etc.)
    f32 max_speed = 0;           // 0 = unlimited
    f32 acceleration = 0;        // linear accel per second
    f32 ballistic_accel = 0;     // vertical gravity (negative = down)
    f32 turn_rate = 0;           // degrees/sec: how fast it turns its facing
    bool tracking = false;       // TrackTarget(true/false)
    /// Moho's CAiTarget::HasTarget.
    bool has_live_target(const EntityRegistry& registry) const;
    /// Moho's CAiTarget::GetTargetPosGun.
    Vector3 target_pos_gun(const EntityRegistry& registry) const;
    bool lead_target = true;     // Physics.LeadTarget: it aims where its target will be
    f32 max_zig_zag = 0;         // Physics.MaxZigZag, ChangeMaxZigZag
    f32 zig_zag_freq = 0;        // Physics.ZigZagFrequency (seconds), ChangeZigZagFrequency
    /// Its zig-zag offset and the tick it is next drawn (Moho's
    /// mZigZagRandomOffset, mZigZagNextTick).
    Vector3 zig_zag_offset;
    u32 zig_zag_next_tick = 0;
    /// Its target gone, it still steers once at where it last was (Moho's
    /// mKeepLastAimLatch: set at launch at something neither in the air nor
    /// under the water).
    bool keep_last_aim = false;
    /// Its burst band (Moho's): its blueprint's DetonateAboveHeight and DetonateBelowHeight,
    /// in place of which ChangeDetonateAboveHeight and ChangeDetonateBelowHeight set heights
    /// (negative, as they start: the blueprint's).
    f32 detonate_above_height = 0;
    f32 detonate_below_height = 0;
    f32 detonate_above_override = -1.0f;
    f32 detonate_below_override = -1.0f;
    bool destroy_on_water = false;   // SetDestroyOnWater
    bool stay_upright = false;       // SetStayUpright
    bool velocity_align = false;     // SetVelocityAlign
    Vector3 angular_velocity;        // SetLocalAngularVelocity
    Vector3 scale_velocity;          // SetScaleVelocity: scale (x UniformScale) change per second
    bool collide_surface = true;     // SetCollideSurface: the terrain and water
    bool collide_entity = true;      // SetCollideEntity: units, props, shields
    /// Its weapon's IgnoresAlly; true for a projectile a script made (Moho's PROJ_Create
    /// argument, which faf-re calls mIsChildProjectile). It goes through what is in the air
    /// and isn't its army's enemy, unless that is its target (CheckCollision).
    bool ignores_ally = true;
    bool stay_underwater = false;    // StayUnderwater
    /// Moho's mImpactInterpolation (negative: none), mCollidedEntity and mImpactType.
    f32 impact_interpolation = -1.0f;
    EntityId impact_entity_id{};
    std::string impact_kind;
    bool impact_waiting() const { return impact_interpolation >= 0.0f; }
    /// Moho's mCurImpactValue and mPendingVelocityScale.
    f32 velocity_scale = 1.0f;
    f32 pending_velocity_scale = 1.0f;
    /// Moho's Entity::GetVelocity, per tick.
    Vector3 frame_velocity() const;
    void advance_coords() override;
    bool needs_coord_advance() const override;
    void reset_velocity_scale() override { set_pending_velocity_scale(1.0f); }
    Vector3 launch_position;
    Quaternion launch_orientation;
    u32 launch_tick = 0;
    /// Below the water's surface: crossing it raises OnEnterWater/OnExitWater.
    bool in_water = false;
    /// Terrain bounces (Moho's mBounceLimit, mGroundTick, mBounceVelocityDamping): its blueprint's
    /// MinBounceCount to MaxBounceCount, picked as it is made, of its ground hits send it back up
    /// instead of ending it, its velocity damped by BounceVelDamp each time. Every ground hit
    /// counts. A nuke's shockwave effects bounce.
    i32 bounce_limit = 0;
    i32 ground_hits = 0;
    f32 bounce_damping = 0.5f;
    /// A bounce its last step found: the velocity it leaves with as its next step starts (Moho's
    /// mDirectAwayFromGround, mGroundDirection).
    bool bounce_pending = false;
    Vector3 bounce_velocity;

    /// Whether this projectile is eligible for a read-only parallel flight + collision prepass.
    /// Excludes tracking ticks that would draw zig-zag RNG (serial preserves exact RNG order).
    bool can_speculate_step(u32 tick) const {
        if (destroyed() || impact_waiting() || bounce_pending || parent_entity_id()) return false;
        if (tracking && max_zig_zag > 0.0f && zig_zag_freq > 0.0f && zig_zag_next_tick <= tick) {
            return false;
        }
        return true;
    }
    bool can_speculate_ballistic() const {
        return !destroyed() && !impact_waiting() && !tracking && !bounce_pending &&
               !parent_entity_id();
    }

    /// Pure read-only ballistic/tracking flight + terrain/entity sweep + detonate-band prepass
    /// suitable for worker-thread execution before serial commit.
    bool speculate_step(f64 dt, u32 tick, const EntityRegistry& registry, const SimState* sim,
                        const map::Terrain* terrain, const LineColliderGrid* line_grid,
                        u64 snapshot_epoch, ProjectileSpeculativeStep& out) const;

    /// Its step, `tick` the sim's (Moho's MotionTick): the impact its last
    /// step found, else its move and the collision check.
    void update(f64 dt, EntityRegistry& registry, lua_State* L,
                const map::Terrain* terrain = nullptr, u32 tick = 0,
                const LineColliderGrid* line_grid = nullptr,
                const ProjectileSpeculativeStep* spec = nullptr, u64 cur_proj_epoch = 0,
                bool spec_delta_verified = false);

    /// At launch: whether it steers on at its last aim once its target is
    /// gone (keep_last_aim), from its target's layer.
    void arm_lost_target_aim(const EntityRegistry& registry);

    /// self:OnLayerChange(its layer, `was`), as Moho's SetCurrentLayer; false once it is gone.
    bool tell_layer_change(lua_State* L, EntityRegistry& registry, const char* was);

    /// What its blueprint's Physics leaves to whoever creates it.
    struct BlueprintPhysics {
        std::optional<bool> use_gravity; ///< Moho's default is to fall
        f32 lifetime = DEFAULT_LIFETIME;
        /// Physics.RealisticOrdinance: a bomb, which leaves with its
        /// launcher's speed, aimed at the target (Moho's Projectile).
        bool realistic_ordinance = false;
        /// Physics.InitialSpeed, spread by InitialSpeedRange with `rng`.
        f32 initial_speed = 0.0f;
        /// Its blueprint has a Physics table (Moho's InitialSpeed is 1 without one).
        bool has_physics = false;
        /// What a bomb's launch velocity gains across (x, z).
        Vector3 launch_jitter;
    };
    /// Take its blueprint's Physics: speed, acceleration, tracking, where it
    /// ends of itself, what it collides with. With `rng`, its spin and its
    /// TurnRate, MaxSpeed, Acceleration, Lifetime and InitialSpeed spreads are
    /// drawn as Moho's Projectile draws them.
    BlueprintPhysics apply_blueprint_physics(lua_State* L, SimRandom* rng = nullptr);

    /// Apply a pre-parsed `ProjectilePhysicsTemplate` and replay the exact
    /// Moho `SimRandom` draw sequence, preserving existing member values for
    /// any blueprint field absent from `tmpl.present`.
    BlueprintPhysics apply_physics_template(const ProjectilePhysicsTemplate& tmpl,
                                            SimRandom* rng = nullptr);

    /// What retail's Projectile.OnImpact calls the thing hit: 'Unit',
    /// 'UnitAir', 'UnitUnderwater', 'Prop', 'Shield', 'Projectile',
    /// 'ProjectileUnderwater', or, reaching the ground, 'Terrain', 'Water' or
    /// 'Underwater'.
    const char* impact_type(const Entity* target, const map::Terrain* terrain) const;

private:
    /// `type` overrides what impact_type() would call it ('Air' for a
    /// detonation in flight).
    void on_impact(lua_State* L, Entity* target, EntityRegistry& registry,
                   const map::Terrain* terrain, const char* type = nullptr);
    /// self:method(first, second) on its script, if it has one, each argument a string or left
    /// out. False once the projectile is gone (the script may destroy it).
    bool call_script(lua_State* L, EntityRegistry& registry, const char* method,
                     const char* first = nullptr, const char* second = nullptr);
    /// Moho's UpdateTracking: turn `facing` toward its aim (led, zig-zagged,
    /// kept under the water), at most its turn rate. False once the
    /// projectile is gone (OnLostTarget may destroy it).
    bool steer(Quaternion& facing, EntityRegistry& registry, lua_State* L,
               const map::Terrain* terrain, u32 tick);
    const ReconBlip* held_blip(const EntityRegistry& registry) const;
    bool aims_at_unitless_blip(const EntityRegistry& registry) const;
    Vector3 lead_velocity(const EntityRegistry& registry) const;
    Vector3 led(const Vector3& aim, const Vector3& from, const Vector3& v) const;
    /// The engine's own damage, for projectiles no weapon passed DamageData to
    /// (the engine-fired silo and OverCharge shots).
    void deal_engine_damage(lua_State* L, Entity* target, EntityRegistry& registry);
    /// What this tick's path met: where, how far along it, what, and the impact's type (none:
    /// the hit's own).
    struct PathImpact {
        Vector3 at;
        f32 interpolation = 0;
        const Entity* hit = nullptr;
        const char* type = nullptr;
    };
    ProjectileFlightInputs capture_flight_inputs() const;

    /// This tick's path, `from` to where it is now, against what it can hit (Moho's
    /// CheckCollision): the impact it records (its scripts may have destroyed it).
    std::optional<PathImpact> collide(const Vector3& from, EntityRegistry& registry, lua_State* L,
                                      const map::Terrain* terrain,
                                      const LineColliderGrid* line_grid = nullptr);
    /// Whether its target is a projectile with no collision shape, which CheckCollision tests
    /// its path against alone.
    bool aims_at_shapeless_projectile(const EntityRegistry& registry) const;
    std::optional<PathImpact> meet_shapeless_target(Entity& target, const Vector3& from,
                                                    EntityRegistry& registry, lua_State* L);
    /// CheckCollision's step under 0.01: what reaches within 1 of `from`, the first in gather
    /// order whose script lets it meet.
    std::optional<PathImpact> short_step_hit(const Vector3& from, EntityRegistry& registry,
                                             lua_State* L);
    /// Moho's detonate band, CheckCollision's last test: an 'Air' burst where this tick's path
    /// crosses its height above the ground.
    std::optional<PathImpact> detonate_band(const Vector3& from, const Vector3& to,
                                            const map::Terrain* terrain) const;
    std::optional<PathImpact> detonate_band(const Vector3& from,
                                            const map::Terrain* terrain) const {
        return detonate_band(from, pending_position(), terrain);
    }
    /// `impact` with the band's place and type in place of its own, what it struck kept.
    std::optional<PathImpact> with_detonate_band(const Vector3& from, const map::Terrain* terrain,
                                                 const std::optional<PathImpact>& impact) const;
    void record_impact(const Vector3& at, f32 interpolation, const Entity* hit, const char* type,
                       const map::Terrain* terrain);
    void set_pending_velocity_scale(f32 scale);
    /// Whether its script and `other`'s both let them meet
    /// (OnCollisionCheck, each given the other).
    bool collision_allowed(lua_State* L, EntityRegistry& registry, Entity& other);

    std::shared_ptr<const ProjectileBlueprintInfo> info_;
};

/// Parsed snapshot of a projectile blueprint's `Physics` table so post-beat-1
/// spawns avoid ~30 Lua table lookups per projectile while preserving exact
/// absent-field defaults and `SimRandom` draw order.
struct ProjectilePhysicsTemplate {
    enum Present : u32 {
        kVelocityAlign = 1u << 0,
        kStayUpright = 1u << 1,
        kAcceleration = 1u << 2,
        kMaxSpeed = 1u << 3,
        kTrackTarget = 1u << 4,
        kTurnRate = 1u << 5,
        kLeadTarget = 1u << 6,
        kMaxZigZag = 1u << 7,
        kZigZagFrequency = 1u << 8,
        kStayUnderwater = 1u << 9,
        kDestroyOnWater = 1u << 10,
        kDetonateAboveHeight = 1u << 11,
        kDetonateBelowHeight = 1u << 12,
        kCollideSurface = 1u << 13,
        kCollideEntity = 1u << 14,
        kUseGravity = 1u << 15,
        kLifetime = 1u << 16,
        kInitialSpeed = 1u << 17,
        kBounceVelDamp = 1u << 18,
    };

    bool found_blueprint = false;
    bool has_physics = false;
    u32 present = 0;

    bool velocity_align = true;
    bool stay_upright = false;
    bool tracking = false;
    bool lead_target = true;
    bool stay_underwater = false;
    bool destroy_on_water = false;
    bool collide_surface = true;
    bool collide_entity = true;
    bool use_gravity = false;
    bool realistic_ordinance = false;

    f32 acceleration = 0.0f;
    f32 max_speed = 0.0f;
    f32 turn_rate = 0.0f;
    f32 max_zig_zag = 0.0f;
    f32 zig_zag_freq = 0.0f;
    f32 detonate_above_height = 0.0f;
    f32 detonate_below_height = 0.0f;
    f32 lifetime = Projectile::DEFAULT_LIFETIME;
    f32 initial_speed = 1.0f;
    f32 spin = 0.0f;
    f32 spin_range = 0.0f;
    f32 turn_rate_range = 0.0f;
    f32 max_speed_range = 0.0f;
    f32 acceleration_range = 0.0f;
    f32 lifetime_range = 0.0f;
    f32 initial_speed_range = 0.0f;
    f32 min_bounces = 0.0f;
    f32 max_bounces = 0.0f;
    f32 bounce_damping = 0.5f;
};

/// Parse `blueprint_id`'s `Physics` table directly from Lua without consulting
/// or updating the post-beat-1 physics template cache.
ProjectilePhysicsTemplate parse_projectile_physics_template(lua_State* L,
                                                            std::string_view blueprint_id);

/// Clear the transient post-beat-1 `ProjectilePhysicsTemplate` cache.
void clear_projectile_physics_cache();

} // namespace osc::sim
