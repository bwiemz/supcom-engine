#include "lua/unit_blueprint.hpp"

#include "blueprints/blueprint_store.hpp"
#include "blueprints/flag_enums.hpp"
#include "blueprints/footprint.hpp"
#include "lua/sim_bindings.hpp"
#include "map/terrain.hpp"
#include "sim/blueprint_categories.hpp"
#include "sim/build_placement.hpp"
#include "sim/category_expr.hpp"
#include "sim/collision.hpp"
#include "sim/occupancy.hpp"
#include "sim/sim_state.hpp"
#include "sim/transport_slots.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

extern "C" {
#include <lauxlib.h>
#include <lhost.h>
#include <lua.h>
}

namespace osc::lua {

using blueprints::BlueprintEntry;
using blueprints::BlueprintStore;

/// A projectile blueprint's Physics, as the weapon firing it aims by them:
/// TrackTarget, UseGravity, MaxSpeed and StraightDownOrdinance. None when
/// the blueprint or its Physics table is missing.
static std::optional<sim::Weapon::ProjectilePhysics> projectile_physics(lua_State* L,
                                                                        const std::string& id) {
    const int top = lua_gettop(L);
    if (!blueprints::push_blueprint(L, id)) return std::nullopt;
    lua_pushstring(L, "Physics");
    lua_rawget(L, -2);
    if (!lua_istable(L, -1)) {
        lua_settop(L, top);
        return std::nullopt;
    }
    sim::Weapon::ProjectilePhysics physics;
    lua_pushstring(L, "TrackTarget");
    lua_rawget(L, -2);
    if (lua_isboolean(L, -1)) {
        physics.track_target = lua_toboolean(L, -1) != 0;
    }
    lua_pop(L, 1);
    lua_pushstring(L, "UseGravity");
    lua_rawget(L, -2);
    if (lua_isboolean(L, -1)) {
        physics.use_gravity = lua_toboolean(L, -1) != 0;
    }
    lua_pop(L, 1);
    lua_pushstring(L, "MaxSpeed");
    lua_rawget(L, -2);
    if (lua_type(L, -1) == LUA_TNUMBER) {
        physics.max_speed = static_cast<f32>(lua_tonumber(L, -1));
    }
    lua_pop(L, 1);
    lua_pushstring(L, "StraightDownOrdinance");
    lua_rawget(L, -2);
    if (lua_isboolean(L, -1)) physics.straight_down = lua_toboolean(L, -1) != 0;
    lua_settop(L, top);
    return physics;
}

namespace {

struct CachedWeapon {
    sim::Weapon weapon;
    int bp_index = 0; // 1-based index in bp.Weapon
};

struct IntelExtra {
    const char* type = nullptr;
    f32 radius = 0.0f;
};

/// Pure blueprint-derived unit fields parsed once from a unit's Lua blueprint
/// table. Cached per frozen BlueprintEntry after beat 1 (L4) so mass factory
/// spawns avoid ~120 Lua table lookups per unit while leaving all per-unit
/// refs, spawn-position/terrain checks, and unfrozen test tables untouched.
struct ParsedUnitBlueprint {
    // Health
    std::optional<f32> max_health;

    // Drive & hover
    bool has_drive = false;
    f32 max_speed = 0.0f;
    sim::Unit::Drive drive;
    f32 blueprint_elevation = 0.0f;
    sim::Unit::HoverPhysics hover_physics;

    // Weapons (blueprint_ref acquired per unit in apply_parsed_unit_blueprint)
    std::vector<CachedWeapon> weapons;

    // Economy
    bool has_economy = false;
    std::optional<f64> storage_mass;
    std::optional<f64> storage_energy;
    std::optional<f64> production_mass;
    std::optional<f64> production_energy;
    bool natural_producer = false;
    std::optional<f64> consumption_energy;
    std::optional<f64> consumption_mass;

    // Categories
    std::vector<std::string> categories;

    // Build
    bool has_build = false;
    std::optional<f32> build_rate;
    std::optional<f32> max_build_distance;
    bool need_to_face_target_to_build = false;

    // Defense
    std::optional<f32> surface_threat;
    std::optional<f32> air_threat;
    std::optional<f32> sub_threat;
    std::optional<f32> economy_threat;
    std::optional<std::string> armor_type;
    std::optional<f32> regen_rate;

    // Shape, footprints & skirt (final values after resolve_unit_footprints)
    sim::CollisionShape default_collision_shape;
    f32 footprint_sx = 0.0f;
    f32 footprint_sz = 0.0f;
    f32 skirt_sx = 0.0f;
    f32 skirt_sz = 0.0f;
    f32 skirt_ox = 0.0f;
    f32 skirt_oz = 0.0f;
    blueprints::UnitFootprints resolved_footprints;
    bool walks_or_floats = false;

    // Transport, size, AI staging, Air.TransportHoverHeight
    bool has_bp_table = false;
    bool has_transport = false;
    std::optional<i32> transport_capacity;
    std::optional<i32> transport_class;
    bool air_class = false;
    std::optional<i32> docking_slots;
    std::optional<i32> storage_slots;
    sim::TransportLayout transport_layout;
    f32 size_y = 1.0f;
    f32 size_x = 1.0f;
    f32 size_z = 1.0f;
    f32 average_density = 0.49f;
    sim::Vector3 inertia_tensor;
    bool has_ai = false;
    sim::StagingRules staging_rules;
    std::optional<f32> guard_scan_radius;
    std::optional<f32> guard_return_radius;
    f32 attack_angle = 0.0f;
    bool need_unpack = false;
    std::optional<f32> transport_hover_height;

    // Intel
    std::optional<f32> vision_radius;
    std::optional<f32> water_vision_radius;
    std::vector<IntelExtra> intel_extras;
    u32 jammer_blips = 0;
    f32 jam_min = 0.0f;
    f32 jam_max = 0.0f;

    // LifeBar
    sim::Unit::LifeBar life_bar;

    // Motion
    bool has_motion_physics = false;
    std::optional<std::string> motion_type;
    const char* motion_layer = nullptr;
    std::optional<f32> layer_change_offset;
    std::optional<f32> layer_transition_duration;
    std::optional<std::vector<f32>> raised_platforms;
    bool stand_upright = false;
    bool sink_lower = false;

    // Naval
    bool has_naval_physics = false;
    std::optional<f32> naval_elevation;
    std::optional<f32> dive_surface_speed;
    f32 roll_damping = 0.5f;
    f32 roll_stability = 0.2f;

    // Air
    std::optional<f32> air_elevation_target;
    bool has_air_table = false;
    std::optional<f32> max_airspeed;
    std::optional<f32> turn_rate_rad;
    bool fly_in_water = false;
    f32 auto_land_time = 0.0f;
    f32 raw_start_turn_distance = 0.0f;
    std::optional<f32> accel_rate;
    sim::AirCombatRules air_combat_rules;
    std::optional<f32> attack_elevation;
    f32 ground_collision_offset = 0.0f;

    // CommandCaps / ToggleCaps / SelectionPriority
    std::vector<const char*> command_caps;
    std::vector<const char*> toggle_caps;
    std::optional<int> selection_priority;

    // Fuel
    bool has_fuel_physics = false;
    std::optional<f32> fuel_use_time;
    std::optional<f32> fuel_recharge_rate;
};

struct UnitBlueprintCache {
    u64 sim_gen = 0;
    const lua_State* main_lua = nullptr;
    const BlueprintStore* store = nullptr;
    size_t store_count = 0;
    size_t footprint_classes = 0;
    u64 frozen_write_epoch = 0;
    u32 last_beat = 0;
    std::unordered_map<const BlueprintEntry*, ParsedUnitBlueprint> blueprints;
    std::unordered_map<const BlueprintEntry*, UnitSpawnMeta> spawn_meta;

    void sync(lua_State* L, const sim::SimState& sim, const BlueprintStore& st) {
        const u64 gen = sim::SimState::sim_generation();
        const lua_State* main_L = sim.lua_state();
        const size_t cnt = st.total_count();
        const size_t fpc = st.footprint_classes().size();
        const u64 fep = lua_frozenwriteepoch(L);
        const u32 beat = sim.beat_count();
        if (sim_gen != gen || main_lua != main_L || store != &st || store_count != cnt ||
            footprint_classes != fpc || frozen_write_epoch != fep || beat < last_beat) {
            blueprints.clear();
            spawn_meta.clear();
            sim_gen = gen;
            main_lua = main_L;
            store = &st;
            store_count = cnt;
            footprint_classes = fpc;
            frozen_write_epoch = fep;
        }
        last_beat = beat;
    }
};

UnitBlueprintCache& unit_blueprint_cache() {
    static thread_local UnitBlueprintCache cache;
    return cache;
}

bool read_bp_flag(lua_State* L, int bp, const char* section, const char* key) {
    bool on = false;
    lua_pushstring(L, section);
    lua_gettable(L, bp);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, key);
        lua_gettable(L, -2);
        on = lua_type(L, -1) == LUA_TNUMBER ? lua_tonumber(L, -1) != 0 : lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return on;
}

UnitSpawnMeta parse_unit_spawn_meta(lua_State* L, int bp) {
    UnitSpawnMeta meta;
    lua_pushstring(L, "General");
    lua_gettable(L, bp);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "CapCost");
        lua_gettable(L, -2);
        if (lua_type(L, -1) == LUA_TNUMBER) {
            meta.cap_cost = static_cast<f32>(lua_tonumber(L, -1));
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);

    meta.initial_auto_mode = read_bp_flag(L, bp, "AI", "InitialAutoMode");
    meta.spawn_random_rotation = read_bp_flag(L, bp, "Display", "SpawnRandomRotation");

    lua_pushstring(L, "Physics");
    lua_rawget(L, bp);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "OccupyRects");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            const int rects = lua_gettop(L);
            for (int i = 1;; i += 4) {
                f32 v[4];
                bool whole = true;
                for (int k = 0; k < 4; ++k) {
                    lua_rawgeti(L, rects, i + k);
                    whole = whole && lua_isnumber(L, -1);
                    v[k] = static_cast<f32>(lua_tonumber(L, -1));
                    lua_pop(L, 1);
                }
                if (!whole) break;
                meta.occupy_rects.push_back({v[0], v[1], v[2], v[3]});
            }
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return meta;
}

} // namespace

/// Its health: MaxHealth, else Defense.MaxHealth.
static void parse_health(lua_State* L, int bp, ParsedUnitBlueprint& out) {
    std::optional<f64> hp;
    lua_pushstring(L, "MaxHealth");
    lua_gettable(L, bp);
    if (lua_isnumber(L, -1)) hp = lua_tonumber(L, -1);
    lua_pop(L, 1);
    if (!hp) {
        lua_pushstring(L, "Defense");
        lua_gettable(L, bp);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "MaxHealth");
            lua_gettable(L, -2);
            if (lua_isnumber(L, -1)) hp = lua_tonumber(L, -1);
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
    if (hp) out.max_health = static_cast<f32>(*hp);
}

/// Physics: its top speed, and how it drives (M203).
static void parse_drive(lua_State* L, int bp, ParsedUnitBlueprint& out) {
    lua_pushstring(L, "Physics");
    lua_gettable(L, bp);
    if (lua_istable(L, -1)) {
        out.has_drive = true;
        const int physics = lua_gettop(L);
        const auto number = [&](const char* key, f32 fallback) {
            lua_pushstring(L, key);
            lua_rawget(L, physics);
            const f32 v =
                lua_type(L, -1) == LUA_TNUMBER ? static_cast<f32>(lua_tonumber(L, -1)) : fallback;
            lua_pop(L, 1);
            return v;
        };
        const f32 max_speed = number("MaxSpeed", 0);
        out.max_speed = max_speed;
        constexpr f32 kDegToRad = 3.14159265358979f / 180.0f;
        sim::Unit::Drive drive;
        // Every retail mobile unit gives these; a unit without them
        // reaches its top speed in a second and turns 90 degrees in one.
        drive.max_accel = number("MaxAcceleration", 0);
        if (drive.max_accel <= 0) drive.max_accel = max_speed;
        drive.max_brake = number("MaxBrake", drive.max_accel);
        if (drive.max_brake <= 0) drive.max_brake = drive.max_accel;
        drive.turn_degrees = number("TurnRate", 0);
        if (drive.turn_degrees <= 0) {
            drive.turn_degrees = 90.0f;
        }
        drive.turn_rate = drive.turn_degrees * kDegToRad;
        drive.turn_radius = number("TurnRadius", 0);
        // FAF: MaxSpeedReverse defaults to MaxSpeed (every retail unit gives it).
        drive.max_speed_reverse = number("MaxSpeedReverse", max_speed);
        // Unset (negative), three times the unit's length (RUnitBlueprintPhysics;
        // SizeZ defaults to 1).
        drive.backup_distance = number("BackUpDistance", -1);
        if (drive.backup_distance < 0) {
            lua_pushstring(L, "SizeZ");
            lua_rawget(L, bp);
            const f32 size_z = lua_isnumber(L, -1) ? static_cast<f32>(lua_tonumber(L, -1)) : 1.0f;
            lua_pop(L, 1);
            drive.backup_distance = size_z * 3.0f;
        }
        drive.rotate_threshold = number("RotateOnSpotThreshold", 0.5f);
        drive.turn_facing_degrees = number("TurnFacingRate", 0);
        drive.max_steer_force = number("MaxSteerForce", 0);
        lua_pushstring(L, "RotateOnSpot");
        lua_rawget(L, physics);
        drive.rotate_on_spot = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        out.drive = drive;
        out.blueprint_elevation = number("Elevation", 0);
        out.hover_physics = {number("BankingSlope", 0), number("MaxAcceleration", 0),
                             number("WobbleFactor", 0), number("WobbleSpeed", 0)};
    }
    lua_pop(L, 1);
}

/// One of its Weapon entries, the table at stack index `we`, as its
/// `index`-th weapon (from 0).
static sim::Weapon parse_weapon(lua_State* L, int we, i32 index) {
    sim::Weapon weapon_val;
    auto* weapon = &weapon_val;
    weapon->weapon_index = index;

    lua_pushstring(L, "Label");
    lua_gettable(L, we);
    if (lua_isstring(L, -1)) weapon->label = lua_tostring(L, -1);
    lua_pop(L, 1);

    lua_pushstring(L, "MaxRadius");
    lua_gettable(L, we);
    if (lua_isnumber(L, -1)) weapon->max_range = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);

    lua_pushstring(L, "MinRadius");
    lua_gettable(L, we);
    if (lua_isnumber(L, -1)) weapon->min_range = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);

    lua_pushstring(L, "RateOfFire");
    lua_gettable(L, we);
    if (lua_isnumber(L, -1)) weapon->rate_of_fire = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);

    lua_pushstring(L, "Damage");
    lua_gettable(L, we);
    if (lua_isnumber(L, -1)) weapon->damage = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);

    lua_pushstring(L, "DamageRadius");
    lua_gettable(L, we);
    if (lua_isnumber(L, -1)) weapon->damage_radius = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);

    lua_pushstring(L, "DamageType");
    lua_gettable(L, we);
    if (lua_isstring(L, -1)) weapon->damage_type = lua_tostring(L, -1);
    lua_pop(L, 1);

    lua_pushstring(L, "MuzzleVelocity");
    lua_gettable(L, we);
    if (lua_isnumber(L, -1)) weapon->muzzle_velocity = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);

    lua_pushstring(L, "MuzzleVelocityReduceDistance");
    lua_gettable(L, we);
    if (lua_isnumber(L, -1)) {
        weapon->muzzle_velocity_reduce_distance = static_cast<f32>(lua_tonumber(L, -1));
    }
    lua_pop(L, 1);
    lua_pushstring(L, "MuzzleVelocityRandom");
    lua_gettable(L, we);
    if (lua_isnumber(L, -1)) weapon->muzzle_velocity_random = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);

    lua_pushstring(L, "BallisticArc");
    lua_gettable(L, we);
    if (lua_type(L, -1) == LUA_TSTRING) {
        const std::string arc = lua_tostring(L, -1);
        weapon->ballistic_arc = arc == "RULEUBA_LowArc"    ? sim::Weapon::Arc::Low
                                : arc == "RULEUBA_HighArc" ? sim::Weapon::Arc::High
                                                           : sim::Weapon::Arc::None;
    }
    lua_pop(L, 1);

    lua_pushstring(L, "LeadTarget");
    lua_gettable(L, we);
    if (lua_isboolean(L, -1)) {
        weapon->lead_target = lua_toboolean(L, -1) != 0;
    }
    lua_pop(L, 1);

    lua_pushstring(L, "FireOnDeath");
    lua_gettable(L, we);
    if (lua_isboolean(L, -1)) weapon->fire_on_death = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);

    lua_pushstring(L, "WeaponCategory");
    lua_gettable(L, we);
    if (lua_type(L, -1) == LUA_TSTRING && std::string_view(lua_tostring(L, -1)) == "Death")
        weapon->dummy = true;
    lua_pop(L, 1);

    // Every retail nuke launcher writes ManualFire = 1.
    lua_pushstring(L, "ManualFire");
    lua_gettable(L, we);
    weapon->manual_fire =
        lua_toboolean(L, -1) != 0 && !(lua_isnumber(L, -1) && lua_tonumber(L, -1) == 0);
    lua_pop(L, 1);

    // Silo weapons (M206).
    lua_pushstring(L, "CountedProjectile");
    lua_gettable(L, we);
    weapon->counted_projectile = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    lua_pushstring(L, "NukeWeapon");
    lua_gettable(L, we);
    weapon->nuke_weapon = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    lua_pushstring(L, "MaxProjectileStorage");
    lua_gettable(L, we);
    if (lua_isnumber(L, -1)) weapon->max_projectile_storage = static_cast<i32>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    // Missile defence (M206b).
    lua_pushstring(L, "TargetType");
    lua_gettable(L, we);
    weapon->targets_projectiles = lua_type(L, -1) == LUA_TSTRING &&
                                  std::string_view(lua_tostring(L, -1)) == "RULEWTT_Projectile";
    lua_pop(L, 1);

    lua_pushstring(L, "OverChargeWeapon");
    lua_gettable(L, we);
    weapon->overcharge = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);

    // Targeting restrictions and cadence.
    for (auto [field, expr] :
         {std::pair{"TargetRestrictDisallow", &weapon->restrict_disallow},
          std::pair{"TargetRestrictOnlyAllow", &weapon->restrict_only_allow}}) {
        lua_pushstring(L, field);
        lua_gettable(L, we);
        if (lua_type(L, -1) == LUA_TSTRING) {
            *expr = sim::parse_category_list(lua_tostring(L, -1)).shared();
        }
        lua_pop(L, 1);
    }
    for (auto [field, flag] :
         {std::pair{"AboveWaterTargetsOnly", &weapon->above_water_targets_only},
          std::pair{"BelowWaterTargetsOnly", &weapon->below_water_targets_only},
          std::pair{"IgnoreIfDisabled", &weapon->ignore_if_disabled},
          std::pair{"UseFiringSolutionInsteadOfAimBone", &weapon->use_firing_solution},
          std::pair{"AboveWaterFireOnly", &weapon->above_water_fire_only},
          std::pair{"AlwaysRecheckTarget", &weapon->always_recheck_target},
          std::pair{"PrefersPrimaryWeaponTarget", &weapon->prefers_primary_weapon_target},
          std::pair{"StopOnPrimaryWeaponBusy", &weapon->stop_on_primary_weapon_busy},
          std::pair{"ReTargetOnMiss", &weapon->retarget_on_miss},
          std::pair{"IgnoresAlly", &weapon->ignores_ally},
          std::pair{"YawOnlyOnTarget", &weapon->yaw_only_on_target},
          std::pair{"AimsStraightOnDisable", &weapon->aims_straight_on_disable},
          std::pair{"CannotAttackGround", &weapon->cannot_attack_ground},
          std::pair{"SlavedToBody", &weapon->slaved_to_body},
          std::pair{"Turreted", &weapon->turreted}}) {
        lua_pushstring(L, field);
        lua_gettable(L, we);
        if (lua_isboolean(L, -1)) {
            *flag = lua_toboolean(L, -1) != 0;
        }
        lua_pop(L, 1);
    }
    lua_pushstring(L, "TargetCheckInterval");
    lua_gettable(L, we);
    if (lua_isnumber(L, -1)) {
        const f64 ticks = std::floor(lua_tonumber(L, -1) * 10.0 + 0.5);
        weapon->target_check_period = static_cast<u32>(std::clamp(ticks, 1.0, 1.0e4));
        const auto interval = static_cast<f32>(lua_tonumber(L, -1));
        weapon->aim_reset_ticks = std::max(1, static_cast<i32>(std::ceil(interval * 10.0f)));
    }
    lua_pop(L, 1);
    lua_pushstring(L, "AttackGroundTries");
    lua_gettable(L, we);
    if (lua_isnumber(L, -1)) weapon->attack_ground_tries = static_cast<i32>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    for (auto [field, value] : {std::pair{"FiringTolerance", &weapon->firing_tolerance},
                                std::pair{"SlavedToBodyArcRange", &weapon->slaved_arc_range},
                                std::pair{"TrackingRadius", &weapon->tracking_radius},
                                std::pair{"HeadingArcCenter", &weapon->heading_arc_center},
                                std::pair{"HeadingArcRange", &weapon->heading_arc_range}}) {
        lua_pushstring(L, field);
        lua_gettable(L, we);
        if (lua_isnumber(L, -1)) *value = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }
    lua_pushstring(L, "MaxHeightDiff");
    lua_gettable(L, we);
    if (lua_isnumber(L, -1)) weapon->max_height_diff = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    for (auto [field, value] :
         {std::pair{"ProjectileLifetime", &weapon->projectile_lifetime},
          std::pair{"ProjectileLifetimeUsesMultiplier", &weapon->projectile_lifetime_multiplier}}) {
        lua_pushstring(L, field);
        lua_gettable(L, we);
        if (lua_isnumber(L, -1)) *value = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }

    // A beam weapon is known by the beams its script makes
    // (CollisionBeamEntity.__init); how far they reach:
    lua_pushstring(L, "MaximumBeamLength");
    lua_gettable(L, we);
    if (lua_isnumber(L, -1)) weapon->max_beam_length = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);

    // RackBones[1].MuzzleBones[1] → muzzle bone name (string)
    lua_pushstring(L, "RackBones");
    lua_gettable(L, we);
    if (lua_istable(L, -1)) {
        lua_rawgeti(L, -1, 1); // first rack
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "MuzzleBones");
            lua_gettable(L, -2);
            if (lua_istable(L, -1)) {
                lua_rawgeti(L, -1, 1); // first muzzle bone name
                if (lua_isstring(L, -1)) weapon->muzzle_bone_name = lua_tostring(L, -1);
                lua_pop(L, 1); // bone name
            }
            lua_pop(L, 1); // MuzzleBones
        }
        lua_pop(L, 1); // rack[1]
    }
    lua_pop(L, 1); // RackBones

    // FiringRandomness (angular scatter in radians)
    lua_pushstring(L, "FiringRandomness");
    lua_gettable(L, we);
    if (lua_isnumber(L, -1)) weapon->firing_randomness = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);

    // ProjectileId (projectile blueprint reference)
    lua_pushstring(L, "ProjectileId");
    lua_gettable(L, we);
    if (lua_type(L, -1) == LUA_TSTRING) {
        std::string pid = lua_tostring(L, -1);
        std::transform(pid.begin(), pid.end(), pid.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        weapon->projectile_bp_id = pid;
        weapon->projectile_physics = projectile_physics(L, pid);
    }
    lua_pop(L, 1);

    // RangeCategory → fire_target_layer_caps bitmask
    lua_pushstring(L, "RangeCategory");
    lua_gettable(L, we);
    if (lua_isstring(L, -1)) {
        std::string rc = lua_tostring(L, -1);
        if (rc == "UWRC_AntiAir") weapon->fire_target_layer_caps = sim::layer_to_bit("Air");
        else if (rc == "UWRC_DirectFire")
            weapon->fire_target_layer_caps = sim::layer_to_bit("Land") |
                                             sim::layer_to_bit("Water") |
                                             sim::layer_to_bit("Seabed");
        else if (rc == "UWRC_AntiNavy")
            weapon->fire_target_layer_caps =
                sim::layer_to_bit("Water") | sim::layer_to_bit("Sub") | sim::layer_to_bit("Seabed");
        else if (rc == "UWRC_Countermeasure") weapon->fire_target_layer_caps = 0xFF; // all layers
        // Default (unrecognized): 0xFF = all layers
    }
    lua_pop(L, 1);

    // NeedToComputeBombDrop (boolean — bomb weapons)
    lua_pushstring(L, "NeedToComputeBombDrop");
    lua_gettable(L, we);
    if (lua_isboolean(L, -1) && lua_toboolean(L, -1)) weapon->need_compute_bomb_drop = true;
    lua_pop(L, 1);

    // AutoInitiateAttackCommand: an idle aircraft attacks on its own
    lua_pushstring(L, "AutoInitiateAttackCommand");
    lua_gettable(L, we);
    weapon->auto_initiate_attack_command = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);

    // NeedPrep: an order's target readies it at once (OnGotTarget)
    lua_pushstring(L, "NeedPrep");
    lua_gettable(L, we);
    weapon->need_prep = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);

    // BombDropThreshold (distance threshold for overhead check)
    lua_pushstring(L, "BombDropThreshold");
    lua_gettable(L, we);
    if (lua_isnumber(L, -1)) weapon->bomb_drop_threshold = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);

    spdlog::debug("  Weapon[{}]: {} range={} dmg={} rof={} vel={}", index, weapon->label,
                  weapon->max_range, weapon->damage, weapon->rate_of_fire, weapon->muzzle_velocity);
    return weapon_val;
}

/// Its weapons, in the blueprint's order: none for a DummyWeapon entry, as
/// Moho's Unit constructor makes none (faf-re Unit.cpp).
static void parse_weapons(lua_State* L, int bp, ParsedUnitBlueprint& out) {
    lua_pushstring(L, "Weapon");
    lua_gettable(L, bp);
    if (lua_istable(L, -1)) {
        int wep_table = lua_gettop(L);
        for (int wi = 1;; wi++) {
            lua_rawgeti(L, wep_table, wi);
            if (lua_isnil(L, -1)) {
                lua_pop(L, 1);
                break;
            }
            if (!lua_istable(L, -1)) {
                lua_pop(L, 1);
                continue;
            }
            int we = lua_gettop(L);
            lua_pushstring(L, "DummyWeapon");
            lua_gettable(L, we);
            const bool dummy = lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);
            if (!dummy) {
                const auto index = static_cast<i32>(out.weapons.size());
                out.weapons.push_back({parse_weapon(L, we, index), wi});
            }
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);
}

/// Economy: its storage, production and upkeep.
static void parse_economy(lua_State* L, int bp, ParsedUnitBlueprint& out) {
    lua_pushstring(L, "Economy");
    lua_gettable(L, bp);
    if (lua_istable(L, -1)) {
        out.has_economy = true;
        lua_pushstring(L, "StorageMass");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) out.storage_mass = lua_tonumber(L, -1);
        lua_pop(L, 1);

        lua_pushstring(L, "StorageEnergy");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) out.storage_energy = lua_tonumber(L, -1);
        lua_pop(L, 1);

        lua_pushstring(L, "ProductionPerSecondMass");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) out.production_mass = lua_tonumber(L, -1);
        lua_pop(L, 1);

        lua_pushstring(L, "ProductionPerSecondEnergy");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) out.production_energy = lua_tonumber(L, -1);
        lua_pop(L, 1);

        lua_pushstring(L, "NaturalProducer");
        lua_gettable(L, -2);
        out.natural_producer = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);

        lua_pushstring(L, "MaintenanceConsumptionPerSecondEnergy");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) out.consumption_energy = lua_tonumber(L, -1);
        lua_pop(L, 1);

        lua_pushstring(L, "ConsumptionPerSecondMass");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) out.consumption_mass = lua_tonumber(L, -1);
        lua_pop(L, 1);

        out.has_build = true;
        lua_pushstring(L, "BuildRate");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) out.build_rate = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_pushstring(L, "MaxBuildDistance");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) out.max_build_distance = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_pushstring(L, "NeedToFaceTargetToBuild");
        lua_gettable(L, -2);
        out.need_to_face_target_to_build = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
}

/// Its categories.
static void parse_categories(lua_State* L, int bp, ParsedUnitBlueprint& out) {
    std::unordered_set<std::string> cats;
    sim::collect_blueprint_categories(L, bp, cats);
    out.categories.assign(cats.begin(), cats.end());
    std::sort(out.categories.begin(), out.categories.end());
}

/// Defense: its threat levels (cached for threat queries), armour and regen.
static void parse_defense(lua_State* L, int bp, ParsedUnitBlueprint& out) {
    lua_pushstring(L, "Defense");
    lua_gettable(L, bp);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "SurfaceThreatLevel");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) out.surface_threat = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        lua_pushstring(L, "AirThreatLevel");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) out.air_threat = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        lua_pushstring(L, "SubThreatLevel");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) out.sub_threat = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        lua_pushstring(L, "EconomyThreatLevel");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) out.economy_threat = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        // ArmorType (for armor damage multipliers)
        lua_pushstring(L, "ArmorType");
        lua_gettable(L, -2);
        if (lua_type(L, -1) == LUA_TSTRING) out.armor_type = lua_tostring(L, -1);
        lua_pop(L, 1);

        // RegenRate (base HP/sec regeneration)
        lua_pushstring(L, "RegenRate");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) out.regen_rate = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
}

/// Its collision box (until a script sets another), footprint and skirt.
static void parse_shape(lua_State* L, int bp, ParsedUnitBlueprint& out) {
    out.default_collision_shape = sim::blueprint_collision_shape(L, bp);

    // Footprint (pathfinding obstacles, placement, ranges).
    const auto [sx, sz] = sim::blueprint_footprint(L, bp);
    out.footprint_sx = sx;
    out.footprint_sz = sz;

    // Physics.SkirtSizeX/Z, SkirtOffsetX/Z (adjacency, build ranges). As
    // Moho's: at least the footprint, never offset outward
    // (RUnitBlueprint's physics init).
    lua_pushstring(L, "Physics");
    lua_gettable(L, bp);
    f32 ssx = 0, ssz = 0, sox = 0, soz = 0;
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "SkirtSizeX");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) ssx = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_pushstring(L, "SkirtSizeZ");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) ssz = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_pushstring(L, "SkirtOffsetX");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) sox = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_pushstring(L, "SkirtOffsetZ");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) soz = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    out.skirt_sx = std::max(ssx, sx);
    out.skirt_sz = std::max(ssz, sz);
    out.skirt_ox = std::min(sox, 0.0f);
    out.skirt_oz = std::min(soz, 0.0f);
}

/// Transport: its capacity, class and slot layout; its size and density; its
/// AI table's staging, guard and attack rules; Air.TransportHoverHeight.
/// Read raw, past the blueprint tables' metamethods.
static void parse_transport(lua_State* L, int bp, ParsedUnitBlueprint& out) {
    if (!lua_istable(L, bp)) return;
    out.has_bp_table = true;

    lua_pushstring(L, "Transport");
    lua_rawget(L, bp);
    if (lua_istable(L, -1)) {
        out.has_transport = true;
        lua_pushstring(L, "Class1Capacity");
        lua_rawget(L, -2);
        if (lua_isnumber(L, -1)) out.transport_capacity = static_cast<i32>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        lua_pushstring(L, "TransportClass");
        lua_rawget(L, -2);
        if (lua_isnumber(L, -1)) out.transport_class = static_cast<i32>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        // Only AirClass units dock at a staging platform (M206r)
        lua_pushstring(L, "AirClass");
        lua_rawget(L, -2);
        out.air_class = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        lua_pushstring(L, "DockingSlots");
        lua_rawget(L, -2);
        if (lua_isnumber(L, -1)) out.docking_slots = static_cast<i32>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        // A carrier's storage (M206q)
        lua_pushstring(L, "StorageSlots");
        lua_rawget(L, -2);
        if (lua_isnumber(L, -1)) out.storage_slots = static_cast<i32>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        // The slot layout (M206l), Moho's defaults for what is absent
        const auto field = [&](const char* name, i32& dst) {
            lua_pushstring(L, name);
            lua_rawget(L, -2);
            if (lua_isnumber(L, -1)) dst = static_cast<i32>(lua_tonumber(L, -1));
            lua_pop(L, 1);
        };
        field("ClassGenericUpTo", out.transport_layout.class_generic_up_to);
        field("Class2AttachSize", out.transport_layout.class2_attach_size);
        field("Class3AttachSize", out.transport_layout.class3_attach_size);
        field("Class4AttachSize", out.transport_layout.class4_attach_size);
        field("ClassSAttachSize", out.transport_layout.class_s_attach_size);
    }
    lua_pop(L, 1); // pop Transport (or nil)

    const auto bp_number = [&](int tbl, const char* name, f32 fallback) {
        lua_pushstring(L, name);
        lua_rawget(L, tbl);
        const f32 v = lua_isnumber(L, -1) ? static_cast<f32>(lua_tonumber(L, -1)) : fallback;
        lua_pop(L, 1);
        return v;
    };
    out.size_y = bp_number(bp, "SizeY", 1.0f);
    out.size_x = bp_number(bp, "SizeX", 1.0f);
    out.size_z = bp_number(bp, "SizeZ", 1.0f);
    out.average_density = bp_number(bp, "AverageDensity", 0.49f);
    out.inertia_tensor = {bp_number(bp, "InertiaTensorX", 0.0f),
                          bp_number(bp, "InertiaTensorY", 0.0f),
                          bp_number(bp, "InertiaTensorZ", 0.0f)};

    // A staging platform's refuelling and repair (M206r)
    lua_pushstring(L, "AI");
    lua_rawget(L, bp);
    if (lua_istable(L, -1)) {
        out.has_ai = true;
        const int ai = lua_gettop(L);
        sim::StagingRules rules;
        rules.refuel_multiplier = bp_number(ai, "RefuelingMultiplier", rules.refuel_multiplier);
        rules.repair_amount = bp_number(ai, "RefuelingRepairAmount", rules.repair_amount);
        rules.repair_energy = bp_number(ai, "RepairConsumeEnergy", rules.repair_energy);
        rules.repair_mass = bp_number(ai, "RepairConsumeMass", rules.repair_mass);
        rules.scan_radius = bp_number(ai, "StagingPlatformScanRadius", rules.scan_radius);
        out.staging_rules = rules;

        lua_pushstring(L, "GuardScanRadius");
        lua_rawget(L, ai);
        if (lua_isnumber(L, -1)) out.guard_scan_radius = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_pushstring(L, "GuardReturnRadius");
        lua_rawget(L, ai);
        if (lua_isnumber(L, -1)) out.guard_return_radius = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        out.attack_angle = bp_number(ai, "AttackAngle", 0.0f);
        lua_pushstring(L, "NeedUnpack");
        lua_rawget(L, ai);
        out.need_unpack = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    }
    lua_pop(L, 1);

    // Air.TransportHoverHeight: how low a transport hovers to load
    lua_pushstring(L, "Air");
    lua_rawget(L, bp);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "TransportHoverHeight");
        lua_rawget(L, -2);
        if (lua_isnumber(L, -1)) out.transport_hover_height = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
}

/// Intel radii from blueprint (VisionRadius, RadarRadius, etc.).
static void parse_intel(lua_State* L, int bp, ParsedUnitBlueprint& out) {
    lua_pushstring(L, "Intel");
    lua_rawget(L, bp);
    if (lua_istable(L, -1)) {
        struct IntelField {
            const char* bp_field;
            const char* intel_type;
        };
        static const IntelField fields[] = {
            {"VisionRadius", "Vision"}, {"WaterVisionRadius", "WaterVision"},
            {"RadarRadius", "Radar"},   {"SonarRadius", "Sonar"},
            {"OmniRadius", "Omni"},
        };
        for (auto& f : fields) {
            lua_pushstring(L, f.bp_field);
            lua_rawget(L, -2);
            if (lua_isnumber(L, -1)) {
                const auto r = static_cast<f32>(lua_tonumber(L, -1));
                const std::string_view type = f.intel_type;
                if (type == "Vision") out.vision_radius = std::max(r, 0.0f);
                else if (type == "WaterVision") out.water_vision_radius = std::max(r, 0.0f);
                else if (r > 0.0f) out.intel_extras.push_back({f.intel_type, r});
            }
            lua_pop(L, 1);
        }

        static const char* const flags[] = {"Cloak", "RadarStealth", "SonarStealth"};
        for (const char* f : flags) {
            lua_pushstring(L, f);
            lua_rawget(L, -2);
            if (lua_toboolean(L, -1)) out.intel_extras.push_back({f, 0.0f});
            lua_pop(L, 1);
        }
        static const IntelField field_radii[] = {
            {"CloakFieldRadius", "CloakField"},
            {"RadarStealthFieldRadius", "RadarStealthField"},
            {"SonarStealthFieldRadius", "SonarStealthField"},
        };
        for (auto& f : field_radii) {
            lua_pushstring(L, f.bp_field);
            lua_rawget(L, -2);
            if (lua_isnumber(L, -1)) {
                f32 r = static_cast<f32>(lua_tonumber(L, -1));
                if (r > 0.0f) out.intel_extras.push_back({f.intel_type, r});
            }
            lua_pop(L, 1);
        }
        static const IntelField ranges[] = {
            {"JamRadius", "Jammer"},
            {"SpoofRadius", "Spoof"},
        };
        for (auto& f : ranges) {
            lua_pushstring(L, f.bp_field);
            lua_rawget(L, -2);
            if (lua_istable(L, -1)) {
                lua_pushstring(L, "Max");
                lua_rawget(L, -2);
                if (lua_isnumber(L, -1)) {
                    f32 r = static_cast<f32>(lua_tonumber(L, -1));
                    if (r > 0.0f) out.intel_extras.push_back({f.intel_type, r});
                }
                lua_pop(L, 1);
            }
            lua_pop(L, 1);
        }
        {
            const auto number = [&](const char* key) {
                lua_pushstring(L, key);
                lua_rawget(L, -2);
                const f32 v = lua_isnumber(L, -1) ? static_cast<f32>(lua_tonumber(L, -1)) : 0.0f;
                lua_pop(L, 1);
                return v;
            };
            const f32 blips = number("JammerBlips");
            f32 jam_min = 0.0f;
            f32 jam_max = 0.0f;
            lua_pushstring(L, "JamRadius");
            lua_rawget(L, -2);
            if (lua_istable(L, -1)) {
                jam_min = number("Min");
                jam_max = number("Max");
            }
            lua_pop(L, 1);
            if (blips > 0.0f) {
                out.jammer_blips = static_cast<u32>(blips);
                out.jam_min = jam_min;
                out.jam_max = jam_max;
            }
        }
    }
    lua_pop(L, 1);
}

/// Its lifebar, as the strategic view draws it.
static void parse_life_bar(lua_State* L, int bp, ParsedUnitBlueprint& out) {
    sim::Unit::LifeBar bar;
    const auto number = [&](const char* key, f32 fallback = 0.0f) {
        lua_pushstring(L, key);
        lua_rawget(L, bp);
        const f32 v =
            lua_type(L, -1) == LUA_TNUMBER ? static_cast<f32>(lua_tonumber(L, -1)) : fallback;
        lua_pop(L, 1);
        return v;
    };
    bar.size = number("LifeBarSize", 1.0f);
    bar.height = number("LifeBarHeight");
    bar.offset = number("LifeBarOffset");
    lua_pushstring(L, "LifeBarRender");
    lua_rawget(L, bp);
    bar.render = lua_isnil(L, -1) || lua_toboolean(L, -1);
    lua_pop(L, 1);
    lua_pushstring(L, "Display");
    lua_rawget(L, bp);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "HideLifebars");
        lua_rawget(L, -2);
        bar.hide = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    out.life_bar = bar;
}

/// Physics.MotionType, and the layer it starts on (for pathfinding);
/// its layer change offset, raised platforms and ground snap.
static void parse_motion(lua_State* L, int bp, ParsedUnitBlueprint& out) {
    lua_pushstring(L, "Physics");
    lua_gettable(L, bp);
    if (lua_istable(L, -1)) {
        out.has_motion_physics = true;
        lua_pushstring(L, "MotionType");
        lua_gettable(L, -2);
        if (lua_isstring(L, -1)) {
            std::string mt = lua_tostring(L, -1);
            if (mt == "RULEUMT_Air") out.motion_layer = "Air";
            else if (mt == "RULEUMT_Water" || mt == "RULEUMT_SurfacingSub")
                out.motion_layer = "Water";
            else if (mt == "RULEUMT_Hover" || mt == "RULEUMT_Amphibious" ||
                     mt == "RULEUMT_AmphibiousFloating")
                out.motion_layer = "Land";
            out.motion_type = std::move(mt);
        }
        lua_pop(L, 1);
        lua_pushstring(L, "LayerChangeOffsetHeight");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) out.layer_change_offset = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_pushstring(L, "LayerTransitionDuration");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1))
            out.layer_transition_duration = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_pushstring(L, "RaisedPlatforms");
        lua_gettable(L, -2);
        if (lua_istable(L, -1)) {
            std::vector<f32> quads;
            const int n = luaL_getn(L, -1);
            quads.reserve(static_cast<size_t>(std::max(0, n)));
            for (int i = 1; i <= n; ++i) {
                lua_rawgeti(L, -1, i);
                quads.push_back(static_cast<f32>(lua_tonumber(L, -1)));
                lua_pop(L, 1);
            }
            out.raised_platforms = std::move(quads);
        }
        lua_pop(L, 1);
        lua_pushstring(L, "StandUpright");
        lua_gettable(L, -2);
        out.stand_upright = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        lua_pushstring(L, "SinkLower");
        lua_gettable(L, -2);
        out.sink_lower = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
}

/// Pure blueprint-derived portion of resolve_footprints.
static void parse_footprints(lua_State* L, const sim::SimState& sim, const BlueprintStore& store,
                             const std::string& unit_id, int bp, ParsedUnitBlueprint& out) {
    const auto number = [&](int t, const char* key) {
        lua_pushstring(L, key);
        lua_rawget(L, t);
        const f32 v = lua_isnumber(L, -1) ? static_cast<f32>(lua_tonumber(L, -1)) : 0.0f;
        lua_pop(L, 1);
        return v;
    };
    const auto cells = [](f32 size) {
        return static_cast<u8>(std::clamp(std::lround(size), 0L, 255L));
    };
    blueprints::Footprint own;
    own.size_x = cells(out.footprint_sx);
    own.size_z = cells(out.footprint_sz);
    lua_pushstring(L, "Footprint");
    lua_rawget(L, bp);
    if (lua_istable(L, -1)) {
        const int fp = lua_gettop(L);
        own.max_slope = number(fp, "MaxSlope");
        own.min_water_depth = number(fp, "MinWaterDepth");
        own.max_water_depth = number(fp, "MaxWaterDepth");
    }
    lua_pop(L, 1);
    blueprints::Footprint own_alt = own;
    lua_pushstring(L, "AltFootprint");
    lua_rawget(L, bp);
    if (lua_istable(L, -1)) {
        const int fp = lua_gettop(L);
        own_alt.size_x = cells(number(fp, "SizeX"));
        own_alt.size_z = cells(number(fp, "SizeZ"));
        own_alt.caps = cells(number(fp, "OccupancyCaps"));
        own_alt.flags = cells(number(fp, "Flags"));
        own_alt.max_slope = number(fp, "MaxSlope");
        own_alt.min_water_depth = number(fp, "MinWaterDepth");
        own_alt.max_water_depth = number(fp, "MaxWaterDepth");
    }
    lua_pop(L, 1);
    std::string alt_motion;
    lua_pushstring(L, "Physics");
    lua_rawget(L, bp);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "AltMotionType");
        lua_rawget(L, -2);
        if (lua_isstring(L, -1)) alt_motion = lua_tostring(L, -1);
        lua_pop(L, 1);
    }
    lua_pop(L, 1);

    const sim::PlacementRules& rules = sim::structure_rules(L, sim, unit_id);
    namespace oc = blueprints::occupancy;
    const u8 build_caps = (rules.on_land ? oc::kLand : 0) | (rules.on_seabed ? oc::kSeabed : 0) |
                          (rules.on_sub ? oc::kSub : 0) | (rules.on_water ? oc::kWater : 0);
    const std::string& motion = out.motion_type ? *out.motion_type : std::string{};
    const blueprints::UnitFootprints resolved = blueprints::resolve_unit_footprints(
        store.footprint_classes(), own, own_alt, motion, alt_motion, build_caps);
    out.resolved_footprints = resolved;
    if (resolved.main_class >= 0) {
        const auto skirt = [](f32 skirt_size, f32 old_size, u8 size) {
            return skirt_size == old_size ? f32(size) : std::max(skirt_size, f32(size));
        };
        out.skirt_sx = skirt(out.skirt_sx, out.footprint_sx, resolved.main.size_x);
        out.skirt_sz = skirt(out.skirt_sz, out.footprint_sz, resolved.main.size_z);
        out.footprint_sx = resolved.main.size_x;
        out.footprint_sz = resolved.main.size_z;
    }
    out.walks_or_floats = motion == "RULEUMT_Land" || motion == "RULEUMT_Amphibious" ||
                          motion == "RULEUMT_AmphibiousFloating" || motion == "RULEUMT_Hover" ||
                          motion == "RULEUMT_Biped";
}

/// A ship's or sub's Physics.Elevation, DiveSurfaceSpeed, RollDamping and RollStability.
static void parse_naval(lua_State* L, int bp, ParsedUnitBlueprint& out) {
    lua_pushstring(L, "Physics");
    lua_gettable(L, bp);
    if (lua_istable(L, -1)) {
        out.has_naval_physics = true;
        lua_pushstring(L, "Elevation");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) out.naval_elevation = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_pushstring(L, "DiveSurfaceSpeed");
        lua_gettable(L, -2);
        if (lua_isnumber(L, -1)) out.dive_surface_speed = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        f32 roll[2] = {0.5f, 0.2f};
        const char* roll_fields[2] = {"RollDamping", "RollStability"};
        for (int i = 0; i < 2; ++i) {
            lua_pushstring(L, roll_fields[i]);
            lua_gettable(L, -2);
            if (lua_isnumber(L, -1)) roll[i] = static_cast<f32>(lua_tonumber(L, -1));
            lua_pop(L, 1);
        }
        out.roll_damping = roll[0];
        out.roll_stability = roll[1];
    }
    lua_pop(L, 1);
}

/// An aircraft's Physics.Elevation, Air table, Physics.AttackElevation, and Fuel fields.
static void parse_air_and_fuel(lua_State* L, int bp, ParsedUnitBlueprint& out) {
    lua_pushstring(L, "Physics");
    lua_rawget(L, bp);
    if (lua_istable(L, -1)) {
        out.has_fuel_physics = true;
        lua_pushstring(L, "Elevation");
        lua_rawget(L, -2);
        if (lua_isnumber(L, -1)) out.air_elevation_target = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        lua_pushstring(L, "AttackElevation");
        lua_rawget(L, -2);
        if (lua_type(L, -1) == LUA_TNUMBER)
            out.attack_elevation = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        lua_pushstring(L, "GroundCollisionOffset");
        lua_rawget(L, -2);
        if (lua_type(L, -1) == LUA_TNUMBER) {
            out.ground_collision_offset = static_cast<f32>(lua_tonumber(L, -1));
        }
        lua_pop(L, 1);

        lua_pushstring(L, "FuelUseTime");
        lua_rawget(L, -2);
        if (lua_isnumber(L, -1)) out.fuel_use_time = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        lua_pushstring(L, "FuelRechargeRate");
        lua_rawget(L, -2);
        if (lua_isnumber(L, -1)) out.fuel_recharge_rate = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }
    lua_pop(L, 1);

    lua_pushstring(L, "Air");
    lua_rawget(L, bp);
    if (lua_istable(L, -1)) {
        out.has_air_table = true;
        const int air = lua_gettop(L);
        lua_pushstring(L, "MaxAirspeed");
        lua_rawget(L, air);
        if (lua_isnumber(L, -1)) out.max_airspeed = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        lua_pushstring(L, "TurnSpeed");
        lua_rawget(L, air);
        if (lua_isnumber(L, -1)) out.turn_rate_rad = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        lua_pushstring(L, "FlyInWater");
        lua_rawget(L, air);
        out.fly_in_water = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);

        lua_pushstring(L, "AutoLandTime");
        lua_rawget(L, air);
        out.auto_land_time = lua_isnumber(L, -1) ? static_cast<f32>(lua_tonumber(L, -1)) : 0.0f;
        lua_pop(L, 1);
        lua_pushstring(L, "StartTurnDistance");
        lua_rawget(L, air);
        out.raw_start_turn_distance =
            lua_isnumber(L, -1) ? static_cast<f32>(lua_tonumber(L, -1)) : 0.0f;
        lua_pop(L, 1);

        lua_pushstring(L, "AccelerateRate");
        lua_rawget(L, air);
        if (lua_isnumber(L, -1)) out.accel_rate = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);

        const auto number = [&](const char* key, f32 fallback) {
            lua_pushstring(L, key);
            lua_rawget(L, air);
            const f32 v =
                lua_type(L, -1) == LUA_TNUMBER ? static_cast<f32>(lua_tonumber(L, -1)) : fallback;
            lua_pop(L, 1);
            return v;
        };
        const auto flag = [&](const char* key) {
            lua_pushstring(L, key);
            lua_rawget(L, air);
            const bool v = lua_type(L, -1) == LUA_TNUMBER ? lua_tonumber(L, -1) != 0
                                                          : lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);
            return v;
        };
        sim::AirCombatRules rules;
        rules.winged = flag("Winged");
        rules.min_airspeed = number("MinAirspeed", 0.0f);
        rules.combat_turn_speed = number("CombatTurnSpeed", 1.0f);
        rules.tight_turn_multiplier = number("TightTurnMultiplier", 1.0f);
        rules.sustained_turn_threshold = number("SustainedTurnThreshold", 10.0f);
        rules.engage_distance = number("EngageDistance", 0.0f);
        rules.break_off_trigger = number("BreakOffTrigger", 0.0f);
        rules.break_off_distance = number("BreakOffDistance", 0.0f);
        rules.break_off_if_near_new_target = flag("BreakOffIfNearNewTarget");
        rules.random_break_off_distance_mult = number("RandomBreakOffDistanceMult", 1.5f);
        rules.random_min_change_combat_state_time = number("RandomMinChangeCombatStateTime", 3.0f);
        rules.random_max_change_combat_state_time = number("RandomMaxChangeCombatStateTime", 6.0f);
        rules.predict_ahead_for_bomb_drop = number("PredictAheadForBombDrop", 0.0f);
        rules.k_turn = number("KTurn", 3.0f);
        rules.k_turn_damping = number("KTurnDamping", 3.0f);
        rules.k_roll = number("KRoll", 3.0f);
        rules.k_roll_damping = number("KRollDamping", 3.0f);
        rules.bank_forward = flag("BankForward");
        rules.k_move = number("KMove", 1.0f);
        rules.k_move_damping = number("KMoveDamping", 1.0f);
        rules.k_lift = number("KLift", 1.0f);
        rules.k_lift_damping = number("KLiftDamping", 1.0f);
        rules.lift_factor = number("LiftFactor", 5.0f);
        rules.hover_over_attack = flag("HoverOverAttack");
        {
            lua_pushstring(L, "CirclingDirChange");
            lua_rawget(L, air);
            rules.circling_dir_change = lua_isnil(L, -1) || flag("CirclingDirChange");
            lua_pop(L, 1);
        }
        rules.circling_turn_mult = number("CirclingTurnMult", 3.0f);
        rules.circling_radius_min = number("CirclingRadiusChangeMinRatio", 0.6f);
        rules.circling_radius_max = number("CirclingRadiusChangeMaxRatio", 0.9f);
        rules.circling_radius_vs_air_mult = number("CirclingRadiusVsAirMult", 1.0f);
        rules.circling_elevation_ratio = number("CirclingElevationChangeRatio", 0.25f);
        rules.circling_change_frequency = number("CirclingFlightChangeFrequency", 2.0f);
        rules.bank_factor = number("BankFactor", 0.5f);
        out.air_combat_rules = rules;
    }
    lua_pop(L, 1);
}

/// General.CommandCaps / ToggleCaps / SelectionPriority.
static void parse_command_caps(lua_State* L, int bp, ParsedUnitBlueprint& out) {
    lua_pushstring(L, "General");
    lua_rawget(L, bp);
    if (lua_istable(L, -1)) {
        for (const bool command : {true, false}) {
            lua_pushstring(L, command ? "CommandCaps" : "ToggleCaps");
            lua_rawget(L, -2);
            const blueprints::FlagEnum& caps =
                command ? blueprints::kCommandCapsEnum : blueprints::kToggleCapsEnum;
            const u32 value = blueprints::read_flag_enum(L, -1, caps).value_or(0);
            auto tokens = blueprints::flag_enum_tokens(caps, value);
            if (command) out.command_caps = std::move(tokens);
            else out.toggle_caps = std::move(tokens);
            lua_pop(L, 1);
        }
        lua_pushstring(L, "SelectionPriority");
        lua_rawget(L, -2);
        if (lua_isnumber(L, -1)) {
            out.selection_priority = static_cast<int>(lua_tonumber(L, -1));
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
}

static ParsedUnitBlueprint parse_unit_blueprint(lua_State* L, const sim::SimState& sim,
                                                const BlueprintStore& store,
                                                const std::string& unit_id, int bp) {
    ParsedUnitBlueprint out;
    parse_health(L, bp, out);
    parse_drive(L, bp, out);
    parse_weapons(L, bp, out);
    parse_economy(L, bp, out);
    parse_categories(L, bp, out);
    parse_defense(L, bp, out);
    parse_shape(L, bp, out);
    parse_transport(L, bp, out);
    parse_intel(L, bp, out);
    parse_life_bar(L, bp, out);
    parse_motion(L, bp, out);
    parse_footprints(L, sim, store, unit_id, bp, out);
    const std::string_view mt = out.motion_type ? std::string_view(*out.motion_type) : "";
    if (mt == "RULEUMT_Water" || mt == "RULEUMT_SurfacingSub") {
        parse_naval(L, bp, out);
    }
    if (mt == "RULEUMT_Air") {
        parse_air_and_fuel(L, bp, out);
    }
    parse_command_caps(L, bp, out);
    return out;
}

/// Where a finished unit stands as it is made, by its starting layer (Moho's
/// Unit constructor: IUnit::CalcSpawnElevation): on the ground or the seabed,
/// or at the water's surface. A sub is put at its depth (start_submerged),
/// and an aircraft at its height (create_unit_core).
static void place_at_spawn(const sim::SimState& sim, sim::Unit& unit, f32 x, f32 z) {
    const map::Terrain* terrain = sim.terrain();
    if (!terrain) return;
    const std::string& layer = unit.layer();
    sim::Vector3 at = unit.position();
    if (layer == "Land" || layer == "Seabed") {
        at.y = terrain->get_terrain_height(x, z);
    } else if (layer == "Water" && terrain->has_water() &&
               terrain->water_elevation() > terrain->get_terrain_height(x, z)) {
        // (A ship made on dry ground keeps its place: not probed.)
        at.y = terrain->water_elevation();
    } else {
        return;
    }
    unit.set_position({x, at.y, z});
}

/// A surfacing sub made where it can dive starts submerged.
static void start_submerged(const sim::SimState& sim, sim::Unit& unit, f32 x, f32 z) {
    if (sim.terrain() &&
        std::strcmp(sim::starting_layer(unit.footprint().caps, unit.has_category("EXPERIMENTAL"),
                                        *sim.terrain(), x, z),
                    "Sub") == 0) {
        unit.start_submerged();
        unit.set_position({x, sim.terrain()->water_elevation() + unit.sub_elevation(), z});
    }
}

static void apply_parsed_unit_blueprint(lua_State* L, const sim::SimState& sim,
                                        const BlueprintStore& store, const BlueprintEntry& entry,
                                        const ParsedUnitBlueprint& p, sim::Unit& unit,
                                        bool being_built, f32 x, f32 z) {
    if (p.max_health) {
        unit.set_max_health(*p.max_health);
        unit.set_health(being_built ? 1.0f : *p.max_health);
    }
    if (p.has_drive) {
        unit.set_max_speed(p.max_speed);
        unit.set_drive(p.drive);
        unit.set_blueprint_elevation(p.blueprint_elevation);
        unit.set_hover_physics(p.hover_physics);
    }
    if (!p.weapons.empty()) {
        store.push_lua_table(entry, L);
        lua_pushstring(L, "Weapon");
        lua_gettable(L, -2);
        const int wep_table = lua_gettop(L);
        const bool has_table = lua_istable(L, wep_table);
        for (const auto& cw : p.weapons) {
            auto w = std::make_unique<sim::Weapon>(cw.weapon);
            if (has_table) {
                lua_rawgeti(L, wep_table, cw.bp_index);
                w->blueprint_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            }
            unit.add_weapon(std::move(w));
        }
        lua_pop(L, 2);
    }
    if (p.has_economy) {
        auto& econ = unit.economy();
        if (p.storage_mass) econ.storage_mass = *p.storage_mass;
        if (p.storage_energy) econ.storage_energy = *p.storage_energy;
        if (p.production_mass) econ.production_mass = *p.production_mass;
        if (p.production_energy) econ.production_energy = *p.production_energy;
        econ.natural_producer = p.natural_producer;
        if (p.consumption_energy) econ.consumption_energy = *p.consumption_energy;
        if (p.consumption_mass) econ.consumption_mass = *p.consumption_mass;
        if (econ.production_mass > 0.0 || econ.production_energy > 0.0) {
            econ.production_active = true;
        }
    }
    for (const auto& cat : p.categories) unit.add_category(cat);
    unit.share_categories();
    if (p.has_build) {
        if (p.build_rate) unit.set_build_rate(*p.build_rate);
        if (p.max_build_distance) unit.set_max_build_distance(*p.max_build_distance);
        unit.set_need_to_face_target_to_build(p.need_to_face_target_to_build);
    }
    if (p.surface_threat) unit.set_surface_threat(*p.surface_threat);
    if (p.air_threat) unit.set_air_threat(*p.air_threat);
    if (p.sub_threat) unit.set_sub_threat(*p.sub_threat);
    if (p.economy_threat) unit.set_economy_threat(*p.economy_threat);
    if (p.armor_type) unit.set_armor_type(*p.armor_type);
    if (p.regen_rate) unit.set_regen_rate(*p.regen_rate);

    unit.set_default_collision_shape(p.default_collision_shape);
    unit.set_footprint_size(p.footprint_sx, p.footprint_sz);
    unit.set_skirt(p.skirt_sx, p.skirt_sz, p.skirt_ox, p.skirt_oz);

    if (p.has_bp_table) {
        if (p.has_transport) {
            if (p.transport_capacity) unit.set_transport_capacity(*p.transport_capacity);
            if (p.transport_class) unit.set_transport_class(*p.transport_class);
            unit.set_air_class(p.air_class);
            if (p.docking_slots) unit.set_docking_slots(*p.docking_slots);
            if (p.storage_slots) unit.set_storage_slots(*p.storage_slots);
            unit.set_transport_layout(p.transport_layout);
        }
        unit.set_size_y(p.size_y);
        unit.set_size_xz(p.size_x, p.size_z);
        unit.set_average_density(p.average_density);
        unit.set_inertia_tensor(p.inertia_tensor);
        if (p.has_ai) {
            unit.set_staging_rules(p.staging_rules);
            if (p.guard_scan_radius) unit.set_guard_scan_radius(*p.guard_scan_radius);
            if (p.guard_return_radius) unit.set_guard_return_radius(*p.guard_return_radius);
            unit.set_attack_angle(p.attack_angle);
            unit.set_need_unpack(p.need_unpack);
        }
        if (p.transport_hover_height) unit.set_transport_hover_height(*p.transport_hover_height);
    }

    unit.add_intel("Vision", 10.0f);
    unit.add_intel("WaterVision", 10.0f);
    if (p.vision_radius) unit.set_intel_radius("Vision", *p.vision_radius);
    if (p.water_vision_radius) unit.set_intel_radius("WaterVision", *p.water_vision_radius);
    for (const auto& extra : p.intel_extras) unit.add_intel(extra.type, extra.radius);
    if (p.jammer_blips > 0) unit.set_jammer(p.jammer_blips, p.jam_min, p.jam_max);

    unit.set_life_bar(p.life_bar);

    if (p.has_motion_physics) {
        if (p.motion_type) unit.set_motion_type(*p.motion_type);
        if (p.motion_layer) unit.set_layer(p.motion_layer);
        if (p.layer_change_offset) unit.set_layer_change_offset(*p.layer_change_offset);
        if (p.layer_transition_duration)
            unit.set_layer_transition_duration(*p.layer_transition_duration);
        if (p.raised_platforms) unit.set_raised_platforms(*p.raised_platforms);
        unit.set_ground_snap_flags(p.stand_upright, p.sink_lower);
    }

    unit.set_footprints(p.resolved_footprints);
    if ((!unit.is_mobile() || p.walks_or_floats) && sim.terrain()) {
        unit.set_layer(sim::starting_layer(unit.footprint().caps, unit.has_category("EXPERIMENTAL"),
                                           *sim.terrain(), x, z, unit.has_category("FERRYBEACON")));
    }

    if (unit.is_naval() && p.has_naval_physics) {
        if (p.naval_elevation) {
            unit.set_blueprint_elevation_target(*p.naval_elevation);
            unit.set_naval_draft(std::abs(*p.naval_elevation));
        }
        if (p.dive_surface_speed) unit.set_dive_surface_speed(*p.dive_surface_speed);
        unit.set_roll_physics(p.roll_damping, p.roll_stability);
    }

    if (unit.motion_type() == "RULEUMT_SurfacingSub") start_submerged(sim, unit, x, z);

    if (unit.can_fly()) {
        if (p.air_elevation_target) unit.set_blueprint_elevation_target(*p.air_elevation_target);
        if (p.has_air_table) {
            if (p.max_airspeed) unit.set_max_airspeed(*p.max_airspeed);
            if (p.turn_rate_rad) unit.set_turn_rate_rad(*p.turn_rate_rad);
            unit.set_fly_in_water(p.fly_in_water);
            const f32 turn = p.raw_start_turn_distance == 0.0f ? unit.size_z() * 3.0f
                                                               : p.raw_start_turn_distance;
            unit.set_auto_land(p.auto_land_time, turn);
            if (p.accel_rate) unit.set_accel_rate(*p.accel_rate);
            unit.set_air_combat_rules(p.air_combat_rules);
        }
        sim::AirCombatRules rules = unit.air_combat_rules();
        if (p.attack_elevation) rules.attack_elevation = *p.attack_elevation;
        if (rules.attack_elevation <= 0.0f) rules.attack_elevation = unit.elevation_target();
        rules.ground_collision_offset = p.ground_collision_offset;
        if (unit.max_airspeed() <= 0 && unit.max_speed() > 0)
            unit.set_max_airspeed(unit.max_speed());
        if (unit.accel_rate() <= 0 && unit.max_airspeed() > 0)
            unit.set_accel_rate(unit.max_airspeed() * 0.5f);
        if (unit.turn_rate_rad() <= 0) unit.set_turn_rate_rad(1.0f);
        if (rules.min_airspeed <= 0.0f) rules.min_airspeed = unit.max_airspeed();
        rules.circling_min_airspeed = rules.min_airspeed;
        unit.set_air_combat_rules(rules);
    }

    // Moho's Entity::GetStartingLayer: an EXPERIMENTAL aircraft starts on the
    // Land, finished or being built
    if (unit.can_fly() && unit.has_category("EXPERIMENTAL")) {
        unit.set_layer("Land");
        unit.set_lifts_off(true);
    }

    if (!being_built) place_at_spawn(sim, unit, x, z);

    for (const char* cap : p.command_caps) unit.add_command_cap(cap);
    for (const char* cap : p.toggle_caps) unit.add_toggle_cap(cap);
    if (p.selection_priority) unit.set_selection_priority(*p.selection_priority);
    unit.snapshot_command_caps();
    unit.snapshot_toggle_caps();

    if (unit.is_air_unit() && p.has_fuel_physics) {
        if (p.fuel_use_time) {
            unit.set_fuel_use_time(*p.fuel_use_time);
            if (*p.fuel_use_time > 0) unit.set_fuel_ratio(1.0f);
        }
        if (p.fuel_recharge_rate) unit.set_fuel_recharge_rate(*p.fuel_recharge_rate);
    }
}

UnitSpawnMeta read_unit_spawn_meta(lua_State* L, const sim::SimState& sim,
                                   const BlueprintStore& store, const BlueprintEntry& entry) {
    auto& cache = unit_blueprint_cache();
    cache.sync(L, sim, store);
    if (sim.beat_count() >= 1) {
        if (auto it = cache.spawn_meta.find(&entry); it != cache.spawn_meta.end()) {
            return it->second;
        }
    }
    const int top = lua_gettop(L);
    store.push_lua_table(entry, L);
    const int bp = lua_gettop(L);
    const bool frozen = sim.beat_count() >= 1 && lua_isfrozen(L, bp) != 0;
    UnitSpawnMeta meta = parse_unit_spawn_meta(L, bp);
    lua_settop(L, top);
    if (frozen) {
        cache.spawn_meta.emplace(&entry, meta);
    }
    return meta;
}

void read_unit_blueprint(lua_State* L, const sim::SimState& sim, const BlueprintStore& store,
                         const BlueprintEntry& entry, sim::Unit& unit, bool being_built, f32 x,
                         f32 z) {
    auto& cache = unit_blueprint_cache();
    cache.sync(L, sim, store);
    if (sim.beat_count() >= 1) {
        if (auto it = cache.blueprints.find(&entry); it != cache.blueprints.end()) {
            apply_parsed_unit_blueprint(L, sim, store, entry, it->second, unit, being_built, x, z);
            return;
        }
    }
    const int top = lua_gettop(L);
    store.push_lua_table(entry, L);
    const int bp = lua_gettop(L);
    const bool frozen = sim.beat_count() >= 1 && lua_isfrozen(L, bp) != 0;
    ParsedUnitBlueprint parsed = parse_unit_blueprint(L, sim, store, unit.unit_id(), bp);
    lua_settop(L, top);
    if (frozen) {
        auto [it, _] = cache.blueprints.emplace(&entry, std::move(parsed));
        apply_parsed_unit_blueprint(L, sim, store, entry, it->second, unit, being_built, x, z);
    } else {
        apply_parsed_unit_blueprint(L, sim, store, entry, parsed, unit, being_built, x, z);
    }
}

} // namespace osc::lua
