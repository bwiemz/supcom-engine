#pragma once

#include "blueprints/footprint.hpp"
#include "core/stable_queue.hpp"
#include "core/prefetch.hpp"
#include "sim/occupancy.hpp"
#include "sim/category_set.hpp"
#include "sim/econ_request.hpp"
#include "sim/entity.hpp"
#include "sim/intel_sources.hpp"
#include "sim/navigator.hpp"
#include "sim/pose.hpp"
#include "sim/transport_slots.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <deque>
#include <memory>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace osc::sim {
class AimManipulator;
class Manipulator;
} // namespace osc::sim
namespace osc::blueprints { class BlueprintStore; }

struct lua_State;

namespace osc::map {
class PathfindingGrid;
class Terrain;
}

namespace osc::sim {

struct BodyMass;
struct SimContext;
struct StructureSite;
class ArmyBrain;
class EntityRegistry;
struct ReconBlip;
class SimRandom;
class SimState;

struct IntelState {
    f32 radius = 0;
    bool enabled = false;
};

/// Canonical unit intel kinds: indices 0..7 match IntelSource (painting grids); 8..12 are toggles.
enum class UnitIntelType : u8 {
    Vision = 0,
    WaterVision = 1,
    Radar = 2,
    Sonar = 3,
    Omni = 4,
    RadarStealthField = 5,
    SonarStealthField = 6,
    CloakField = 7,
    Cloak = 8,
    Jammer = 9,
    RadarStealth = 10,
    SonarStealth = 11,
    StealthField = 12,
    Count = 13,
};
inline constexpr size_t kUnitIntelCount = static_cast<size_t>(UnitIntelType::Count);
static_assert(static_cast<size_t>(UnitIntelType::CloakField) + 1 == kIntelSources);

inline constexpr std::array<const char*, kUnitIntelCount> kUnitIntelNames = {
    "Vision",
    "WaterVision",
    "Radar",
    "Sonar",
    "Omni",
    "RadarStealthField",
    "SonarStealthField",
    "CloakField",
    "Cloak",
    "Jammer",
    "RadarStealth",
    "SonarStealth",
    "StealthField",
};

inline std::optional<UnitIntelType> find_unit_intel_type(std::string_view name) {
    for (size_t i = 0; i < kUnitIntelCount; ++i) {
        if (name == kUnitIntelNames[i]) return static_cast<UnitIntelType>(i);
    }
    return std::nullopt;
}

/// Canonical unit layer enum (1-byte storage + precomputed weapon layer bit).
enum class UnitLayer : u8 {
    Land = 0,
    Water = 1,
    Seabed = 2,
    Sub = 3,
    Air = 4,
    Orbit = 5,
    None = 6,
    Empty = 7,
    Custom = 8,
};

/// Canonical unit motion type enum (Moho's ERuleBPUnitMovementType).
enum class MotionType : u8 {
    Empty = 0,
    None = 1,
    Land = 2,
    Air = 3,
    Water = 4,
    Biped = 5,
    SurfacingSub = 6,
    Amphibious = 7,
    Hover = 8,
    AmphibiousFloating = 9,
    Special = 10,
    Custom = 11,
};

/// Canonical unit state bit positions, strictly in ascending ASCII lexicographical order
/// so bit iteration via std::countr_zero matches std::sort order in sim_checksum.cpp.
enum class UnitState : u8 {
    AssistMoving = 0,
    AssistingCommander,
    Attached,
    Attacking,
    BeingBuilt,
    BeingCaptured,
    BeingReclaimed,
    BeingUpgraded,
    BlockCommandQueue,
    Building,
    Busy,
    CannotFindPlaceToLand,
    Capturing,
    Diving,
    Enhancing,
    Ferrying,
    ForceSpeedThrough,
    Generic,
    Guarding,
    Idle,
    Immobile,
    KillSelf,
    LandingOnPlatform,
    MakingAttackRun,
    Moving,
    MovingDown,
    MovingUp,
    NoReclaim,
    PathFinding,
    Patrolling,
    Paused,
    ProblemGettingToGoal,
    Reclaiming,
    Refueling,
    Repairing,
    Sacrificing,
    SiloBuildingAmmo,
    Stunned,
    Teleporting,
    TransportLoading,
    TransportUnloading,
    Upgrading,
    WaitForFerry,
    WaitingForTransport,
    Working,
    Count,
};

inline constexpr size_t kUnitStateCount = static_cast<size_t>(UnitState::Count);
static_assert(kUnitStateCount <= 64, "UnitState bitmask must fit in u64");

inline constexpr std::array<std::string_view, kUnitStateCount> kUnitStateNames = {
    "AssistMoving",
    "AssistingCommander",
    "Attached",
    "Attacking",
    "BeingBuilt",
    "BeingCaptured",
    "BeingReclaimed",
    "BeingUpgraded",
    "BlockCommandQueue",
    "Building",
    "Busy",
    "CannotFindPlaceToLand",
    "Capturing",
    "Diving",
    "Enhancing",
    "Ferrying",
    "ForceSpeedThrough",
    "Generic",
    "Guarding",
    "Idle",
    "Immobile",
    "KillSelf",
    "LandingOnPlatform",
    "MakingAttackRun",
    "Moving",
    "MovingDown",
    "MovingUp",
    "NoReclaim",
    "PathFinding",
    "Patrolling",
    "Paused",
    "ProblemGettingToGoal",
    "Reclaiming",
    "Refueling",
    "Repairing",
    "Sacrificing",
    "SiloBuildingAmmo",
    "Stunned",
    "Teleporting",
    "TransportLoading",
    "TransportUnloading",
    "Upgrading",
    "WaitForFerry",
    "WaitingForTransport",
    "Working",
};

constexpr bool unit_state_names_strictly_sorted() {
    for (size_t i = 1; i < kUnitStateNames.size(); ++i) {
        if (!(kUnitStateNames[i - 1] < kUnitStateNames[i])) return false;
    }
    return true;
}
static_assert(unit_state_names_strictly_sorted(),
              "kUnitStateNames must be in strict ASCII lexicographical order for checksum parity");

constexpr std::string_view unit_state_name(UnitState s) {
    return kUnitStateNames[static_cast<size_t>(s)];
}

inline std::optional<UnitState> find_unit_state(std::string_view name) {
    const auto it = std::lower_bound(kUnitStateNames.begin(), kUnitStateNames.end(), name);
    if (it != kUnitStateNames.end() && *it == name) {
        return static_cast<UnitState>(it - kUnitStateNames.begin());
    }
    return std::nullopt;
}

/// Canonical RULEUCC_* command capability bit positions (matches flag_enums.cpp kCommandCaps).
enum class CommandCap : u8 {
    Move = 0,
    Stop,
    Attack,
    Guard,
    Patrol,
    RetaliateToggle,
    Repair,
    Capture,
    Transport,
    CallTransport,
    Nuke,
    Tactical,
    Teleport,
    Ferry,
    SiloBuildTactical,
    SiloBuildNuke,
    Sacrifice,
    Pause,
    Overcharge,
    Dive,
    Reclaim,
    SpecialAction,
    Dock,
    Script,
    Invalid,
    Count,
};
inline constexpr size_t kCommandCapCount = static_cast<size_t>(CommandCap::Count);
static_assert(kCommandCapCount <= 32, "CommandCap bitmask must fit in u32");

inline constexpr std::array<std::string_view, kCommandCapCount> kCommandCapNames = {
    "RULEUCC_Move",          "RULEUCC_Stop",      "RULEUCC_Attack",
    "RULEUCC_Guard",         "RULEUCC_Patrol",    "RULEUCC_RetaliateToggle",
    "RULEUCC_Repair",        "RULEUCC_Capture",   "RULEUCC_Transport",
    "RULEUCC_CallTransport", "RULEUCC_Nuke",      "RULEUCC_Tactical",
    "RULEUCC_Teleport",      "RULEUCC_Ferry",     "RULEUCC_SiloBuildTactical",
    "RULEUCC_SiloBuildNuke", "RULEUCC_Sacrifice", "RULEUCC_Pause",
    "RULEUCC_Overcharge",    "RULEUCC_Dive",      "RULEUCC_Reclaim",
    "RULEUCC_SpecialAction", "RULEUCC_Dock",      "RULEUCC_Script",
    "RULEUCC_Invalid",
};

inline std::optional<CommandCap> find_command_cap(std::string_view name) {
    if (!name.starts_with("RULEUCC_")) return std::nullopt;
    for (size_t i = 0; i < kCommandCapCount; ++i) {
        if (kCommandCapNames[i] == name) return static_cast<CommandCap>(i);
    }
    return std::nullopt;
}

/// Canonical RULEUTC_* toggle capability bit positions (0..8 match script_bits_ & toggle_cap_bits).
enum class ToggleCap : u8 {
    ShieldToggle = 0,
    WeaponToggle,
    JammingToggle,
    IntelToggle,
    ProductionToggle,
    StealthToggle,
    GenericToggle,
    SpecialToggle,
    CloakToggle,
    Count,
};
inline constexpr size_t kToggleCapCount = static_cast<size_t>(ToggleCap::Count);
static_assert(kToggleCapCount <= 16, "ToggleCap bitmask must fit in u16");

inline constexpr std::array<std::string_view, kToggleCapCount> kToggleCapNames = {
    "RULEUTC_ShieldToggle",  "RULEUTC_WeaponToggle",     "RULEUTC_JammingToggle",
    "RULEUTC_IntelToggle",   "RULEUTC_ProductionToggle", "RULEUTC_StealthToggle",
    "RULEUTC_GenericToggle", "RULEUTC_SpecialToggle",    "RULEUTC_CloakToggle",
};

inline std::optional<ToggleCap> find_toggle_cap(std::string_view name) {
    if (!name.starts_with("RULEUTC_")) return std::nullopt;
    for (size_t i = 0; i < kToggleCapCount; ++i) {
        if (kToggleCapNames[i] == name) return static_cast<ToggleCap>(i);
    }
    return std::nullopt;
}

/// Enum-backed layer field with transparent std::string compatibility for unowned Unit methods.
class LayerField {
    friend struct StateIO;

public:
    LayerField() = default;
    UnitLayer kind() const { return kind_; }
    u8 bit() const { return bit_; }
    const std::string& str() const;
    const char* c_str() const { return str().c_str(); }
    bool empty() const { return kind_ == UnitLayer::Empty; }
    void set(std::string_view s);
    void set(UnitLayer k);

    operator const std::string&() const { return str(); }
    bool operator==(UnitLayer k) const { return kind_ == k; }
    bool operator!=(UnitLayer k) const { return kind_ != k; }
    bool operator==(std::string_view s) const { return str() == s; }
    bool operator!=(std::string_view s) const { return str() != s; }
    bool operator==(const char* s) const {
        return str() == (s ? std::string_view(s) : std::string_view{});
    }
    bool operator!=(const char* s) const { return !(*this == s); }
    bool operator==(const std::string& s) const { return str() == s; }
    bool operator!=(const std::string& s) const { return str() != s; }
    bool operator==(const LayerField& o) const {
        return kind_ == o.kind_ && (kind_ != UnitLayer::Custom || str() == o.str());
    }
    bool operator!=(const LayerField& o) const { return !(*this == o); }

private:
    UnitLayer kind_ = UnitLayer::Land;
    u8 bit_ = 0x01;
    std::unique_ptr<std::string> custom_;
};

/// Enum-backed motion-type field with transparent std::string compatibility for unowned Unit
/// methods.
class MotionTypeField {
    friend struct StateIO;

public:
    MotionTypeField() = default;
    MotionType kind() const { return kind_; }
    const std::string& str() const;
    const char* c_str() const { return str().c_str(); }
    bool empty() const { return kind_ == MotionType::Empty; }
    void set(std::string_view s);
    void set(MotionType k);

    operator const std::string&() const { return str(); }
    bool operator==(MotionType k) const { return kind_ == k; }
    bool operator!=(MotionType k) const { return kind_ != k; }
    bool operator==(std::string_view s) const { return str() == s; }
    bool operator!=(std::string_view s) const { return str() != s; }
    bool operator==(const char* s) const {
        return str() == (s ? std::string_view(s) : std::string_view{});
    }
    bool operator!=(const char* s) const { return !(*this == s); }
    bool operator==(const std::string& s) const { return str() == s; }
    bool operator!=(const std::string& s) const { return str() != s; }
    bool operator==(const MotionTypeField& o) const {
        return kind_ == o.kind_ && (kind_ != MotionType::Custom || str() == o.str());
    }
    bool operator!=(const MotionTypeField& o) const { return !(*this == o); }

private:
    MotionType kind_ = MotionType::Empty;
    std::unique_ptr<std::string> custom_;
};

struct BuildQueueEntry {
    struct Order {
        u32 command_id = 0;
        int count = 1;
    };
    std::string blueprint_id;
    int count = 1;
    std::vector<Order> orders;
};

struct UnitEconomy {
    f64 production_mass = 0.0;
    f64 production_energy = 0.0;
    f64 consumption_mass = 0.0;
    f64 consumption_energy = 0.0;
    bool production_active = false;
    bool consumption_active = false;
    bool natural_producer = false;
    /// The consumption flag as the unit's script last set it (Moho's
    /// ConsumptionActive): its OnConsumptionActive/InActive fire on a change
    /// of this, not of the drain the engine switches while building.
    bool script_consumption_active = false;
    bool maintenance_active = false;
    f64 energy_maintenance_override = -1.0; // negative = not set
    f64 storage_mass = 0.0;
    f64 storage_energy = 0.0;
    /// Moho's maintenance cost of the silo's missile under way, a second (M206).
    f64 silo_mass = 0.0;
    f64 silo_energy = 0.0;
    /// What a tick of its reclaim takes in at the full rate (Moho's
    /// CUnitReclaimTask mReclaimPerSecond, a tick's despite its name)
    f32 reclaim_mass = 0.0f;
    f32 reclaim_energy = 0.0f;
    /// The per-second output actually credited at the last production and
    /// reclaim steps. Later script changes to the configured rates do not
    /// rewrite GetEconData's report for the beat already processed.
    f64 produced_mass = 0.0;
    f64 produced_energy = 0.0;
    f64 reclaimed_mass = 0.0;
    f64 reclaimed_energy = 0.0;
    /// What an aircraft docked at a staging platform asks per second for its
    /// repair there (M206r): the platform's RepairConsume*, only while the
    /// aircraft is damaged.
    f64 dock_repair_mass = 0.0;
    f64 dock_repair_energy = 0.0;
    /// Moho's CUnitCaptureTask asks through a request of its own, apart from the unit's:
    /// its capture's costs over its ticks (mCaptureRate), a second here.
    f64 capture_mass = 0.0;
    f64 capture_energy = 0.0;
    EconRequest silo_request;
    EconRequest dock_repair_request;
    EconRequest capture_request;
    /// Moho's mConsumptionData: its consumption and the engine's upkeep, a tick's worth.
    EconRequest consumption_request;
    /// The share of its request its grants covered at its last step (Moho's
    /// ResourceConsumed, what GetResourceConsumed answers), which its work
    /// goes at until the next.
    f64 resource_consumed = 0.0;
    /// What it spent this tick, a second (Moho's mResourcesSpent).
    f64 spent_mass = 0.0;
    f64 spent_energy = 0.0;
    /// Moho's mMaintainenceCost, a tick's worth: the UI's "requested" and nothing of the sim's.
    /// Whatever wrote it last owns it.
    EconValue maintenance_cost;
    /// Moho's attributes consumptionPerSecond*: only its scripts set them, not the engine's drain.
    EconValue script_consumption;
    bool event_cost_ends = false;
    bool dock_cost_held = false;

    f32 maintenance_mass_per_second() const { return maintenance_cost.mass * 10.0f; }
    f32 maintenance_energy_per_second() const { return maintenance_cost.energy * 10.0f; }
    /// The part of Moho's Unit::SetConsumptionActive that writes mMaintainenceCost.
    void write_consumption_cost(bool active) {
        const EconValue rate = active ? script_consumption : EconValue{};
        maintenance_cost = {rate.mass * 0.1f, rate.energy * 0.1f};
    }

    bool asking() const {
        return consumption_active || (maintenance_active && energy_maintenance_override > 0.0);
    }
    void ask_consumption(f64 dt) {
        const bool upkeep = maintenance_active && energy_maintenance_override > 0.0;
        consumption_request.requested = {
            static_cast<f32>((consumption_active ? consumption_mass : 0.0) * dt),
            static_cast<f32>(((consumption_active ? consumption_energy : 0.0) +
                              (upkeep ? energy_maintenance_override : 0.0)) *
                             dt)};
    }
    void spend(EconValue spent, f64 dt) {
        spent_mass += spent.mass / dt;
        spent_energy += spent.energy / dt;
    }

    /// Moho's mMaintainenceCost: a silo's missile under way asks through it
    /// too (CAiSiloBuildImpl).
    f64 mass_requested() const { return consumption_mass + silo_mass + capture_mass; }
    f64 energy_requested() const { return consumption_energy + silo_energy + capture_energy; }
    f64 mass_produced() const { return produced_mass + reclaimed_mass; }
    f64 energy_produced() const { return produced_energy + reclaimed_energy; }
    f64 mass_consumed() const { return spent_mass; }
    f64 energy_consumed() const { return spent_energy; }

    /// Whether a tick neither changes it nor takes anything from it for its army: it makes, holds,
    /// asks and spends nothing, and shows nothing of the last tick's.
    bool settled() const {
        const auto none = [](const EconValue& v) { return v.mass == 0.0f && v.energy == 0.0f; };
        return production_mass == 0.0 && production_energy == 0.0 && storage_mass == 0.0 &&
               storage_energy == 0.0 && none(consumption_request.requested) &&
               none(silo_request.requested) && none(dock_repair_request.requested) &&
               none(dock_repair_request.granted) && none(capture_request.requested) &&
               none(capture_request.granted) && dock_repair_mass == 0.0 &&
               dock_repair_energy == 0.0 && capture_mass == 0.0 && capture_energy == 0.0 &&
               produced_mass == 0.0 && produced_energy == 0.0 && reclaimed_mass == 0.0 &&
               reclaimed_energy == 0.0 && spent_mass == 0.0 && spent_energy == 0.0;
    }
};

/// A unit's economy, if it has one, and whether that is quiet: found settled by its last step and
/// not touched since. Most of an army only fights, and the passes over its economy need not read
/// a quiet one. Any access that could change it ends that.
class EconomyCell {
public:
    explicit operator bool() const noexcept { return economy_ != nullptr; }
    UnitEconomy* operator->() noexcept {
        quiet_ = false;
        return economy_.get();
    }
    UnitEconomy& operator*() noexcept {
        quiet_ = false;
        return *economy_;
    }
    const UnitEconomy* operator->() const noexcept { return economy_.get(); }
    const UnitEconomy& operator*() const noexcept { return *economy_; }
    const UnitEconomy* get() const noexcept { return economy_.get(); }
    void set(std::unique_ptr<UnitEconomy> economy) noexcept {
        economy_ = std::move(economy);
        quiet_ = false;
    }
    bool quiet() const noexcept { return quiet_; }
    /// A quiet economy's production_active.
    bool quiet_active() const noexcept { return active_; }
    void note_step() noexcept {
        quiet_ = economy_ && economy_->settled();
        active_ = quiet_ && economy_->production_active;
    }

private:
    std::unique_ptr<UnitEconomy> economy_;
    bool quiet_ = false;
    bool active_ = false;
};

/// An air staging platform's service (its blueprint's AI.RefuelingMultiplier,
/// RefuelingRepairAmount, RepairConsumeEnergy and RepairConsumeMass; M206r),
/// with Moho's defaults.
struct StagingRules {
    f32 refuel_multiplier = 1.0f;
    f32 repair_amount = 20.0f; ///< health a second
    f32 repair_energy = 2.0f;  ///< a tick
    f32 repair_mass = 0.5f;    ///< a tick
    f32 scan_radius = 300.0f;  ///< AI.StagingPlatformScanRadius: how far patrols look
};

/// A winged aircraft's attack runs, from its blueprint's Air table and
/// Physics.AttackElevation, with Moho's defaults (faf-re RUnitBlueprint.cpp;
/// docs/plans/2026-10-05-air-attack-runs-design.md).
struct AirCombatRules {
    bool winged = false;
    f32 min_airspeed = 0.0f;      ///< 0: MaxAirspeed
    f32 combat_turn_speed = 1.0f; ///< rad/s, in a combat turn
    f32 tight_turn_multiplier = 1.0f;
    f32 sustained_turn_threshold = 10.0f; ///< seconds of turning that force a break-off
    f32 engage_distance = 0.0f;
    f32 break_off_trigger = 0.0f;
    f32 break_off_distance = 0.0f;
    bool break_off_if_near_new_target = false;
    f32 random_break_off_distance_mult = 1.5f;
    f32 random_min_change_combat_state_time = 3.0f; ///< seconds
    f32 random_max_change_combat_state_time = 6.0f; ///< seconds
    f32 predict_ahead_for_bomb_drop = 0.0f;         ///< seconds
    f32 attack_elevation = 0.0f;                    ///< 0: Physics.Elevation
    f32 k_turn = 3.0f;
    f32 k_turn_damping = 3.0f;
    f32 k_roll = 3.0f;
    f32 k_roll_damping = 3.0f;
    bool bank_forward = false;
    f32 k_move = 1.0f;
    f32 k_move_damping = 1.0f;
    f32 k_lift = 1.0f;
    f32 k_lift_damping = 1.0f;
    f32 lift_factor = 5.0f;
    /// A hovering aircraft's circling (Moho's CalcCirclingOrientation):
    /// HoverOverAttack ones never circle. The rest circle a target, or
    /// what they work on, at a radius that changes now and then.
    bool hover_over_attack = false;
    bool circling_dir_change = true;        ///< it may change direction at each change
    f32 circling_min_airspeed = 0.0f;       ///< min_airspeed: its step round
    f32 circling_turn_mult = 3.0f;          ///< its turn gain while circling
    f32 circling_radius_min = 0.6f;         ///< CirclingRadiusChangeMinRatio
    f32 circling_radius_max = 0.9f;         ///< CirclingRadiusChangeMaxRatio
    f32 circling_radius_vs_air_mult = 1.0f; ///< against a target in the air
    f32 circling_elevation_ratio = 0.25f;   ///< x attack_elevation: its height's wobble
    f32 circling_change_frequency = 2.0f;   ///< seconds, to twice that, between changes
    f32 bank_factor = 0.5f;                 ///< how far it leans into a change of speed
    f32 ground_collision_offset = 0.0f;     ///< Physics.GroundCollisionOffset
    bool operator==(const AirCombatRules&) const = default;
};

/// Its attack run under way: Moho's CUnitMotion combat state.
struct AirCombatState {
    u8 state = 0;         ///< EAirCombatState: 0 None .. 7 ReturnToMap
    u32 timeout_tick = 0; ///< until when a turn or break-off holds
    i32 sustained_turn_ticks = 0;
    bool flying = false; ///< the combat flight has the airframe
    /// Circling (a hovering aircraft's), drawn again at each timeout: the
    /// way round (Moho's -90 degree yaw of the tangent when set, +90 not), its
    /// height off AttackElevation, and its radius's ratio.
    bool circle_reverse = false;
    f32 circle_elevation = 0.0f;
    f32 circle_radius_ratio = 1.0f;
    /// Where it was when it began circling its work: Moho's motion target
    /// once it stops (CUnitMotion::Stop), which a reclaim's or capture's
    /// circle goes round.
    Vector3 circle_anchor{};
};

/// What a circling aircraft circles.
struct CircleAround {
    Vector3 center;
    /// Its target weapon's MaxRadius. 0: none, and the circle is
    /// StartTurnDistance's.
    f32 weapon_radius = 0.0f;
    bool target_in_air = false; ///< CirclingRadiusVsAirMult applies
    /// Where its move order would take it (Moho's mTargetPosition), which
    /// the airframe's damping reads.
    Vector3 move_goal;
    bool top_speed = false; ///< Moho's mAlwaysUseTopSpeed
};

/// The flight an aircraft's orders leave for its motion step: Moho's
/// CalcMoveAir flies what the tasks set.
struct AirCourse {
    enum class Kind : u8 { None, Run, Circle, Winged, Hold, HoverLow, Settle, Dock };
    Kind kind = Kind::None;
    EntityId target_id{};
    Vector3 at{};
    f32 altitude = 0.0f;
    f32 heading = 0.0f;
    CircleAround around{};
    Vector3 facing{};
};

/// A blueprint's Economy.BuildTime, BuildCostMass and BuildCostEnergy (0
/// where missing): what building it, or repairing it, costs.
struct BuildEconomy {
    f64 time = 0.0;
    f64 mass = 0.0;
    f64 energy = 0.0;
};
BuildEconomy blueprint_build_economy(lua_State* L, const std::string& blueprint_id);

/// What an order did this tick (Unit::run_order, M193).
enum class OrderStep : u8 {
    Next, ///< finished or dropped (taken off the queue): run the next order now
    Hold, ///< goes on next tick
    Gone, ///< a script destroyed the unit: stop updating it
};

/// The heading that puts a target at `bearing` `attack_angle` radians off
/// the bow from `heading`, on the side it already lies (dead ahead, the
/// right): Moho's ApplyCommonMoveAttackAngle.
f32 attack_angle_heading(f32 bearing, f32 heading, f32 attack_angle);

/// `q` turned the shortest way that puts its up along `normal`, the turn
/// before it: Moho's COORDS_Tilt. `q` unchanged for a zero normal.
Quaternion tilt_to(const Quaternion& q, const Vector3& normal);

struct AirStepPrepass;
struct UnitStepPrepass;

class alignas(64) Unit : public Entity {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    bool is_unit() const override { return true; }

    const std::string& unit_id() const { return unit_id_; }
    InternedString interned_unit_id() const { return unit_id_; }
    void set_unit_id(std::string_view id) { unit_id_ = InternedString(id); }

    i32 weapon_count() const {
        return static_cast<i32>(weapons_.size());
    }
    f32 build_rate() const { return build_rate_; }
    /// Economy.MaxBuildDistance: how far past the footprints it builds,
    /// reclaims and repairs (see sim/work_range.hpp).
    f32 max_build_distance() const { return max_build_distance_; }
    void set_max_build_distance(f32 d) { max_build_distance_ = d; }
    void set_build_rate(f32 r) { build_rate_ = r; }
    /// General.CapCost: what the unit counts against its army's unit cap
    /// (walls 0.1; drones, build bots and satellites 0).
    f32 cap_cost() const { return cap_cost_; }
    void set_cap_cost(f32 c) {
        if (cap_cost_ != c) {
            cap_cost_ = c;
            on_cap_cost_changed();
        }
    }
    /// AI.GuardScanRadius: how far off its route a patrol takes on work,
    /// and how far from itself a guard takes on enemies.
    f32 guard_scan_radius() const { return guard_scan_radius_; }
    void set_guard_scan_radius(f32 r) { guard_scan_radius_ = r; }
    /// AI.GuardReturnRadius: how far from what it guards (or where its
    /// patrol broke off) a unit chases an enemy it has reached.
    f32 guard_return_radius() const { return guard_return_radius_; }
    void set_guard_return_radius(f32 r) { guard_return_radius_ = r; }
    /// AI.AttackAngle, degrees: a stopped unit turns its target this far
    /// off its bow (a broadside), from its slaved weapons or its attack.
    f32 attack_angle() const { return attack_angle_; }
    void set_attack_angle(f32 a) { attack_angle_ = a; }
    /// The way a parked attack asked it to face (zero: none), which it turns
    /// to with no slaved target (Moho's SetFacing, mFormationVec).
    const Vector3& attack_facing() const { return attack_facing_; }
    void set_attack_facing(const Vector3& v) { attack_facing_ = v; }
    /// It turned in place this tick (a move, to its motion events).
    bool turned_in_place() const { return turned_in_place_; }
    bool slaved_turning() const { return slaved_turning_; }
    /// Turn the hull toward its weapons' work, stopped (unit_facing.cpp).
    /// `held`: only weighed, as in Moho's stunned CalcMoveCommon.
    void face_weapons_work(const EntityRegistry& registry, bool held);
    /// CUnitMotion::CalcMoveCommon's desired target.
    std::optional<Vector3> hover_node_aim(const EntityRegistry& registry);
    /// CUnitMotion::CalcMoveCommon: RotateDirectionTowardTargetLimited, then
    /// BuildHeadingQuaternionFromDirection2D, unnormalized.
    Quaternion heading_toward(const Vector3& at, const Vector3& aim) const;
    /// AI.NeedUnpack: its weapon unpacks, holding the unit still, before it
    /// fires (retail's mobile artillery). A new order packs it up, and it
    /// looks for no targets while it moves (see begin_order).
    bool need_unpack() const { return need_unpack_; }
    void set_need_unpack(bool b) { need_unpack_ = b; }
    bool need_to_face_target_to_build() const { return need_to_face_target_to_build_; }
    void set_need_to_face_target_to_build(bool b) { need_to_face_target_to_build_ = b; }

    const std::string& layer() const { return layer_.str(); }
    UnitLayer layer_enum() const { return layer_.kind(); }
    u8 layer_bit() const { return layer_.bit(); }
    void set_layer(std::string_view l) {
        const UnitLayer prev = layer_.kind();
        layer_.set(l);
        if (layer_.kind() != prev) on_layer_changed();
    }
    void set_layer(UnitLayer l) {
        const UnitLayer prev = layer_.kind();
        layer_.set(l);
        if (layer_.kind() != prev) on_layer_changed();
    }

    const std::string& armor_type() const { return armor_type_.str(); }
    void set_armor_type(std::string_view t) { armor_type_ = InternedString(t); }

    bool is_being_built() const { return is_being_built_; }
    void set_is_being_built(bool b) {
        if (is_being_built_ == b) return;
        run_waiting_manipulators();
        is_being_built_ = b;
        ++owner_weapon_epoch_;
        note_target_world_changed();
        note_unit_step_and_blocker_changed();
    }
    bool producing() const {
        return economy_ && economy_->production_active && !is_being_built_ && !dying_;
    }
    /// Its storage in its army's total (Moho's Unit::mExtraStorage), replaced by `amount`.
    void hold_storage(ArmyBrain& army, EconValue amount);

    f32 max_speed() const { return max_speed_; }
    void set_max_speed(f32 s) { max_speed_ = s; }

    // Navigation
    Navigator& navigator() { return navigator_; }
    const Navigator& navigator() const { return navigator_; }
    bool is_moving() const { return navigator_.is_moving(); }

    // Economy (lazy cold sidecar: strictly read-only const accessors never allocate!)
    bool has_economy() const noexcept { return static_cast<bool>(economy_); }
    /// Whether the tick has nothing to do for its economy (EconomyCell).
    bool economy_quiet() const noexcept { return economy_.quiet(); }
    static const UnitEconomy& empty_economy() noexcept {
        static const UnitEconomy kEmpty{};
        return kEmpty;
    }
    const UnitEconomy& economy_ro() const noexcept {
        return economy_ ? *economy_ : empty_economy();
    }
    UnitEconomy& economy() {
        if (!economy_) {
            economy_.set(std::make_unique<UnitEconomy>());
            on_economy_allocated();
        }
        return *economy_;
    }
    const UnitEconomy& economy() const noexcept { return economy_ro(); }

    // Weapons
    void add_weapon(std::unique_ptr<Weapon> w);
    u32 owner_weapon_epoch() const { return owner_weapon_epoch_; }
    u32 owner_pose_epoch() const { return owner_pose_epoch_; }
    void bump_owner_weapon_epoch() { ++owner_weapon_epoch_; }
    Weapon* get_weapon(i32 index);
    const Weapon* get_weapon(i32 index) const {
        return index >= 0 && index < weapon_count() ? weapons_[static_cast<size_t>(index)].get()
                                                    : nullptr;
    }
    const std::vector<std::unique_ptr<Weapon>>& weapons() const {
        return weapons_;
    }

    // Categories (stored compactly as CategoryBits; reconstructed as strings only on cold paths)
    std::unordered_set<std::string> categories() const {
        std::unordered_set<std::string> out;
        category_bits_.for_each_id([&](u32 id) {
            const std::string_view n = CategoryIds::name(id);
            if (!n.empty()) out.emplace(n);
        });
        return out;
    }
    /// The same categories as ids, for compiled category tests
    /// (lua::CategoryMatcher).
    const CategoryBits& category_bits() const { return category_bits_; }
    bool has_category(std::string_view cat) const {
        const auto id = CategoryIds::find(cat);
        return id.has_value() && category_bits_.test(*id);
    }
    bool has_category(CategoryName cat) const { return category_bits_.test(cat.id); }
    void add_category(std::string_view cat) {
        const u32 id = CategoryIds::intern(cat);
        const bool added = !category_bits_.test(id);
        category_bits_.set(id);
        if (added) on_category_added(id);
    }
    /// It has all its blueprint gives it: from here on they are one with its kind's.
    void share_categories() { category_bits_.share(); }

    /// A factory's rally orders (Moho's builder factory command queue,
    /// M206j): each unit it finishes takes a copy of them, after the
    /// roll-off move its script gives it. Only an immobile FACTORY keeps
    /// them.
    bool keeps_rally_orders() const {
        static const CategoryName kFactory{"FACTORY"};
        return !is_mobile() && has_category(kFactory);
    }
    /// Moho's Unit constructor: a factory with no motion reserves the cells
    /// under its skirt (skirt_cells) for as long as it stands.
    bool reserves_skirt() const {
        static const CategoryName kFactory{"FACTORY"};
        return !has_motion() && has_category(kFactory);
    }
    /// RUnitBlueprint::GetSkirtRect where it stands, out to whole cells.
    OccupancyRect skirt_cells() const;
    /// Conservative bound on how far skirt_cells() can reach from position().
    f32 skirt_reach() const;
    // FAF's CQUEMOV: FA-Binary-Patches hooks/BuildUnit.cpp, section/SelectUnit.cpp
    bool takes_orders_unfinished() const {
        static const CategoryName kFactory{"FACTORY"};
        static const CategoryName kCqueMov{"CQUEMOV"};
        return has_category(kFactory) || has_category(kCqueMov);
    }
    const std::vector<UnitCommand>& rally_orders() const {
        static const std::vector<UnitCommand> kEmpty;
        return structure_cold_ ? structure_cold_->rally_orders : kEmpty;
    }
    void add_rally_order(const UnitCommand& cmd) {
        ensure_structure_cold().rally_orders.push_back(cmd);
        note_rally_unit_changed();
    }
    void clear_rally_orders() {
        if (structure_cold_) structure_cold_->rally_orders.clear();
    }
    /// Moho's BuilderSetUpInitialRally: a factory with no rally orders is given its blueprint's
    /// initial rally, unless the no-rush radius holds it. Only the sim's own steps may call it.
    void set_up_initial_rally(lua_State* L, SimState* sim);
    /// Moho's BuilderValidateFactoryCommandQueue, at the end of its motion tick: a rally order to
    /// board what can no longer carry is dropped, and an empty list is set up again.
    void validate_rally_orders(SimContext& ctx) {
        if (!keeps_rally_orders()) return;
        validate_rally_orders_impl(ctx);
    }
    void validate_rally_orders_impl(SimContext& ctx);
    /// Where the first rally order goes (unit:GetRallyPoint), without
    /// changing anything: the initial rally's point if there are none yet.
    /// False for a unit that keeps none. `L` is the sim's Lua state, whose
    /// blueprints it reads; the UI's unit objects ask it too.
    bool rally_point(lua_State* L, Vector3& out) const;

    // Build state (builder side) — tracks what this unit is constructing
    EntityId build_target_id() const { return build_target_id_; }
    void set_build_target_id(EntityId id) {
        build_target_id_ = id;
        build_repairs_ = false;
    }
    bool is_building() const { return static_cast<bool>(build_target_id_); }
    /// A factory's or an upgrade's build between one that failed and the next try: Moho's task
    /// keeps its unit state and work progress.
    bool awaits_rebuild() const { return build_command_id_ != 0 && !build_target_id_; }
    /// Its build is help to an unfinished unit, which Moho's CUnitRepairTask
    /// runs: Repairing, not Building.
    bool build_repairs() const { return build_target_id_ && build_repairs_; }
    /// UNITSTATE_Building.
    bool building_state() const {
        return (is_building() && !build_repairs()) || (awaits_rebuild() && !upgrades()) ||
               (!command_queue_.empty() &&
                command_queue_.front().type == CommandType::BuildMobile &&
                command_queue_.front().building);
    }
    /// This factory's build came from the queue of a factory it guards
    /// (M206h): the guard order runs it, and cancels it when it ends.
    bool factory_assist_build() const { return factory_assist_build_; }
    i32 assist_rolloff_wait() const { return assist_rolloff_wait_; }
    const std::string& assist_pending_bp() const {
        static const std::string kEmpty;
        return structure_cold_ ? structure_cold_->assist_pending_bp : kEmpty;
    }
    const std::string& build_order() const {
        static const std::string kEmpty;
        return structure_cold_ ? structure_cold_->build_order : kEmpty;
    }
    /// The sacrifice order whose OnStartSacrifice has run (0: none).
    u32 sacrifice_order() const { return sacrifice_order_; }

    f64 build_time() const { return structure_cold_ ? structure_cold_->build_time : 0.0; }
    void set_build_time(f64 t) {
        if (!structure_cold_ && t == 0.0) return;
        ensure_structure_cold().build_time = t;
    }
    f64 build_cost_mass() const { return structure_cold_ ? structure_cold_->build_cost_mass : 0.0; }
    void set_build_cost_mass(f64 c) {
        if (!structure_cold_ && c == 0.0) return;
        ensure_structure_cold().build_cost_mass = c;
    }
    f64 build_cost_energy() const {
        return structure_cold_ ? structure_cold_->build_cost_energy : 0.0;
    }
    void set_build_cost_energy(f64 c) {
        if (!structure_cold_ && c == 0.0) return;
        ensure_structure_cold().build_cost_energy = c;
    }

    // Work progress (generic — used by build, upgrade, capture, etc.)
    f32 work_progress() const { return work_progress_; }
    void set_work_progress(f32 p) { work_progress_ = p; }

    // Pause state
    bool is_paused() const { return paused_; }
    void set_paused(bool p) {
        paused_ = p;
        request_ui_refresh();
    }
    /// Pause or resume the unit's work, as unit:SetPaused does: only a unit with
    /// RULEUCC_Pause or RULEUTC_GenericToggle; its script hears OnPaused or
    /// OnUnpaused on a change.
    void pause(lua_State* L, bool p);

    // Shield back-reference (entity ID, set by _c_CreateShield)
    EntityId shield_entity_id() const { return shield_entity_id_; }
    void set_shield_entity_id(EntityId id) { shield_entity_id_ = id; }

    // State flags
    bool busy() const { return busy_; }
    /// Moho's Unit::IsIdleState.
    bool is_idle_state() const { return command_queue_.empty(); }
    void set_busy(bool b) {
        if (busy_ == b) {
            return;
        }
        busy_ = b;
        ++owner_weapon_epoch_;
    }
    /// Stunned for `seconds` (Moho's SetStunned: ten ticks a second, from
    /// now; a non-positive time ends it). A stunned unit's weapons don't
    /// fire (Moho's UnitWeapon::CanFire and Fire).
    void set_stunned(f64 seconds) {
        run_waiting_manipulators();
        stun_ticks_ = seconds > 0 ? static_cast<i32>(std::min(seconds * 10.0, 1e9)) : 0;
        ++owner_weapon_epoch_;
    }
    bool is_stunned() const { return stun_ticks_ > 0; }
    i32 stun_ticks() const { return stun_ticks_; }

    bool block_command_queue() const { return block_command_queue_; }
    void set_block_command_queue(bool b) { block_command_queue_ = b; }

    i32 fire_state() const { return fire_state_; }
    void set_fire_state(i32 s) {
        if (fire_state_ != s) {
            fire_state_ = s;
            ++owner_weapon_epoch_;
            request_ui_refresh();
        }
    }

    // Script bits (9 toggles, bits 0-8)
    u16 script_bits() const { return script_bits_; }
    /// The tick it was made: a build template's order (Moho's mCreationTick)
    u32 creation_tick() const { return creation_tick_; }
    void set_creation_tick(u32 tick) { creation_tick_ = tick; }
    bool get_script_bit(i32 bit) const {
        return (bit >= 0 && bit <= 8) ? ((script_bits_ >> bit) & 1) != 0 : false;
    }
    void set_script_bit(i32 bit, bool value, lua_State* L) {
        if (get_script_bit(bit) != value) {
            toggle_script_bit(bit, L);
        }
    }
    /// Moho's Unit::ToggleScriptBit
    void toggle_script_bit(i32 bit, lua_State* L);

    // Toggle caps (which RULEUTC_* toggles this unit supports)
    bool has_toggle_cap(ToggleCap cap) const {
        return (toggle_caps_bits_ & static_cast<u16>(1u << static_cast<u8>(cap))) != 0;
    }
    bool has_toggle_cap(std::string_view cap) const {
        if (const auto c = find_toggle_cap(cap)) return has_toggle_cap(*c);
        return rare_lua_ && rare_lua_->custom_toggle_caps &&
               rare_lua_->custom_toggle_caps->count(std::string(cap)) > 0;
    }
    /// Its toggle caps, a bit each as the script bits number them.
    u16 toggle_cap_bits() const { return toggle_caps_bits_; }
    void add_toggle_cap(std::string_view cap) {
        if (const auto c = find_toggle_cap(cap)) {
            toggle_caps_bits_ |= static_cast<u16>(1u << static_cast<u8>(*c));
            return;
        }
        auto& custom = ensure_rare_lua().custom_toggle_caps;
        if (!custom) {
            custom = std::make_unique<std::unordered_set<std::string>>();
        }
        custom->emplace(cap);
    }
    void remove_toggle_cap(std::string_view cap) {
        if (const auto c = find_toggle_cap(cap)) {
            toggle_caps_bits_ &= static_cast<u16>(~(1u << static_cast<u8>(*c)));
            return;
        }
        if (rare_lua_ && rare_lua_->custom_toggle_caps) {
            rare_lua_->custom_toggle_caps->erase(std::string(cap));
        }
    }
    void restore_toggle_caps() {
        toggle_caps_bits_ = original_toggle_caps_bits_;
        if (rare_lua_ && rare_lua_->original_custom_toggle_caps &&
            !rare_lua_->original_custom_toggle_caps->empty()) {
            rare_lua_->custom_toggle_caps = std::make_unique<std::unordered_set<std::string>>(
                *rare_lua_->original_custom_toggle_caps);
        } else if (rare_lua_) {
            rare_lua_->custom_toggle_caps.reset();
        }
    }
    void snapshot_toggle_caps() {
        original_toggle_caps_bits_ = toggle_caps_bits_;
        if (rare_lua_ && rare_lua_->custom_toggle_caps && !rare_lua_->custom_toggle_caps->empty()) {
            rare_lua_->original_custom_toggle_caps =
                std::make_unique<std::unordered_set<std::string>>(*rare_lua_->custom_toggle_caps);
        } else if (rare_lua_) {
            rare_lua_->original_custom_toggle_caps.reset();
        }
    }

    // Layer change with Lua OnLayerChange(new, old) callback
    void set_layer_with_callback(const std::string& new_layer, lua_State* L);
    void call_on_layer_change(lua_State* L, const std::string& old_layer);
    void run_on_layer_change(lua_State* L, const char* new_layer, const char* old_layer);

    /// Moho's horizontal motion states, raised to scripts as
    /// self:OnMotionHorzEventChange(new, old) when they change.
    enum class MotionHorz : u8 { Stopped, Cruise, TopSpeed, Stopping };
    MotionHorz motion_horz() const { return motion_horz_; }
    /// How it is turning, raised as self:OnMotionTurnEventChange(new, old).
    enum class MotionTurn : u8 { Straight, Turn, SharpTurn };
    MotionTurn motion_turn() const { return motion_turn_; }

    /// How a surface unit drives: its blueprint's Physics (M203).
    struct Drive {
        f32 max_accel = 0;           ///< MaxAcceleration, per second
        f32 max_brake = 0;           ///< MaxBrake (0: as MaxAcceleration)
        f32 turn_rate = 0;           ///< TurnRate, in radians per second
        f32 turn_radius = 0;         ///< TurnRadius (0: none)
        bool rotate_on_spot = false; ///< RotateOnSpot
        f32 rotate_threshold = 0.5f; ///< RotateOnSpotThreshold: slower than this it pivots
        f32 max_speed_reverse = 0;   ///< MaxSpeedReverse (0: it can't back up; absent: MaxSpeed)
        f32 backup_distance = 0;     ///< BackUpDistance: a goal behind it this near, it backs to
        /// MaxSteerForce: the slide across its heading it keeps (0: MaxAcceleration)
        f32 max_steer_force = 0;
        /// TurnRate and TurnFacingRate in the blueprint's degrees, as Moho's SteeringParams
        /// takes them.
        f32 turn_degrees = 0;
        f32 turn_facing_degrees = 0;
    };
    const Drive& drive() const { return drive_; }
    void set_drive(const Drive& d) { drive_ = d; }
    /// Its speed along its heading, negative backing up.
    f32 ground_speed() const { return ground_speed_; }
    /// How far it keeps others off in plan view: the larger half-extent of
    /// its collision box (0 without one).
    f32 separation_radius() const;
    /// Pushed aside by a neighbour in the last separation pass (M203b).
    bool jostled() const { return jostled_; }
    void set_jostled(bool j) { jostled_ = j; }
    // Moho's CUnitMotion on the ground, with Moho pathing.
    /// mVelocity: its step last tick, as its motion keeps it.
    const Vector3& motion_velocity() const { return motion_velocity_; }
    void set_motion_velocity(const Vector3& v) { motion_velocity_ = v; }
    const Vector3& motion_pos() const { return motion_pos_; }
    void set_motion_pos(const Vector3& p) { motion_pos_ = p; }
    void set_motion_accel(const Vector3& a) { motion_accel_ = a; }
    /// mTargetPosition: where its steering last sent it.
    const Vector3& motion_target() const { return motion_target_; }
    void set_motion_target(const Vector3& p);
    /// CUnitMotion::Stop: its target where it stands, or 100 on along its velocity when it
    /// drives through its target (mAlwaysUseTopSpeed).
    void stop_motion(bool through);
    /// mIsBeingPushed: knocked off its spline, it coasts till slow.
    bool pushed() const { return pushed_; }
    void set_pushed(bool p) { pushed_ = p; }
    /// mInStateTransition: pushed while on its spline; its way is asked afresh after.
    bool in_state_transition() const { return in_state_transition_; }
    void set_in_state_transition(bool t) { in_state_transition_ = t; }
    /// mProcessSurfaceCollision: it meets what it touches this tick, moving or not.
    bool surface_collision() const { return surface_collision_; }
    void set_surface_collision(bool c) { surface_collision_ = c; }
    /// CUnitMotion::AddImpulse on the ground (0x006B8AC0): its velocity takes `impulse`
    /// and half what it had, held to a fifth of its top speed a tick, and it is pushed.
    /// `moving`: it had a spline node to stand on (CUnitMotion::IsMoving).
    void add_impulse(const Vector3& impulse, bool moving);
    /// AddImpulse that throws the unit into the air: an aircraft's body takes it, any other's
    /// velocity as above, not held to anything, and it falls (Ballistic) from there, tumbling by
    /// draws from `random`. Not one that is dead, unfinished, or held by another.
    void throw_up(const Vector3& impulse, const map::Terrain* terrain, SimRandom& random,
                  lua_State* L);
    /// CalcMoveCommon with no spline node, on its velocity vector: damped to 0.8 and
    /// braked; under 0.001 a tick it stops. False if it stood still.
    bool coast_moho(const map::Terrain* terrain);

    /// What the navigator drove it at this tick: the speed, the speed it was
    /// steering for (0 braking to a stop), its top speed, and how it turned.
    void note_drive(f32 speed, f32 target, f32 top, MotionTurn turn) {
        ground_speed_ = speed;
        target_speed_ = target;
        top_speed_ = top;
        motion_turn_next_ = turn;
        drove_ = true;
    }

    // Threat levels (cached from blueprint Defense at creation time)
    f32 surface_threat() const { return surface_threat_; }
    f32 air_threat() const { return air_threat_; }
    f32 sub_threat() const { return sub_threat_; }
    f32 economy_threat() const { return economy_threat_; }
    void set_surface_threat(f32 t) { surface_threat_ = t; }
    void set_air_threat(f32 t) { air_threat_ = t; }
    void set_sub_threat(f32 t) { sub_threat_ = t; }
    void set_economy_threat(f32 t) { economy_threat_ = t; }

    // Build queue (factory production queue)
    /// The unit's queue as FA's construction panel shows it, a run of one
    /// blueprint grouped with a count.
    std::vector<BuildQueueEntry> factory_queue() const;
    /// Remove up to `count` orders from the `index`-th (1-based) group of
    /// factory_queue(), newest first (DecreaseBuildCountInQueue). Removing
    /// the order in progress cancels it (cancel_factory_build).
    void decrease_build_count(int index, int count, EntityRegistry& registry, lua_State* L);
    /// Moho's CUnitCommand::DecreaseCount, an upgrade order gone: the builds
    /// and upgrades queued after it that no upgrade still leads to go too.
    void prune_upgrade_chain(lua_State* L);
    /// Sim::RemoveCommandFromUnitQueue: order `id` off the queue, or the rally
    /// orders; the work of a head order stops as Stop stops it.
    void remove_command(u32 id, SimContext& ctx);
    /// Where the index-th group of factory_queue() (1-based) has its last
    /// factory build, which Moho's IncreaseBuildCountInQueue puts more before.
    std::optional<size_t> group_factory_build(int index) const;
    /// The engine's IncreaseBuildCountInQueue of recordings before inserts:
    /// that order's count raised by `count`.
    void increase_build_count(int index, int count);
    /// A factory's build under way is cancelled, as Moho's ~CFactoryBuildTask ends it unfinished.
    void cancel_factory_build(EntityRegistry& registry, lua_State* L);
    /// An upgrade under way is cancelled, as Moho's ~CUnitUpgradeTask ends it unfinished.
    void cancel_upgrade(EntityRegistry& registry, lua_State* L);
    /// True while a factory order is under way.
    bool building_factory_order() const {
        return build_target_id_ && !command_queue_.empty() &&
               command_queue_.front().type == CommandType::BuildFactory;
    }
    bool upgrading() const {
        return build_target_id_ && !command_queue_.empty() &&
               command_queue_.front().type == CommandType::Upgrade;
    }

    // Command queue
    /// The ferry its WaitForFerry order has been given (Moho's GetFerryUnit), if any.
    EntityId assigned_ferry() const {
        return !command_queue_.empty() && command_queue_.front().type == CommandType::WaitForFerry
                   ? command_queue_.front().assigned_id
                   : EntityId{};
    }
    const StableQueue<UnitCommand>& command_queue() const { return command_queue_.items(); }
    /// The unit this one guards (GetGuardedUnit): its current order's
    /// target when that is a Guard, else 0. Fighting for its guard, it still
    /// guards (Moho keeps the guarded unit while the attack task runs).
    EntityId guarded_unit_id() const {
        const UnitCommand* guard = guard_order();
        return guard ? guard->target_id : EntityId();
    }
    /// A script it ran in its order step destroyed it, or it is gone. One destroyed before its
    /// step still takes it: Moho's Entity::Destroy only queues it, its command thread runs on.
    bool order_step_ended() const {
        return !in_registry() || (destroyed() && !destroyed_before_orders_);
    }
    /// Whether `cmd`, order `id` as its step began, is still the head order. The scripts a step
    /// runs may clear the queue or give other orders: then `cmd` may be gone (only its address is
    /// looked at), and another order may sit where it was (so its id is compared too).
    bool still_heads(const UnitCommand& cmd, u32 id) const {
        return !command_queue_.empty() && &command_queue_.front() == &cmd &&
               command_queue_.front().command_id == id;
    }
    /// The Guard it is carrying out: the head order, or the one beneath a
    /// fight it broke off for (null: it guards nothing).
    const UnitCommand* guard_order() const {
        size_t i = 0;
        while (i < command_queue_.size() && command_queue_[i].from_guard) ++i;
        if (i == command_queue_.size() || command_queue_[i].type != CommandType::Guard)
            return nullptr;
        return &command_queue_[i];
    }
    /// Moho's UNITSTATE_Guarding: set by CUnitGuardTask's constructor, as its order begins.
    bool guarding() const {
        const UnitCommand* guard = guard_order();
        return guard && guard->begun;
    }
    void push_command(const UnitCommand& cmd, bool clear_existing);
    /// Moho's InsertCommandToQueue at FindCommandIndex(cmd.insert_before), or
    /// nothing. Ahead of a head under way its task runs on, and Moho's
    /// dispatch then ends the head it finds.
    void insert_command(UnitCommand cmd);
    /// `cmd` at the back of the queue as it is (NotifyUpgrade's copy of an
    /// old unit's orders, a patrol's points in their order).
    void append_command(const UnitCommand& cmd) { command_queue_.push_back(cmd); }
    /// Its Guard of `from`, if it carries one out, becomes one of `to`; so does one
    /// waiting in its queue that names the structure it guards (guard_structure).
    void retarget_guard(EntityId from, const Unit& to);
    /// `guard`, a player's Guard order of `ward`: it names a structure's blueprint and where
    /// the structure stands, as Moho's right-click Guard does, so that a REBUILDER rebuilds
    /// it (queue_rebuild). A script's Guard (IssueGuard) names none.
    static void guard_structure(UnitCommand& guard, const Unit* ward);
    /// A structure to rebuild (Moho's builder keeps such a queue): what fell, and where.
    struct Rebuild {
        std::string blueprint_id;
        Vector3 at;
        EntityId fallen; ///< its site is free once this unit is gone
    };
    /// A structure of its army died: a REBUILDER one of whose Guard orders names that
    /// blueprint at that spot is to rebuild it (Moho's LookForStructureRebuilder).
    void queue_rebuild(const Unit& fallen);
    const std::vector<Rebuild>& rebuilds() const {
        static const std::vector<Rebuild> kNone;
        return structure_cold_ ? structure_cold_->rebuilds : kNone;
    }
    void clear_commands(const char* source = "?");
    /// Moho's IAiNavigator::AbortMove (CAiNavigatorImpl, CAiNavigatorAir).
    void abort_move();
    /// Its order thread off stage B while a move task waits (CTaskThread::Stage).
    void stage_orders() { orders_staged_ = true; }
    /// CTaskThread::Unstage: a staged order thread goes to the end of stage B.
    void wake_orders();
    bool orders_staged() const { return orders_staged_; }
    void set_orders_staged(bool staged) { orders_staged_ = staged; }
    u32 orders_at() const { return orders_at_; }
    void set_orders_at(u32 at) { orders_at_ = at; }
    /// Moho's CUnitCommandQueue::NeedsUIRefresh: a head order of these types
    /// taken off the queue sets the unit's UI refresh flag.
    void note_queue_head() {
        if (noted_head_ || !command_queue_.empty()) note_queue_head_impl();
    }
    void note_queue_head_impl();
    /// Moho's ClearCommandQueue: the head order's task ends with it, its callbacks now.
    /// `issued`: the order UNIT_IssueCommand clears the queue for.
    void clear_commands(SimContext& ctx, std::optional<CommandType> issued = std::nullopt);
    /// Whether the tasks a clear for an `issued` order ends abort the move (~CUnitMoveTask's
    /// ComputeNextCommandIsInstant, ~CUnitGuardTask, ~CUnitPatrolTask, ~CUnitAttackTargetTask).
    bool issue_stops_move(CommandType issued) const;
    bool walks_to_work(const UnitCommand& cmd) const {
        switch (cmd.type) {
        case CommandType::BuildMobile:
        case CommandType::Reclaim:
        case CommandType::Repair:
        case CommandType::Capture:
            return (cmd.approached || cmd.clearing_approached) && navigator_.busy();
        default: return false;
        }
    }
    /// Moho's UNITSTATE_Moving, which only a move task (NewMoveTask) sets.
    bool runs_move_task() const;
    /// Moho's build, repair, reclaim and capture tasks' OnEvent: the work a moved head order has
    /// under way ends, and a reclaim or capture runs OnAssignedFocusEntity for its new target.
    void end_moved_work(const UnitCommand& cmd, lua_State* L, EntityRegistry& registry);
    /// A walk whose task hears `cmd` moved and takes its new place as its navigator's goal
    /// (CUnitMoveTask::OnEvent, CUnitPatrolTask::OnEvent).
    bool walks_for(const UnitCommand& cmd, const EntityRegistry& registry) const;
    void walk_to_moved(UnitCommand& cmd, SimContext& ctx);
    /// The tasks of orders no longer at the head end (Moho's task destructors).
    void end_gone_orders(SimContext& ctx);
    std::vector<UnitCommand*> commands_with_id(u32 id) {
        std::vector<UnitCommand*> out;
        for (UnitCommand& c : command_queue_) {
            if (c.command_id == id) {
                out.push_back(&c);
            }
        }
        if (structure_cold_) {
            for (UnitCommand& c : structure_cold_->rally_orders) {
                if (c.command_id == id) {
                    out.push_back(&c);
                }
            }
        }
        if (!out.empty()) {
            note_command_edited();
        }
        return out;
    }

    /// Speculative parallel patrol/guard enemy & PATROLHELPER work scan computed before serial
    /// Sim::orders commit.
    struct SpeculativeOrderScan {
        const Unit* unit = nullptr;
        u32 command_id = 0;
        u32 owner_epoch = 0;
        u64 weapon_digest = 0;
        EntityId assumed_current_target{};
        EntityId best_id{};
        EntityId best_work_id{};
        u32 work_claimed_size = 0;
        bool is_patrol = false;
        bool has_enemy_scan = false;
        bool has_work_scan = false;
        bool work_energy_full = false;
        bool work_mass_full = false;
    };
    struct SpeculativeOrderPlan {
        const SpeculativeOrderScan* entry = nullptr;
        const std::atomic<u64>* world_epoch = nullptr;
        u64 snapshot_world_epoch = 0;
        const u64* work_epoch = nullptr;
        u64 snapshot_work_epoch = 0;
        const u64* repair_epoch = nullptr;
        u64 snapshot_repair_epoch = 0;
    };
    static void set_speculative_order_plan(const SpeculativeOrderPlan* plan);
    static const SpeculativeOrderPlan* speculative_order_plan();
    /// Pure read-only patrol/guard enemy scan (safe across threads once registry indexes are warm).
    bool speculate_order_scan(const EntityRegistry& registry, const SimState& sim,
                              SpeculativeOrderScan& out) const;
    /// The weapon a guard or patrol looks for enemies with (Moho's GetPrimaryWeapon).
    const Weapon* scan_weapon() const;
    bool has_silo_assist() const { return static_cast<bool>(silo_assist_id_); }

    /// Moho's attacker stage, in its army's step of CArmyImpl::OnTick.
    void tick_weapons(SimContext& ctx);
    /// Moho's stage B: its IAiCommandDispatchImpl and the order's task.
    void tick_commands(f64 dt, SimContext& ctx);
    /// Moho's stage A: Unit::MotionTick.
    void update(f64 dt, SimContext& ctx, bool known_stationary = false);
    /// Moho's Unit::HandleResourceManagement, the end of its stage-A step.
    void manage_resources(ArmyBrain* army);
    /// Moho's Unit::SetConsumptionActive: each call that stops it banks the
    /// request's grant as `army`'s next income, and the request keeps it.
    void set_consumption_active(bool on, ArmyBrain* army);
    void set_maintenance_cost(EconValue per_tick);
    /// Moho's AwardReclaimedResources: the share of a tick's take that the
    /// fraction `taken` is of `rate`, in floats, into `army`.
    void award_reclaim(ArmyBrain* army, f32 taken, f32 rate);

    /// Lua callback helpers: call self:method() or self:method(entity)
    void call_lua_method(lua_State* L, const char* method_name);
    /// Moho's Unit::SetFocusEntity, its script's half, as its tasks and
    /// Unit:SetFocusEntity run it whenever the focus they set is a live
    /// entity: self:OnAssignedFocusEntity(), no other arguments (retail's
    /// and FAF's are empty). Clearing the focus calls nothing.
    void notify_focus_assigned(lua_State* L);
    void call_lua_method_with_entity(lua_State* L, const char* method_name,
                                      Entity* arg_entity);

    /// Build helpers called from the order handlers (unit_orders.cpp).
    /// What start_build made of a build: its unit started; nothing, and the
    /// order goes; or nothing yet, the army being at its unit cap (an
    /// upgrade isn't held to it), and the builder tries again later.
    enum class BuildStart { Started, Failed, AtCap };
    BuildStart start_build(const UnitCommand& cmd, EntityRegistry& registry, lua_State* L);
    /// Works on the build under way; false once it has ended, and then
    /// `built` (if given) says whether the unit was finished or the build
    /// failed.
    bool progress_build(f64 dt, EntityRegistry& registry, lua_State* L,
                        map::PathfindingGrid* grid = nullptr, f32 efficiency = 1.0f,
                        bool* built = nullptr);
    /// Moho's CBuildTaskHelper::IsGood: what it builds is there, and alive. A repair task asks
    /// only whether it is there.
    bool build_target_good(const EntityRegistry& registry) const;
    void finish_build(EntityRegistry& registry, lua_State* L, bool success,
                      map::PathfindingGrid* grid = nullptr);
    /// A build that ends unfinished, as its task ends in Moho (faf-re
    /// ~CUnitRepairTask, ~CUnitMobileBuildTask, CBuildTaskHelper::OnStopBuild).
    void fail_build(EntityRegistry& registry, lua_State* L);

    /// Assist helpers (Guard command)
    /// `task_ends` false: Moho's CUnitRepairTask::OnEvent, its task going on.
    void stop_assisting(lua_State* L = nullptr, EntityRegistry* registry = nullptr,
                        bool task_ends = true);
    /// The build put down, no script told: its target and its order.
    std::pair<EntityId, std::string> retire_build(bool keeps_repairing = false);
    /// A build that ends with its order, let go (faf-re ~CUnitMobileBuildTask,
    /// ~CUnitRepairTask): OnStopBuild, then OnFailedToBuild for a mobile build.
    void release_build(lua_State* L, EntityRegistry& registry);
    void leave_building_state();
    /// Moho's CUnitMobileBuildTask under way, its unit not made yet.
    bool mobile_build_unmade() const;
    void call_build_callback(lua_State* L, const char* method, Entity* target, const char* order);
    /// Moho's CBuildTaskHelper::UpdateWorkProgress, after a step of the build: when its fraction
    /// crosses a quarter, a half or three quarters since this builder last saw it (0 as its work
    /// on it begins), its script hears OnBuildProgress(unit, old, new) and the unit's
    /// OnBeingBuiltProgress(builder, old, new), errors logged.
    void report_build_progress(lua_State* L, EntityRegistry& registry, EntityId target_id);
    /// Paused, retail's build task leaves what its builder last saw; FAF's executable copies the
    /// build's fraction in (FA-Binary-Patches, CBuildTaskHelper::UpdateWorkProgress).
    void seen_while_paused(lua_State* L, f32 fraction);

    /// Reclaim helpers
    EntityId reclaim_target_id() const { return reclaim_target_id_; }
    void set_reclaim_target_id(EntityId id) { reclaim_target_id_ = id; }
    bool is_reclaiming() const { return static_cast<bool>(reclaim_target_id_); }
    i32 reclaim_wait() const { return reclaim_wait_; }
    void set_reclaim_wait(i32 ticks) { reclaim_wait_ = ticks; }
    void begin_reclaim(EntityId target_id, lua_State* L, EntityRegistry& registry);
    void stop_reclaiming(lua_State* L = nullptr, EntityRegistry* registry = nullptr,
                         bool moved = false);
    bool progress_reclaim(bool held, ArmyBrain* army, EntityRegistry& registry, lua_State* L);
    /// Moho's CUnitReclaimTask Processing state: the time and the tick's take
    /// from the reclaimer's GetReclaimCosts(target). False, the target told
    /// OnReclaimed, when the call fails or a cost is negative.
    bool price_reclaim(Entity& target, lua_State* L);
    /// Its Starting state, each tick it wears a unit down: the time alone.
    /// False when the call fails.
    bool time_reclaim(const Entity& target, lua_State* L);
    static bool reclaim_wears_down(const Entity& target);
    /// Moho's CUnitReclaimTask as it starts reclaiming (its Processing state):
    /// a prop or a unit under construction is made no more complete than its
    /// health's share (Entity::UpdateFractionComplete).
    static void reclaim_from_health(Entity& target);
    /// One reclaim step of `amount` (the task's Complete state), returning the
    /// fraction left: a unit under construction steps back by Unit::Materialize,
    /// its health with it, and its health is then cut to its fraction's share;
    /// a prop loses `amount` of its fraction.
    static f32 reclaim_step(Entity& target, f32 amount);
    bool reclaim_arm_ready(const Entity& target) const;
    bool awaits_arm();
    bool turns_to_face(const Vector3& at);
    bool arm_awaited() const { return arm_awaited_; }
    bool wear_down(Unit& target) const;
    EntityId reclaim_into_wreck(EntityId target_id, EntityRegistry& registry, lua_State* L);

    /// Repair helpers
    EntityId repair_target_id() const { return repair_target_id_; }
    void set_repair_target_id(EntityId id) { repair_target_id_ = id; }
    bool is_repairing() const { return static_cast<bool>(repair_target_id_); }
    bool repair_inherits_work() const {
        return structure_cold_ && structure_cold_->repair_inherits_work;
    }
    /// Moho's CUnitRepairTask constructor (CUnitRepairTask.cpp).
    void inherit_work(Unit& target, lua_State* L);
    /// ~CUnitRepairTask's ClearWork for a task that took over its target's work.
    void clear_inherited_work(lua_State* L);
    bool start_repair(const UnitCommand& cmd, EntityRegistry& registry, lua_State* L);
    /// The repair of `target` under way, its costs asked for; false for one that takes no time.
    bool take_on_repair(const Unit& target, lua_State* L);
    /// Moho's CUnitRepairTask once its target is built: damaged still, it repairs that as the same
    /// work, no script told.
    bool repair_goes_on(Unit& target, EntityRegistry& registry, lua_State* L);
    bool progress_repair(f64 dt, EntityRegistry& registry, lua_State* L,
                          f32 efficiency = 1.0f);
    void stop_repairing(lua_State* L, EntityRegistry& registry, bool task_ends = true);
    bool shield_needs_repair(EntityRegistry& registry, lua_State* L);

    /// Capture helpers (Moho's CUnitCaptureTask): the target of the capture
    /// it has started, else 0.
    EntityId capture_target_id() const { return capture_target_id_; }
    void set_capture_target_id(EntityId id);
    bool is_capturing() const { return static_cast<bool>(capture_target_id_); }
    /// Moho's UNITSTATE_BeingCaptured: a capture of it has started and not
    /// ended (its CaptorCount).
    bool is_being_captured() const { return captor_count_ > 0; }
    i32 captor_count() const { return captor_count_; }
    bool capturable() const { return capturable_; }
    void set_capturable(bool c) { capturable_ = c; }
    /// Moho's TASKSTATE_Starting: the capture's costs from the scripts, its
    /// request to the army, and the target's count of captors
    /// (DoCallback(true)). False if it could not start, or its scripts ended it.
    bool start_capture(const UnitCommand& cmd, EntityRegistry& registry, lua_State* L);
    /// Moho's TASKSTATE_Processing, a tick of it: progress by the target's
    /// count of captors if the tick's share was `paid`, and the capture
    /// complete once that reaches its ticks. False once it has ended.
    bool progress_capture(EntityRegistry& registry, lua_State* L, bool paid);
    /// The capture task's end (Moho's destructor, DoCallback(false)): the
    /// unit captures no more, and a target alive still loses a captor and
    /// hears OnFailedBeingCaptured, then this unit OnFailedCapture.
    void stop_capturing(lua_State* L, EntityRegistry& registry);

    /// Enhancement helpers
    bool has_enhancement(const std::string& enh) const;
    void add_enhancement(const std::string& slot, const std::string& enh);
    void remove_enhancement(const std::string& enh);
    /// Slot -> enhancement, by slot name (scripts see them in this order).
    const std::map<std::string, std::string>& enhancements() const {
        static const std::map<std::string, std::string> kEmpty;
        return enhance_ ? enhance_->enhancements : kEmpty;
    }
    bool is_enhancing() const { return enhancing_; }
    void set_enhancing(bool e) { enhancing_ = e; }
    /// Moho's UNITSTATE_Enhancing.
    bool enhances() const;
    /// Moho's UNITSTATE_Upgrading.
    bool upgrades() const;
    const std::string& enhance_name() const {
        static const std::string kEmpty;
        return enhance_ ? enhance_->enhance_name : kEmpty;
    }
    /// Reads the enhancement from the unit's own blueprint in `store` (not
    /// self.Blueprint, which only FAF's unit script sets).
    bool start_enhance(const UnitCommand& cmd, lua_State* L,
                       const blueprints::BlueprintStore* store);
    bool progress_enhance(f64 dt, lua_State* L, f32 efficiency = 1.0f);
    void finish_enhance(lua_State* L);
    void cancel_enhance(lua_State* L);

    // Veterancy level (0-5, set from Lua VeterancyComponent)
    u8 vet_level() const { return vet_level_; }
    void set_vet_level(u8 level) { vet_level_ = level; }

    // Stats/telemetry system
    void set_stat(const std::string& key, f64 value);
    f64 get_stat(const std::string& key, f64 default_val = 0) const;
    const std::unordered_map<std::string, f64>& stats() const {
        static const std::unordered_map<std::string, f64> kEmpty;
        return rare_lua_ ? rare_lua_->stats : kEmpty;
    }
    bool has_stat(const std::string& key) const;

    // Silo ammo system (nuke + tactical missile counters)
    i32 nuke_silo_ammo() const { return silo_ ? silo_->nuke_ammo : 0; }
    i32 tactical_silo_ammo() const { return silo_ ? silo_->tactical_ammo : 0; }
    void give_nuke_silo_ammo(i32 amount) {
        if (!silo_ && amount <= 0) return;
        auto& s = ensure_silo();
        s.nuke_ammo += amount;
        if (s.nuke_ammo < 0) s.nuke_ammo = 0;
        ++owner_weapon_epoch_;
    }
    void give_tactical_silo_ammo(i32 amount) {
        if (!silo_ && amount <= 0) return;
        auto& s = ensure_silo();
        s.tactical_ammo += amount;
        if (s.tactical_ammo < 0) s.tactical_ammo = 0;
        ++owner_weapon_epoch_;
    }
    void remove_nuke_silo_ammo(i32 amount) {
        if (!silo_ && amount >= 0) return;
        auto& s = ensure_silo();
        s.nuke_ammo -= amount;
        if (s.nuke_ammo < 0) s.nuke_ammo = 0;
        ++owner_weapon_epoch_;
    }
    void remove_tactical_silo_ammo(i32 amount) {
        if (!silo_ && amount >= 0) return;
        auto& s = ensure_silo();
        s.tactical_ammo -= amount;
        if (s.tactical_ammo < 0) s.tactical_ammo = 0;
        ++owner_weapon_epoch_;
    }
    /// The same, by kind: nukes, or tactical missiles (anti-nukes' too).
    i32 silo_ammo(bool nuke) const { return nuke ? nuke_silo_ammo() : tactical_silo_ammo(); }
    void give_silo_ammo(bool nuke, i32 amount) {
        nuke ? give_nuke_silo_ammo(amount) : give_tactical_silo_ammo(amount);
    }
    void remove_silo_ammo(bool nuke, i32 amount) {
        nuke ? remove_nuke_silo_ammo(amount) : remove_tactical_silo_ammo(amount);
    }

    // Moho's silo (M206): it builds missiles for the unit's counted weapons,
    // one at a time, beside whatever else the unit is doing.
    /// Moho's ESiloBuildStage.
    enum class SiloStage : u8 { Idle, Prepare, Active, Finish };
    /// The missile under way: for which weapon, how far along, and what its
    /// projectile blueprint's Economy says it costs.
    struct SiloBuild {
        i32 weapon = -1;
        bool nuke = false;
        SiloStage stage = SiloStage::Idle;
        f32 segments = 1.0f;
        f32 laid = 0.0f;
        EconValue segment_cost;
        f64 build_time = 0;
        f64 energy = 0;
        f64 mass = 0;
        f32 progress() const { return laid / segments; }
    };
    const SiloBuild& silo_build() const {
        static const SiloBuild kEmpty{};
        return silo_ ? silo_->silo_build : kEmpty;
    }
    bool silo_building() const {
        return silo_ && (silo_->silo_build.stage == SiloStage::Active ||
                         silo_->silo_build.stage == SiloStage::Finish);
    }
    /// Moho's SiloAddBuild (IssueSiloBuildNuke/Tactical).
    bool order_silo_build(bool nuke);
    /// Builds of that kind ordered and not yet finished (the one under way
    /// included), as GetMissileInfo reports them.
    i32 silo_build_count(bool nuke) const;
    /// The last counted weapon of that kind with a projectile, switched on or
    /// not: the one the silo builds for. Null when there is none.
    Weapon* silo_weapon(bool nuke) const;
    /// That kind's storage: its silo weapon's MaxProjectileStorage (0 with none).
    i32 silo_max_storage(bool nuke) const;
    /// Moho's SiloTick; `billed`: its army pays for each segment.
    void update_silo(lua_State* L, bool billed);
    /// Moho's SiloStopBuild, for StopSiloBuild and a Stop order.
    void stop_silo_build(lua_State* L);
    /// What a Stop order does as it reaches the head (faf-re
    /// IAiCommandDispatchImpl::Stop): the attacker stops, then its silo.
    void run_stop(lua_State* L);
    /// Moho's CAiAttackerImpl::Stop, SetDesiredTarget with no target: every
    /// weapon drops its target, its script told, and looks again two ticks on
    /// with AutoInitiateAttackCommand, else a TargetCheckInterval on.
    void stop_attacker(lua_State* L);
    /// GiveNukeSiloAmmo(blocks, true), FAF's: the missile under way, else the
    /// next one, has `blocks` of its 10 * BuildTime / build rate done.
    void set_silo_blocks(i32 blocks);
    /// An assisting engineer's build power, `rate`, on the missile under way.
    void assist_silo_build(f32 rate, f64 dt, f32 efficiency);
    /// The silo whose missile this unit's Guard helps build, else 0.
    EntityId silo_assist_id() const { return silo_assist_id_; }
    /// What it works on (Moho's CBuildTaskHelper focus), else 0.
    EntityId focus_id() const {
        if (build_target_id_) {
            return build_target_id_;
        }
        if (capture_target_id_) {
            return capture_target_id_;
        }
        if (silo_assist_id_) {
            return silo_assist_id_;
        }
        return repair_target_id_;
    }

    /// The weapon a launch order's task takes: the index of the first with ManualFire (a
    /// NukeWeapon for a nuke), OverCharge aside, -1 for none.
    i32 launch_weapon(bool nuke) const;
    /// Its OverChargeWeapon (switched off until an OverCharge order), if any.
    Weapon* overcharge_weapon() const;
    /// The OverCharge order at the head of the queue, if `w` is the weapon it
    /// fires and the order has handed it its target; else null.
    const UnitCommand* launch_order_for(const Weapon& w) const;
    UnitCommand* launch_order_for(const Weapon& w);

    // Immobile flag (set during enhancement)
    bool immobile() const { return immobile_; }
    void set_immobile(bool b) {
        if (immobile_ == b) return;
        immobile_ = b;
        ++owner_weapon_epoch_;
        note_unit_step_and_blocker_changed();
    }

    // Unit states (bitmask for known EUnitState names + lazy fallback for custom mod states)
    bool has_unit_state(UnitState s) const {
        return (unit_state_bits_ & (u64{1} << static_cast<u8>(s))) != 0;
    }
    bool has_unit_state(std::string_view state) const {
        if (const auto s = find_unit_state(state)) return has_unit_state(*s);
        return rare_lua_ && rare_lua_->custom_unit_states &&
               rare_lua_->custom_unit_states->count(std::string(state)) > 0;
    }
    u64 unit_state_bits() const { return unit_state_bits_; }
    const std::unordered_set<std::string>* custom_unit_states() const {
        return rare_lua_ ? rare_lua_->custom_unit_states.get() : nullptr;
    }
    /// Moho's CheckAutoInitiate: an idle unit -- no orders, or only an
    /// attack (a FormAttack too) whose target is dying or gone -- may take an
    /// attack order of its weapons' own choosing.
    bool auto_initiate_allowed(const EntityRegistry& registry) const;
    /// Moho's UNITSTATE_Attacking: an attack order's task runs.
    bool attacking() const { return attack_task_; }
    /// Moho's Unit::GetBlipsInRange: a weapon that looks for an enemy has the list of those about
    /// its unit made anew once it is `max_age` ticks old. No weapon looks through an attack, so
    /// a patrol that carries on after one goes by the enemies there were before it.
    /// gather_near_enemies makes the list, once its army's weapons have ticked.
    void look_about(u32 tick, u32 max_age);
    bool looks_about() const { return near_enemies_ && near_enemies_->due; }
    /// The tick of its last look, 0 for none, and how many it found.
    std::pair<u32, u32> near_enemies_seen() const {
        if (!near_enemies_) return {0, 0};
        return {near_enemies_->looked_at, static_cast<u32>(near_enemies_->ids.size())};
    }
    void gather_near_enemies(const SimState& sim, const EntityRegistry& registry);
    /// Whether Moho's FindBestEnemy skips `enemy` whatever the weapon.
    bool passes_over(const Unit& enemy, const SimState* sim, const EntityRegistry& registry) const;
    /// A weapon with AutoInitiateAttackCommand picked `target`: the unit
    /// attacks it once that weapon's update is done, so the weapons after it
    /// find the order queued (tick_weapons).
    void request_auto_attack(EntityId target) {
        if (!auto_attack_target_) {
            auto_attack_target_ = target;
        }
    }
    void set_unit_state(UnitState s, bool v) {
        const u64 bit = u64{1} << static_cast<u8>(s);
        const u64 next = v ? (unit_state_bits_ | bit) : (unit_state_bits_ & ~bit);
        if (next != unit_state_bits_) {
            unit_state_bits_ = next;
            ++owner_weapon_epoch_;
            if (s == UnitState::BeingReclaimed) note_order_work_changed();
            if (s == UnitState::Attacking || s == UnitState::Upgrading ||
                s == UnitState::Attached) {
                note_unit_step_and_blocker_changed();
            }
        }
    }
    void set_unit_state(std::string_view state, bool v) {
        if (const auto s = find_unit_state(state)) {
            set_unit_state(*s, v);
            return;
        }
        if (v) {
            auto& custom = ensure_rare_lua().custom_unit_states;
            if (!custom) {
                custom = std::make_unique<std::unordered_set<std::string>>();
            }
            custom->emplace(state);
        } else if (rare_lua_ && rare_lua_->custom_unit_states) {
            rare_lua_->custom_unit_states->erase(std::string(state));
        }
    }

    // Shield ratio (health bar, set by shield's UpdateShieldRatio)
    /// Its blueprint's lifebar (REntityBlueprint's LifeBarSize, LifeBarHeight
    /// and LifeBarOffset in world units, 0 for the console's default;
    /// LifeBarRender; Display.HideLifebars).
    struct LifeBar {
        f32 size = 0.0f;
        f32 height = 0.0f;
        f32 offset = 0.0f;
        bool render = true;
        bool hide = false;
    };
    const LifeBar& life_bar() const { return life_bar_; }
    void set_life_bar(const LifeBar& bar) { life_bar_ = bar; }
    f32 shield_ratio() const { return shield_ratio_; }
    void set_shield_ratio(f32 r) { shield_ratio_ = r; }

    // Transport system
    static const std::vector<EntityId>& empty_id_vec() noexcept {
        static const std::vector<EntityId> kEmpty;
        return kEmpty;
    }
    const std::vector<EntityId>& cargo_ids() const {
        return transport_cold_ ? transport_cold_->cargo_ids : empty_id_vec();
    }
    void add_cargo(EntityId id) { ensure_transport_cold().cargo_ids.push_back(id); }
    void remove_cargo(EntityId id);
    void clear_cargo() {
        if (transport_cold_) transport_cold_->cargo_ids.clear();
    }

    EntityId transport_id() const { return transport_id_; }
    void set_transport_id(EntityId id) {
        if (transport_id_ == id) return;
        transport_id_ = id;
        ++owner_weapon_epoch_;
        note_target_world_changed();
        note_proj_world_changed();
        note_unit_step_and_blocker_changed();
    }
    bool is_loaded() const { return static_cast<bool>(transport_id_); }
    /// Moho's HasAttachTarget: aboard a transport, or attached to a live entity.
    bool attached() const;

    f32 speed_mult() const { return speed_mult_; }
    void set_speed_mult(f32 m) {
        speed_mult_ = m;
        ++owner_weapon_epoch_;
    }
    f32 effective_speed() const { return max_speed_ * speed_mult_; }
    /// The speed it was last told to drive at: its own, or its formation's (Moho's
    /// mInfoCache.mFormationTopSpeed); its own before it is told.
    f32 nav_speed() const { return nav_speed_ > 0 ? nav_speed_ : effective_speed(); }
    f32 told_speed() const { return nav_speed_; }

    // Movement multipliers
    f32 accel_mult() const { return accel_mult_; }
    void set_accel_mult(f32 m) { accel_mult_ = m; }
    f32 turn_mult() const { return turn_mult_; }
    void set_turn_mult(f32 m) { turn_mult_ = m; }
    f32 break_off_distance_mult() const { return break_off_distance_mult_; }
    void set_break_off_distance_mult(f32 m) { break_off_distance_mult_ = m; }
    f32 break_off_trigger_mult() const { return break_off_trigger_mult_; }
    void set_break_off_trigger_mult(f32 m) { break_off_trigger_mult_ = m; }
    void reset_speed_and_accel() {
        set_speed_mult(1.0f);
        accel_mult_ = 1.0f;
        turn_mult_ = 1.0f;
    }

    // Fuel system
    f32 fuel_ratio() const { return fuel_ratio_; }
    void set_fuel_ratio(f32 r) { fuel_ratio_ = r; }
    f32 fuel_use_time() const { return fuel_use_time_; }
    /// A repair of it goes on till its tank is full (Moho's CUnitRepairTask::CanRepair).
    bool short_of_fuel() const {
        return fuel_use_time_ > 0.0f && fuel_ratio_ >= 0.0f && fuel_ratio_ < 1.0f;
    }
    void set_fuel_use_time(f32 t) { fuel_use_time_ = t; }
    /// Physics.FuelRechargeRate: how fast it refuels (M206r).
    void set_fuel_recharge_rate(f32 r) { fuel_recharge_rate_ = r; }
    /// Docked at a staging platform, refuelling or repairing (M206r).
    bool refuel_started() const { return refuel_started_; }

    // Air movement (populated from blueprint Air subtable)
    f32 heading() const { return heading_; }
    void set_heading(f32 h) { heading_ = h; }
    f32 pitch_angle() const { return pitch_; }
    void set_pitch_angle(f32 p) { pitch_ = p; }
    f32 bank_angle() const { return bank_angle_; }
    void set_bank_angle(f32 b) { bank_angle_ = b; }
    /// An aircraft's orientation, and its heading, bank and pitch as read from it.
    void set_flight_orientation(const Quaternion& q);
    /// Where Moho's SPhysBody holds it: its collision box's centre, turned with it.
    Vector3 air_body_offset() const;
    f32 current_airspeed() const { return current_airspeed_; }
    void set_current_airspeed(f32 s) { current_airspeed_ = s; }
    f32 current_altitude() const { return current_altitude_; }
    void set_current_altitude(f32 a) { current_altitude_ = a; }
    void fly_on_from_here(const map::Terrain* terrain);
    f32 max_airspeed() const { return max_airspeed_; }
    void set_max_airspeed(f32 s) { max_airspeed_ = s; }
    f32 turn_rate_rad() const { return turn_rate_rad_; }
    void set_turn_rate_rad(f32 r) { turn_rate_rad_ = r; }
    f32 accel_rate() const { return accel_rate_; }
    void set_accel_rate(f32 r) { accel_rate_ = r; }
    f32 climb_rate() const { return climb_rate_; }
    void set_climb_rate(f32 r) { climb_rate_ = r; }
    f32 elevation_target() const { return elevation_target_; }
    void set_elevation_target(f32 e) { elevation_target_ = e; }
    void set_dive_surface_speed(f32 s) { dive_surface_speed_ = s; }
    /// Physics.RollDamping and RollStability: how a hull's rock (RecoilImpulse)
    /// dies away and rights itself (Moho's defaults 0.5, 0.2).
    void set_roll_physics(f32 damping, f32 stability) {
        if (!motion_fx_ && damping == 0.5f && stability == 0.2f) return;
        auto& fx = ensure_motion_fx();
        fx.roll_damping = damping;
        fx.roll_stability = stability;
    }
    /// Unit:RecoilImpulse (Moho's CUnitMotion::AddRecoilImpulse): a tenth of
    /// what of `impulse` lies across its hull (the rest, along its heading,
    /// is dropped) rocks it, as its tilt settles while it moves
    /// (dive_lean_normal). Retail's weapons push one for a ShipRock weapon,
    /// which no blueprint sets.
    void add_recoil_impulse(const Vector3& impulse);
    const Vector3& recoil_impulse() const {
        static const Vector3 kZero{};
        return motion_fx_ ? motion_fx_->recoil_impulse : kZero;
    }
    /// The rock it leans by on top of its dive (Moho's mBodyTiltOffset).
    const Vector3& body_tilt() const {
        static const Vector3 kZero{};
        return motion_fx_ ? motion_fx_->body_tilt : kZero;
    }
    /// How far under the water's surface a sub is (M206o): 0 at the surface,
    /// down to its Physics.Elevation when dived.
    f32 sub_elevation() const { return sub_elevation_; }
    /// Moho's CUnitMotion for a unit made on the Sub layer.
    void start_submerged() {
        set_layer("Sub");
        sub_elevation_ = elevation_target_;
        vert_event_ = VertEvent::Bottom;
    }
    /// Whether it is on its way down or up (Moho's MovingDown/MovingUp).
    bool diving() const { return vert_motion_ == VertMotion::Down; }
    bool surfacing() const { return vert_motion_ == VertMotion::Up; }
    /// Its vertical motion event: Top, Down, Bottom, Up or Hover.
    const std::string& vert_event() const;
    /// A new vertical motion event, told to the script (when `L` is given)
    /// as OnMotionVertEventChange(new, old).
    void set_vert_event(const char* event, lua_State* L);
    /// In the air as aircraft are: on the Air layer or hovering, and not a ground unit that falls
    /// through it.
    bool is_air_unit() const {
        return (on_air_layer() || vert_event_ == VertEvent::Hover) && (can_fly() || !is_crashing());
    }
    /// On Moho's Air layer, whatever put it there.
    bool on_air_layer() const { return layer_.kind() == UnitLayer::Air; }
    /// An aircraft, flying or landed (MotionType Air).
    bool can_fly() const { return motion_type_.kind() == MotionType::Air; }
    /// An experimental aircraft made by script starts on the ground (Moho's
    /// GetStartingLayer gives it Land) and takes off on its first tick, with
    /// no order (the original, probed).
    bool lifts_off() const { return lifts_off_; }
    void set_lifts_off(bool b) { lifts_off_ = b; }
    /// Moho's Unit::Warp: to (at.x, at.z), on the layer GetStartingLayer
    /// gives it there with none asked for, at the height CalcSpawnElevation
    /// does: the ground or the seabed, the water's surface, a sub's depth
    /// under it, an aircraft's height over its floor; an experimental
    /// aircraft on the ground, to lift off. A sub's dive is over. Its move is
    /// aborted, which the order running hears: a Move order ends (the
    /// original, probed); one issued after, or not begun, goes on. Without a
    /// terrain, `at` as given. Then the terrain type there (`L`: for its
    /// OnTerrainTypeChange).
    void warp(const map::Terrain* terrain, const Vector3& at, lua_State* L = nullptr);
    /// Air.FlyInWater: an aircraft that may fly under the water's surface.
    bool fly_in_water() const { return fly_in_water_; }
    void set_fly_in_water(bool b) { fly_in_water_ = b; }
    /// What an aircraft holds its height over at (x, z): the ground, or the
    /// water's surface above it unless it flies in water (Moho's CUnitMotion
    /// samples max(terrain, water) for fliers).
    f32 air_floor(const map::Terrain* terrain, f32 x, f32 z) const;
    /// Its ground to fly over (Moho's mTargetElevation), moved toward the
    /// highest ground within `look_distance` ahead; the factor rising
    /// ground puts on its speed.
    f32 track_lift_ground(const map::Terrain* terrain, f32 look_distance, u32 tick, f32 dt,
                          bool landing = false);
    /// Read-only counterpart of `track_lift_ground` for parallel air kinematics prepass.
    f32 track_lift_ground_readonly(const map::Terrain* terrain, f32 look_distance, f32 dt,
                                   bool landing, f32& out_lift_ground,
                                   bool& out_lift_ground_set) const;
    f32 lift_ground() const { return lift_ground_; }
    bool lift_ground_set() const { return lift_ground_set_; }
    void apply_lift_ground_state(u32 tick, f32 ground, bool set) {
        lift_tick_ = tick;
        lift_ground_ = ground;
        lift_ground_set_ = set;
    }
    u32 next_lift_tick() const { return lift_tick_ + 1; }
    bool nav_requested() const { return nav_requested_; }
    const AirCourse& air_course() const {
        static const AirCourse kNone{};
        return air_flight_ ? air_flight_->course : kNone;
    }
    /// The climb ComputeAirControl steers toward: `want`, or for a winged aircraft what its
    /// wings give of it (CalcWingedLift).
    f32 lift_steer(f32 want, bool winged, const map::Terrain* terrain) const;
    /// Moho's CalcTransportLoadFactor: its mass with its cargo's over its own
    /// (1 on FAF's data, as FAF's exe answers).
    f32 transport_load_factor(const EntityRegistry& registry) const;
    void reset_lift_ground() { lift_ground_set_ = false; }
    const Vector3& air_velocity() const { return air_velocity_; }
    f32 lift_velocity() const { return lift_velocity_; }
    void set_lift_velocity(f32 v);
    void set_air_velocity(const Vector3& v) {
        const f32 dx = v.x - air_velocity_.x;
        const f32 dz = v.z - air_velocity_.z;
        if (air_flight_ || dx != 0.0f || dz != 0.0f) {
            auto& af = ensure_air_flight();
            af.air_dv.x = dx;
            af.air_dv.z = dz;
        }
        air_velocity_ = v;
    }
    /// Its last tick's change of velocity (CalcHoverOrientation's).
    const Vector3& air_dv() const {
        static const Vector3 kZero{};
        return air_flight_ ? air_flight_->air_dv : kZero;
    }
    /// Its SPhysBody's angular momentum, in world axes.
    const Vector3& air_spin() const { return air_spin_; }
    void set_air_spin(const Vector3& w) { air_spin_ = w; }
    /// Its turn rate about the vertical, and its spin set to just that.
    f32 air_turn_rate() const;
    void set_air_turn_rate(f32 rate);
    /// Unit::PredictAheadBomb a second on: its velocity turned each tick by its turn rate.
    Vector3 air_stop_point() const;
    /// Moho's mFormationVec: the way it faces once at its goal.
    const Vector3& air_facing() const {
        static const Vector3 kZero{};
        return air_flight_ ? air_flight_->air_facing : kZero;
    }
    void set_air_facing(const Vector3& f) {
        if (!air_flight_ && f.x == 0.0f && f.y == 0.0f && f.z == 0.0f) return;
        ensure_air_flight().air_facing = f;
    }
    bool flew_at(u32 tick) const { return lift_tick_ == tick; }
    bool has_flown() const { return lift_tick_ != 0; }

    // Motion type (from blueprint Physics.MotionType)
    const std::string& motion_type() const { return motion_type_.str(); }
    MotionType motion_type_enum() const { return motion_type_.kind(); }
    void set_motion_type(std::string_view mt) {
        motion_type_.set(mt);
        note_motion_type_changed();
    }
    /// Its footprints as Moho resolves them from its blueprint (roadmap item
    /// 4): a mobile unit's is the footprint class nearest its size for its
    /// motion type's caps, a structure's its own with the layers it may be
    /// built on. The alt one is for its AltMotionType, and is the one it has
    /// while it uses it (Moho's Entity::GetFootprint).
    const blueprints::Footprint& footprint() const {
        return uses_alt_footprint() ? footprints_.alt : footprints_.main;
    }
    const blueprints::Footprint& alt_footprint() const { return footprints_.alt; }
    /// The footprint class it paths as (-1: none, as a structure or a flier).
    i32 footprint_class() const {
        return uses_alt_footprint() ? footprints_.alt_class : footprints_.main_class;
    }
    i32 alt_footprint_class() const { return footprints_.alt_class; }
    void set_footprints(const blueprints::UnitFootprints& f) {
        footprints_ = f;
        note_skirt_changed();
    }
    bool uses_alt_footprint() const { return using_alt_footprint_ || force_alt_footprint_; }
    void set_force_alt_footprint(bool on) { force_alt_footprint_ = on; }
    void choose_alt_footprint(const Vector3& goal, const SimContext& ctx, bool by_cells);
    void drop_alt_footprint() { set_alt_footprint(false); }
    /// Where an aircraft flies for `goal`: the centre of the cells its
    /// footprint takes there, on the ground or the water (Moho's
    /// CAiNavigatorAir::SetGoal, COORDS_ToWorldPos).
    Vector3 air_target(const Vector3& goal, const map::Terrain* terrain) const;
    /// Moho's CAiPathNavigator::RequestPath; an aircraft flies to
    /// air_target(goal), or with `chase` to `goal` itself, a mobile unit
    /// followed (CAiNavigatorAir::SetDestUnit). `anew`: Navigator::set_goal's.
    void set_path_goal(const Vector3& goal, const SimContext& ctx, bool chase = false,
                       const OccupancyRect* square = nullptr, bool anew = false);
    /// A task's SetGoal (NewMoveTask's among them).
    void set_task_goal(const Vector3& goal, const SimContext& ctx,
                       const OccupancyRect* square = nullptr) {
        set_path_goal(goal, ctx, false, square, true);
    }
    /// A goal Moho's SIM_TryToBuild hands its navigator, sending it off a
    /// build site (build_site_units.cpp): it walks there on no order, for as
    /// long as its navigator keeps that goal.
    void step_aside(const Vector3& goal, const SimContext& ctx);
    /// Moho's Unit::UpdateSpeedThroughStatus.
    void update_speed_through();
    /// Moho's Unit::UpdateInfoCache, for the lead
    void note_formation_lead(const SimState* sim);
    EntityId formation_lead() const { return formation_lead_; }
    void set_formation_lead(EntityId lead) { formation_lead_ = lead; }
    /// CUnitMotion::SetTarget with no order at the head restarts mPreparationTick.
    void restart_idle_clock(u32 tick) {
        if (is_air_unit() && command_queue_.empty()) {
            ensure_air_flight().idle_landing.idle_since = tick;
        }
    }
    bool stepping_aside() const { return stepping_aside_; }
    f32 naval_draft() const { return naval_draft_; }
    void set_naval_draft(f32 d) { naval_draft_ = d; }
    bool is_amphibious() const {
        return motion_type_.kind() == MotionType::Amphibious ||
               motion_type_.kind() == MotionType::AmphibiousFloating;
    }
    bool is_hover() const { return motion_type_.kind() == MotionType::Hover; }
    /// Under water it walks the seabed, on the terrain (Moho's
    /// UpdateCurrentLayer: Amphibious and Land units). Hover and floating
    /// units, and ships, ride the surface.
    bool walks_seabed() const {
        return motion_type_.kind() == MotionType::Amphibious ||
               motion_type_.kind() == MotionType::Land;
    }
    struct GroundStance {
        f32 y;
        Quaternion orientation;
    };
    using StepPrepass = UnitStepPrepass;
    static void set_step_prepass(const UnitStepPrepass* prepass) noexcept;
    static const UnitStepPrepass* active_step_prepass() noexcept;
    /// Populate read-only terrain/layer/stance/air-lift probes for `this` into `out` (thread-safe).
    void compute_step_terrain_prepass(const map::Terrain* terrain, bool moho_pathing,
                                      UnitStepPrepass& out) const;
    /// Whether this unit takes the stationary fast path (no motion/collision work; covers both
    /// idle structures and idle ground/naval mobile units on a valid layer).
    bool is_stationary_step_fast_path() const noexcept;

    /// W7-S2 Phase B / W9: Thread-local collector for deferred parallel pure manipulator ticks.
    static void set_deferred_manip_sink(std::vector<Unit*>* sink) noexcept;
    bool can_defer_pure_manipulators() const noexcept;
    /// Ask for what a pass reads of it (see the members' order), ahead of reaching it: whether it
    /// is one to pass over, then what its orders, its step and its weapons read.
    void prefetch_state() const noexcept {
        prefetch_head();
        osc::prefetch(&dying_);
    }
    void prefetch_orders() const noexcept {
        prefetch_state();
        osc::prefetch(&weapons_);
        osc::prefetch(&command_queue_);
        osc::prefetch(&structure_cold_);
        osc::prefetch(&silo_assist_id_);
    }
    /// Once those are there: its first order.
    void prefetch_first_order() const noexcept { command_queue_.items().prefetch_front(2); }
    void prefetch_motion() const noexcept {
        osc::prefetch(&dying_);
        osc::prefetch(&velocity_);
    }
    void prefetch_step() const noexcept {
        prefetch_orders();
        osc::prefetch(&velocity_);
        osc::prefetch(&navigator_);
    }
    /// Once those are there: its arms, and its weapons by way of their list.
    void prefetch_arms() const noexcept {
        for (const auto& m : manipulators_) osc::prefetch(m.get());
    }
    void prefetch_weapon_list() const noexcept { osc::prefetch(weapons_.data()); }
    void prefetch_weapons() const noexcept {
        for (const auto& w : weapons_) osc::prefetch(w.get(), 2);
    }
    /// Its economy, if the tick has anything to do for it; and whether it has.
    void prefetch_economy() const noexcept {
        if (!economy_.quiet()) osc::prefetch(economy_.get(), 4);
    }
    void prefetch_economy_quiet() const noexcept { osc::prefetch(&economy_); }
    bool manipulators_deferred() const noexcept { return manipulators_deferred_; }
    bool bone_affected_by_manipulators(i32 bone) const noexcept {
        return !can_defer_pose_ || bone_affected_by_deferred_pose(bone);
    }
    void run_deferred_pure_manipulators(f32 dt);
    void run_waiting_manipulators() const;
    bool aims_in_pose() const;
    /// Whether no other manipulator turns `aim`'s heading bone or one above it.
    bool aims_alone(const AimManipulator& aim) const;
    void report_tracking(lua_State* L);
    /// After its own motion, with the targets as they are by now, stepped already or not (Moho's
    /// CAimManipulator::ManipulatorUpdate).
    void aim_weapons();

    /// Its height with its centre at (x, z), and `facing` tilted to the
    /// ground under its box; normalized unless `normalize` is false (with Moho
    /// pathing its motion normalizes once, in MoveTo).
    GroundStance ground_stance(const map::Terrain* terrain, f32 x, f32 z, const Quaternion& facing,
                               bool normalize = true) const;
    /// Moho's CUnitMotion::SnapToGround: its stance on the ground under its
    /// box at (x, z), whatever layer it is on (`terrain` not null).
    GroundStance snap_stance(const map::Terrain* terrain, f32 x, f32 z, const Quaternion& facing,
                             bool normalize = true) const;
    f32 ground_y(const map::Terrain* terrain, f32 x, f32 z) const {
        return ground_stance(terrain, x, z, pending_orientation()).y;
    }
    void stand_on_ground(const map::Terrain* terrain, Vector3 at, const Quaternion& facing,
                         bool normalize = true);
    bool snaps_to_ground() const {
        return !can_fly() && (is_hover() || layer_.kind() == UnitLayer::Land ||
                              layer_.kind() == UnitLayer::Seabed);
    }
    /// Moho's CalcMoveWater moves it.
    bool on_water_path() const { return !can_fly() && !snaps_to_ground(); }
    /// Physics.StandUpright and Physics.SinkLower.
    void set_ground_snap_flags(bool stand_upright, bool sink_lower) {
        stand_upright_ = stand_upright;
        sink_lower_ = sink_lower;
    }
    struct HoverPhysics {
        f32 banking_slope = 0;
        f32 max_acceleration = 0;
        f32 wobble_factor = 0;
        f32 wobble_speed = 0;
    };
    void set_hover_physics(const HoverPhysics& h) { hover_physics_ = h; }
    /// Moho's CUnitMotion::CalcMoveHover after its move: the lean into its
    /// acceleration and the wobble, then the snap.
    void tick_hover(const map::Terrain* terrain, u32 tick, SimRandom& random, bool moho = false,
                    bool surface_collision = false);
    const Vector3& hover_tilt() const {
        static const Vector3 kZero{};
        return motion_fx_ ? motion_fx_->hover_tilt : kZero;
    }
    const Vector3& wobble_offset() const {
        static const Vector3 kZero{};
        return motion_fx_ ? motion_fx_->wobble_offset : kZero;
    }
    /// Physics.RaisedPlatforms: quads of four (x, z, height) corners.
    bool has_raised_platforms() const {
        return structure_cold_ && !structure_cold_->raised_platforms.empty();
    }
    void set_raised_platforms(std::vector<f32> quads) {
        if (quads.empty()) {
            if (structure_cold_) structure_cold_->raised_platforms.clear();
        } else {
            ensure_structure_cold().raised_platforms = std::move(quads);
        }
        note_raised_platforms_changed();
    }
    /// Moho's Unit::DistanceToOccupiedRect: its deck's height at (x, z), 0 off it.
    f32 raised_platform_height(f32 x, f32 z) const;
    /// The deck it stands on (Moho's mRaisedPlatformUnit), as last found.
    const Unit* raised_platform() const;
    /// EntityId of the raised platform if alive and not dying, else empty.
    EntityId active_raised_platform_id() const;
    /// Moho's mRaisedPlatformCandidates: the units its box met as its motion ticked.
    const std::vector<EntityId>& raised_platform_candidates() const {
        static const std::vector<EntityId> kEmpty;
        return structure_cold_ ? structure_cold_->raised_platform_candidates : kEmpty;
    }
    void set_raised_platform_candidates(std::vector<EntityId> ids) {
        if (ids.empty()) {
            if (structure_cold_) structure_cold_->raised_platform_candidates.clear();
            return;
        }
        ensure_structure_cold().raised_platform_candidates = std::move(ids);
    }
    /// Moho's CUnitMotion::FindIntersectingRaisedPlatform, from where it stood before its move.
    void find_raised_platform();
    /// Whether its motion keeps the platform it had: CalcMoveLand looks it up after a move (not
    /// while teleporting) or on a surface collision, CalcMoveHover after a move or on one.
    bool keeps_raised_platform(bool meets, bool crossed, const Vector3& from) const;
    /// Physics.LayerChangeOffsetHeight: how far above (+) or below (-) the
    /// water's surface the ground must lie for it to count as under water.
    f32 layer_change_offset() const { return layer_change_offset_; }
    void set_layer_change_offset(f32 h) { layer_change_offset_ = h; }
    /// Physics.LayerTransitionDuration: the seconds a floating or water unit
    /// takes to settle onto the water or climb onto the land as it crosses the
    /// shore (Moho's CUnitMotion::TransitionBetweenLayers); 0, it doesn't.
    f32 layer_transition_duration() const { return layer_transition_duration_; }
    void set_layer_transition_duration(f32 s) { layer_transition_duration_ = s; }
    /// Crossing the shore: its motion blends it between the two layers' stances,
    /// and moves it no other way (Moho's mLayerTransitionTicks, nonzero).
    bool in_layer_transition() const {
        return motion_fx_ && motion_fx_->layer_transition_ticks != 0.0f;
    }
    /// Moho's CUnitMotion::UpdateCurrentLayer, each tick it moves: the layer
    /// it is on by the ground under it and the water over that.
    void update_current_layer(const map::Terrain* terrain, lua_State* L);
    /// Moho's Unit::CurrentTerrainType: the TypeCode (/lua/TerrainTypes.lua)
    /// of the cell at its footprint's corner; 0 until it is placed.
    u8 current_terrain_type() const { return terrain_type_; }
    /// Moho's Unit::UpdateTerrainType: the terrain type under it at `at`. A
    /// change calls its script's OnTerrainTypeChange(new, old), the two
    /// TerrainTypes.lua entries, old nil as it is made (none with `L` null).
    void update_terrain_type(const map::Terrain* terrain, const Vector3& at, lua_State* L);
    /// update_current_layer, then update_terrain_type if it moved. False if a script took it out
    /// of the game.
    bool update_ground_under(const map::Terrain* terrain, lua_State* L);
    /// Moho's Unit::IsMobile: a blueprint that moves (a structure's
    /// MotionType is RULEUMT_None).
    bool is_mobile() const {
        return motion_type_.kind() != MotionType::Empty && motion_type_.kind() != MotionType::None;
    }
    /// Moho makes a CUnitMotion only for RULEUMT_Land to RULEUMT_AmphibiousFloating.
    bool has_motion() const { return is_mobile() && motion_type_.kind() != MotionType::Special; }
    bool is_naval() const {
        return motion_type_.kind() == MotionType::Water ||
               motion_type_.kind() == MotionType::SurfacingSub;
    }
    /// Whether its motion type can be on its layer (Moho's
    /// CUnitMotion::IsOnValidLayer). A surface unit that can't drowns.
    bool on_valid_layer() const;

    /// Per second, as of the last commit: off the air layer a mobile unit's own motion step, else
    /// its move between the last two commits. Weapons that LeadTarget aim ahead by it.
    const Vector3& velocity() const { return velocity_; }
    /// Moho's Unit::GetVelocity: a tick's.
    const Vector3& tick_velocity() const { return tick_velocity_; }
    /// The same asked in its own step: off the air layer the step its motion just took.
    const Vector3& step_velocity() const {
        return is_mobile() && layer_.kind() != UnitLayer::Air ? motion_step_ : tick_velocity_;
    }
    void set_velocity(const Vector3& v) {
        velocity_ = v;
        tick_velocity_ = {v.x * 0.1f, v.y * 0.1f, v.z * 0.1f};
        mark_coord_dirty();
    }
    void advance_coords() override;
    bool needs_coord_advance() const override;

    /// Moho's CUnitMotion motion state (EUnitMotionState): Ballistic as a unit falls (a killed
    /// aircraft from the step after it dies in flight, a ground unit let go of in the air), then
    /// Crashed if it is dead where it meets the ground or the water, None if not. Scripts hear
    /// each change (OnMotionStateChange).
    enum class MotionState : u8 { None, Ballistic, Crashed };
    MotionState motion_state() const { return motion_state_; }
    /// Falling (Ballistic), dead or alive.
    bool is_crashing() const { return motion_state_ == MotionState::Ballistic; }
    /// The torque per unit mass, in world axes, that keeps turning a falling unit (CUnitMotion's
    /// mTorque): drawn as it starts to fall.
    const Vector3& tumble_torque() const { return tumble_torque_; }
    bool teleporting() const { return teleporting_; }
    /// UNITSTATE_Teleporting: Moho's beam-up sets it, and its teleport task, whose part here is
    /// `teleporting_`.
    bool in_teleport_state() const {
        return teleporting_ || has_unit_state(UnitState::Teleporting);
    }

    // Misc flags
    EntityId creator_id() const { return creator_id_; }
    /// Whether its last commit moved it (Moho's current position against the last).
    bool moved_last_tick() const {
        return position().x != last_position().x || position().y != last_position().y ||
               position().z != last_position().z;
    }
    /// Whether a repair of it can go on this tick (Moho's CUnitRepairTask::Execute).
    bool holds_for_repair() const {
        if (!can_fly() || is_being_built()) {
            return !moved_last_tick();
        }
        return !is_air_unit();
    }
    /// Moho's CAnimationManipulator motion scaling (CreateAnimator(unit, true)).
    f32 anim_motion_scale() const;
    /// Whether its step is against its facing.
    bool moves_backward() const;
    void set_creator_id(EntityId id) { creator_id_ = id; }
    bool auto_overcharge() const { return auto_overcharge_; }
    void set_auto_overcharge(bool b) { auto_overcharge_ = b; }
    bool overcharge_paused() const { return overcharge_paused_; }
    void set_overcharge_paused(bool b) { overcharge_paused_ = b; }
    bool is_cloaked() const { return cloaked_; }
    void set_cloaked(bool v) {
        if (cloaked_ == v) return;
        cloaked_ = v;
        note_target_world_changed();
        note_intel_world_changed();
    }
    bool has_radar_stealth() const { return radar_stealth_; }
    void set_radar_stealth(bool v) {
        if (radar_stealth_ == v) return;
        radar_stealth_ = v;
        note_target_world_changed();
        note_intel_world_changed();
    }
    bool has_sonar_stealth() const { return sonar_stealth_; }
    void set_sonar_stealth(bool v) {
        if (sonar_stealth_ == v) return;
        sonar_stealth_ = v;
        note_target_world_changed();
        note_intel_world_changed();
    }
    bool auto_mode() const { return auto_mode_; }
    void set_auto_mode(bool v) { auto_mode_ = v; }
    /// Factory repeat-build flag (UserUnit:IsRepeatQueue / SetRepeatQueue):
    /// a finished build order goes to the back of the queue
    /// (order_build_in_place), and one taken from a guarded factory goes to
    /// the back of that factory's (order_guard).
    bool repeat_queue() const { return repeat_queue_; }
    void set_repeat_queue(bool v) {
        repeat_queue_ = v;
        request_ui_refresh();
    }
    /// Submarine auto-surface flag (SetAutoSurfaceMode). Stored; submarines
    /// do not surface by themselves yet.
    bool auto_surface_mode() const { return auto_surface_mode_; }
    void set_auto_surface_mode(bool v) { auto_surface_mode_ = v; }
    /// Moho's focus entity where focus_id() has none: what a reclaim or a script made it.
    EntityId focus_entity_id() const { return focus_entity_id_; }
    void set_focus_entity_id(EntityId id) { focus_entity_id_ = id; }
    /// Moho's TargetBlipEntityRef: the recon blip its weapons or its capture were last set on.
    EntityId target_blip_id() const { return target_blip_id_; }
    void set_target_blip_id(EntityId id) { target_blip_id_ = id; }

    /// Dead: Moho's Kill hands the death to the unit's script, whose death
    /// thread plays it out (animation, death weapon, wreck) and destroys the
    /// unit. Until then the unit is dead (IsDead): no orders, weapons,
    /// economy or targeting, only its manipulators run. One killed in flight
    /// falls until it lands.
    bool is_dying() const { return dying_; }
    /// Moho's mIsDead, set by Unit::Kill and Unit::OnDestroy.
    bool dead() const { return dying_ || script_destroy_notified(); }
    void begin_dying();
    /// The ends of the builders' tasks, a transport's load and AssistMove, a call for a transport
    /// and a teleport, which Moho deletes in Unit::Kill (ClearCommandQueue) and in ~Unit. A build's
    /// tells a dead unit less than a living one: CBuildTaskHelper::OnStopBuild.
    void end_work(SimContext& ctx);
    /// Moho's CUnitMotion::MotionTick for a dead unit, none while it is being built. An aircraft
    /// in flight, or a transport hovering instead of landing, neither stunned nor Immobile,
    /// starts to fall (CalcMoveAir); a falling one falls on (CalcMoveBallistic) until it meets
    /// the ground or the water, which tells its script (OnImpact, through `sim`) before it moves
    /// there. Any other takes step_dead_on_surface. Every draw is from `random`, the sim's stream.
    void step_dead_motion(const map::Terrain* terrain, SimRandom& random, lua_State* L,
                          SimState* sim);
    bool needs_kill_cleanup() const { return needs_kill_cleanup_; }
    /// Moho's Unit::KillCleanup (faf-re unit/core/Unit.cpp:16252), at the end of the death tick.
    void kill_cleanup(lua_State* L);

    // Damage/kill flags
    bool can_take_damage() const { return can_take_damage_; }
    void set_can_take_damage(bool b) { can_take_damage_ = b; }
    bool can_be_killed() const { return can_be_killed_; }
    void set_can_be_killed(bool b) { can_be_killed_ = b; }
    EntityId last_attacker_id() const { return last_attacker_id_; }
    void set_last_attacker_id(EntityId id) { last_attacker_id_ = id; }

    // Command caps (RULEUCC_* command capabilities)
    void add_command_cap(std::string_view cap) {
        if (const auto c = find_command_cap(cap)) {
            command_caps_bits_ |= (u32{1} << static_cast<u8>(*c));
            return;
        }
        auto& custom = ensure_rare_lua().custom_command_caps;
        if (!custom) {
            custom = std::make_unique<std::unordered_set<std::string>>();
        }
        custom->emplace(cap);
    }
    void remove_command_cap(std::string_view cap) {
        if (const auto c = find_command_cap(cap)) {
            command_caps_bits_ &= ~(u32{1} << static_cast<u8>(*c));
            return;
        }
        if (rare_lua_ && rare_lua_->custom_command_caps) {
            rare_lua_->custom_command_caps->erase(std::string(cap));
        }
    }
    void restore_command_caps() {
        command_caps_bits_ = original_command_caps_bits_;
        if (rare_lua_ && rare_lua_->original_custom_command_caps &&
            !rare_lua_->original_custom_command_caps->empty()) {
            rare_lua_->custom_command_caps = std::make_unique<std::unordered_set<std::string>>(
                *rare_lua_->original_custom_command_caps);
        } else if (rare_lua_) {
            rare_lua_->custom_command_caps.reset();
        }
    }
    void snapshot_command_caps() {
        original_command_caps_bits_ = command_caps_bits_;
        if (rare_lua_ && rare_lua_->custom_command_caps &&
            !rare_lua_->custom_command_caps->empty()) {
            rare_lua_->original_custom_command_caps =
                std::make_unique<std::unordered_set<std::string>>(*rare_lua_->custom_command_caps);
        } else if (rare_lua_) {
            rare_lua_->original_custom_command_caps.reset();
        }
    }
    bool has_command_cap(CommandCap cap) const {
        return (command_caps_bits_ & (u32{1} << static_cast<u8>(cap))) != 0;
    }
    bool has_command_cap(std::string_view cap) const {
        if (const auto c = find_command_cap(cap)) return has_command_cap(*c);
        return rare_lua_ && rare_lua_->custom_command_caps &&
               rare_lua_->custom_command_caps->count(std::string(cap)) > 0;
    }
    /// General.SelectionPriority, 1 without one
    int selection_priority() const { return selection_priority_; }
    void set_selection_priority(int p) { selection_priority_ = std::max(p, 1); }

    // Build restrictions
    /// What it may not build grows by a category (Unit:AddBuildRestriction);
    /// remove_build_restriction takes one off it
    void add_build_restriction(CategoryExpr category) {
        if (category.empty()) return;
        auto& br = ensure_structure_cold().build_restriction;
        br = br.empty() ? std::move(category)
                        : CategoryExpr::combine(CategoryExpr::Op::Union, std::move(br),
                                                std::move(category));
    }
    void remove_build_restriction(CategoryExpr category) {
        if (!structure_cold_ || structure_cold_->build_restriction.empty()) return;
        structure_cold_->build_restriction = CategoryExpr::combine(
            CategoryExpr::Op::Difference, std::move(structure_cold_->build_restriction),
            std::move(category));
    }
    void restore_build_restrictions() {
        if (structure_cold_) structure_cold_->build_restriction = {};
    }
    /// What it may not build (empty: no restriction)
    const CategoryExpr& build_restriction() const {
        static const CategoryExpr kEmpty{};
        return structure_cold_ ? structure_cold_->build_restriction : kEmpty;
    }

    /// Moho's UnitAttributes::spawnElevationOffset: Physics.Elevation, or
    /// what SetElevation gave it.
    /// A hover unit rides it (elevation()); an aircraft flies at it
    /// (elevation_target(), from the air or naval Physics.Elevation, else 18).
    f32 elevation() const { return elevation_; }
    void set_elevation(f32 e) {
        elevation_ = e;
        elevation_target_ = e;
    }
    void set_blueprint_elevation(f32 e) {
        blueprint_elevation_ = e;
        elevation_ = e;
    }
    void set_blueprint_elevation_target(f32 e) {
        blueprint_elevation_target_ = e;
        elevation_target_ = e;
    }
    void revert_elevation() {
        elevation_ = blueprint_elevation_;
        elevation_target_ = blueprint_elevation_target_;
    }

    i32 transport_class() const { return transport_class_; }
    void set_transport_class(i32 c) { transport_class_ = c; }
    /// Transport.AirClass: only these dock at a staging platform (Moho's
    /// TransportValidateType).
    void set_air_class(bool air_class) { air_class_ = air_class; }
    bool air_class() const { return air_class_; }
    /// A staging platform's refuelling and repair (M206r).
    void set_staging_rules(const StagingRules& rules) {
        if (!air_flight_ && rules.refuel_multiplier == 1.0f && rules.repair_amount == 20.0f &&
            rules.repair_energy == 2.0f && rules.repair_mass == 0.5f &&
            rules.scan_radius == 300.0f) {
            return;
        }
        ensure_air_flight().staging_rules = rules;
    }
    const AirCombatRules& air_combat_rules() const {
        static const AirCombatRules kDefault{};
        return air_flight_ ? air_flight_->air_combat_rules : kDefault;
    }
    void set_air_combat_rules(const AirCombatRules& rules) {
        ensure_air_flight().air_combat_rules = rules;
    }
    /// What CalcMoveAir's horizontal motion event looks at, of the flight this tick: the planar
    /// distance to its motion target, whether it holds its top speed, and its combat tactics.
    void note_air_flight(f32 dist, bool top_speed, bool combat, bool landing = false,
                         bool landing_final = false) {
        AirFlightCold& af = ensure_air_flight();
        af.horz_far = dist > start_turn_distance_ || top_speed;
        af.horz_combat = combat;
        af.flew = true;
        af.comes_down = landing;
        af.comes_down_final = landing && landing_final;
    }
    AirCombatState& air_combat() { return ensure_air_flight().air_combat; }
    const AirCombatState& air_combat() const {
        static const AirCombatState kDefault{};
        return air_flight_ ? air_flight_->air_combat : kDefault;
    }
    const StagingRules& staging_rules() const {
        static const StagingRules kDefault{};
        return air_flight_ ? air_flight_->staging_rules : kDefault;
    }
    /// Transport.DockingSlots: how many aircraft the UI's Dock sends to it.
    void set_docking_slots(i32 n) { docking_slots_ = n; }
    i32 docking_slots() const { return docking_slots_; }
    /// An air or pod staging platform (Moho's TransportIsAirStagingPlatform).
    bool is_staging_platform() const;
    /// Unit::mIsNotPod, negated.
    bool is_pod() const;
    const UnitCommand* pod_assist_order() const;
    /// Whether the unit's head order is a refuel at that platform that holds
    /// a slot there (M206r): the platform keeps the slot while it comes.
    bool docks_at(EntityId platform_id) const;
    i32 transport_capacity() const { return transport_capacity_; }
    void set_transport_capacity(i32 c) { transport_capacity_ = c; }
    void set_transport_layout(const TransportLayout& layout) {
        const TransportLayout def{};
        if (!structure_cold_ && layout.class_generic_up_to == def.class_generic_up_to &&
            layout.class2_attach_size == def.class2_attach_size &&
            layout.class3_attach_size == def.class3_attach_size &&
            layout.class4_attach_size == def.class4_attach_size &&
            layout.class_s_attach_size == def.class_s_attach_size) {
            return;
        }
        ensure_structure_cold().transport_layout = layout;
    }
    /// The blueprint's SizeY: a carried unit with no AttachPoint bone hangs
    /// by its centre, half of it up, where entities attached to its bone -1
    /// sit (bone_world_transform).
    void set_size_y(f32 size_y) { size_y_ = size_y; }
    f32 size_y() const { return size_y_; }
    void set_size_xz(f32 size_x, f32 size_z) {
        size_x_ = size_x;
        size_z_ = size_z;
    }
    /// The blueprint's SizeX and SizeZ: steering's boxes (M203c).
    f32 size_x() const { return size_x_; }
    f32 size_z() const { return size_z_; }
    void set_average_density(f32 d) { average_density_ = d; }
    void set_inertia_tensor(const Vector3& t) { inertia_tensor_ = t; }
    /// Its SPhysBody's mass and inverse inertia.
    BodyMass body_mass() const;
    /// Density x size, multiplied as Moho does: a transport picks up the largest first (M206m),
    /// and units pushed apart share the push by it.
    f32 load_metric() const { return average_density_ * size_z_ * size_y_ * size_x_; }

    /// The transport's attach points and who holds them (M206l), built from
    /// its skeleton the first time they are asked for; null without one.
    TransportSlots* transport_slots();
    /// The slots, if they have been built.
    const TransportSlots* built_transport_slots() const {
        return transport_cold_ ? transport_cold_->transport_slots.get() : nullptr;
    }
    /// Whether this transport has room for `cargo` now: a free slot of its
    /// class, or, for a transport without attach points, fewer units aboard
    /// than its Class1Capacity (0: no limit).
    bool transport_has_space_for(const Unit& cargo);
    /// The bone a carried unit hangs by: its AttachPoint bone, else its root
    /// for a flier, else -1 (its centre).
    i32 transport_attach_bone() const;
    void set_transport_hover_height(f32 h) { transport_hover_height_ = h; }

    // Idle aircraft (roadmap item 6; Moho's CUnitMotion landing phase).
    /// Air.AutoLandTime (seconds idle before it lands; 0 or less, never) and
    /// Air.StartTurnDistance (how near the place it must be).
    void set_auto_land(f32 seconds, f32 start_turn_distance) {
        auto_land_time_ = seconds;
        start_turn_distance_ = start_turn_distance;
    }
    /// Air.StartTurnDistance: also a circle's radius before its ratio when
    /// a hovering aircraft circles its work.
    f32 start_turn_distance() const { return start_turn_distance_; }
    /// An aircraft landing, or landed, of its own accord.
    struct IdleLanding {
        u32 idle_since = 0;       ///< Moho's mPreparationTick: when its orders ran out (0 with one)
        bool descending = false;  ///< in its landing phase
        Vector3 target{};         ///< where it comes down
        std::string layer;        ///< Land or Water, its layer down there
        OccupancyRect reserved{}; ///< the place it reserved (none when empty)
    };
    const IdleLanding& idle_landing() const {
        static const IdleLanding kEmpty{};
        return air_flight_ ? air_flight_->idle_landing : kEmpty;
    }
    /// For tests: its landing as given (no reservation taken or freed).
    void set_idle_landing(const IdleLanding& l) { ensure_air_flight().idle_landing = l; }
    /// Its reservation goes (landed, taken off, or gone).
    void free_landing_reservation(SimState& sim);
    /// The place an order reserved to walk to (Moho's guard task's move
    /// anchor, a repair's or a capture's place, a factory move's goal) and
    /// the order's id.
    struct OrderReservation {
        bool held = false;
        u32 order = 0;
        OccupancyRect reserved{};
    };
    const OrderReservation& order_reservation() const {
        static const OrderReservation kEmpty{};
        return structure_cold_ ? structure_cold_->order_reservation : kEmpty;
    }
    /// For tests: its reservation as given (none taken or freed).
    void set_order_reservation(const OrderReservation& a) {
        if (!structure_cold_ && !a.held && a.order == 0) return;
        ensure_structure_cold().order_reservation = a;
    }
    /// Unit::ReserveOgridRect: its footprint's cells at `place`, for `order`.
    void reserve_for_order(u32 order, const Vector3& place, SimState* sim);
    /// Its reservation goes; with no sim, only its record.
    void free_order_reservation(SimState* sim);
    /// What the unit has reserved of the ground (Moho's Unit::ReserveOgridRect):
    /// its order's place, else its landing place; empty when nothing.
    const OccupancyRect& reserved_ground() const;
    /// A transport's pickup (M206m): the units given slots, not yet aboard;
    /// whether it is at their centre; the ticks it has waited there.
    const std::vector<EntityId>& pickup_ids() const {
        return transport_cold_ ? transport_cold_->pickup_ids : empty_id_vec();
    }
    const std::vector<EntityId>& pickup_called() const {
        return transport_cold_ ? transport_cold_->pickup_called : empty_id_vec();
    }
    /// The units its load gave a slot, for the load's end (CUnitLoadUnits' mPickupQueue).
    const std::vector<EntityId>& pickup_slotted() const {
        return transport_cold_ ? transport_cold_->pickup_slotted : empty_id_vec();
    }
    const std::vector<EntityId>& load_requested() const {
        return transport_cold_ ? transport_cold_->load_requested : empty_id_vec();
    }
    bool pickup_ready() const { return pickup_phase_ == PickupPhase::Waiting; }
    bool pickup_running() const { return pickup_phase_ != PickupPhase::None; }
    i32 pickup_ticks() const { return pickup_ticks_; }
    /// Ticks left of a unit's beam up into its transport (0: not beaming).
    i32 beam_up_ticks() const { return beam_up_ticks_; }
    /// Whether the unit's head order calls that transport (awaited_transport).
    bool calls_transport(EntityId transport_id) const;
    /// The transport its head order calls: a load order's target, or the
    /// transport that took it for its AssistMove or its wait for a ferry; 0 for none.
    EntityId awaited_transport() const;
    /// Whether order `head` runs a CUnitCallTransport for its unit.
    bool runs_call(const UnitCommand& head) const;
    /// The transport it walks to or waits at (Moho's UNITSTATE_WaitingForTransport, and its
    /// focus); 0 for none.
    EntityId waits_for_transport() const {
        return has_unit_state(UnitState::WaitingForTransport) ? awaited_transport() : EntityId{};
    }
    /// Whether this transport could carry `cargo` at all (Moho's
    /// TransportCanCarryUnit): a mobile unit, an aircraft only onto a staging
    /// platform and nothing else onto one, a commander only onto a
    /// CANTRANSPORTCOMMANDER, and a class its slots can hold.
    bool transport_can_carry(const Unit& cargo);
    /// Whether it has a transport's AI (Moho's AiTransport): the Transport
    /// order's cap, or a pod or air staging platform.
    bool has_transport_ai() const;

    void attach_to_transport(Unit* transport, EntityRegistry& registry, lua_State* L);
    /// CUnitMotion::NotifyAttached.
    bool notify_attached(lua_State* L);
    /// Moho's CalculateAttachedTransform by our slot's bones, or by -1 on both
    /// when stored.
    void hang_from(const Unit& transport);
    /// Moho's CUnitMotion::NotifyDetached, once what held the unit (at orientation `holder`) has
    /// let go of it: an aircraft flies on from there, any other falls, or with `skip_ballistic`
    /// is put on the ground by its next tick. Over no `terrain` nothing falls.
    void let_go(const Quaternion& holder, bool skip_ballistic, const map::Terrain* terrain,
                lua_State* L);
    /// What held it is gone, never having let go (MotionTick's Attached, with no attach target).
    void lose_holder(const map::Terrain* terrain, lua_State* L);

    // Carrier storage (M206q; Moho's CAiTransportImpl storage): units a
    // carrier keeps inside -- the aircraft it builds -- beside its cargo
    // slots. A stored unit rides at the carrier's centre, its transport set
    // to the carrier, so it neither moves nor fights.
    void set_storage_slots(i32 n) { storage_slots_ = n; }
    i32 storage_slots() const { return storage_slots_; }
    const std::vector<EntityId>& stored_ids() const {
        return transport_cold_ ? transport_cold_->stored_ids : empty_id_vec();
    }
    bool is_stored_unit(EntityId id) const;
    /// Whether another unit fits in storage (Transport.StorageSlots).
    bool transport_has_available_storage() const;
    /// Store `unit`: its script hears OnAddToStorage(carrier) first.
    void add_to_storage(Unit& unit, EntityRegistry& registry, lua_State* L);
    /// Take `unit` out of storage: its script hears OnRemoveFromStorage(carrier),
    /// and it is set at the carrier's next launch bone, facing as the bone
    /// does (else at the carrier).
    void remove_from_storage(Unit& unit, EntityRegistry& registry, lua_State* L,
                             const map::Terrain* terrain = nullptr);
    /// Forget a stored unit that is gone.
    void forget_stored(EntityId id);
    /// A place in a carrier's storage an aircraft lands at (M206s; Moho's
    /// TransportReserveStorage): the attach point it comes down onto, the
    /// way the point faces, its height over the carrier, and the ticks the
    /// aircraft waits its turn (0, then 3 more for each pass round).
    struct StoragePlace {
        Vector3 point{};
        f32 heading = 0;
        f32 height = 0;
        i32 delay = 0;
    };
    /// Reserve the carrier's next generic attach point, round robin, for
    /// `unit_id`; nothing without any. Reserved places count as taken.
    std::optional<StoragePlace> reserve_storage(EntityId unit_id);
    void clear_storage_reservation(EntityId unit_id);
    /// The round robin starts over (Moho's TransportResetReservation).
    void reset_storage_reservation();
    const std::vector<EntityId>& storage_reserved_ids() const {
        return transport_cold_ ? transport_cold_->storage_reserved : empty_id_vec();
    }
    /// The round robin's next point and wait (for the checksum).
    u32 next_storage_point() const { return next_generic_; }
    i32 storage_overflow() const { return generic_overflow_; }
    /// A carrier's retrieve under way: its phase (0: none), the units it
    /// waits for, its wait (for the checksum).
    u32 retrieve_phase() const { return static_cast<u32>(retrieve_phase_); }
    const std::vector<EntityId>& retrieve_ids() const {
        return transport_cold_ ? transport_cold_->retrieve_ids : empty_id_vec();
    }
    i32 retrieve_wait() const { return retrieve_wait_; }
    /// A landing under way (for the checksum): phase (0: none) and wait.
    u32 landing_phase() const {
        return air_flight_ ? static_cast<u32>(air_flight_->landing.phase) : 0u;
    }
    i32 landing_wait() const { return air_flight_ ? air_flight_->landing.wait : 0; }
    /// A landing's place and the point it comes in from.
    const StoragePlace& landing_place() const {
        static const StoragePlace kEmpty{};
        return air_flight_ ? air_flight_->landing.place : kEmpty;
    }
    const Vector3& landing_approach() const {
        static const Vector3 kZero{};
        return air_flight_ ? air_flight_->landing.approach : kZero;
    }
    /// Whether this unit is landing on that carrier (M206s).
    bool lands_on(EntityId carrier_id) const {
        return air_flight_ && air_flight_->landing.phase != LandPhase::None &&
               air_flight_->landing.carrier == carrier_id;
    }
    /// Whether an unload order launches this carrier's stored units rather
    /// than dropping cargo: a CARRIER that is an air (or pod) staging
    /// platform, with something stored (Moho's dispatch of TransportUnload).
    bool launches_on_unload() const;
    /// Drop those of `ids` still aboard, in cargo order. Over `terrain` a ground unit falls from
    /// where it hung (let_go), or with `skip_ballistic` is set down on the ground there, level.
    /// Moho's Unit::DetachFrom (`heard` false) leaves out OnTransportDetach. One whose
    /// destruction is queued is only forgotten, unless `queued`.
    void detach_cargo(std::vector<EntityId> ids, EntityRegistry& registry, lua_State* L,
                      const map::Terrain* terrain = nullptr, bool heard = true,
                      bool skip_ballistic = false, bool queued = false);
    /// Whether the unit's footprint fits the ground where it is (Moho's
    /// SFootprint::FitsAt): every cell under it passable for it.
    bool footprint_fits(const map::PathfindingGrid& grid) const;

    // Bone visibility (per-unit, ShowBone/HideBone)
    bool is_bone_hidden(i32 idx) const {
        return rare_lua_ && rare_lua_->hidden_bones.count(idx) > 0;
    }
    void show_bone(i32 idx) {
        if (rare_lua_) rare_lua_->hidden_bones.erase(idx);
    }
    void hide_bone(i32 idx) { ensure_rare_lua().hidden_bones.insert(idx); }
    /// The hidden bones, as a mask of the first 64 (the renderer's most).
    u64 hidden_bone_mask() const {
        if (!rare_lua_ || rare_lua_->hidden_bones.empty()) return 0;
        u64 mask = 0;
        for (const i32 i : rare_lua_->hidden_bones)
            if (i >= 0 && i < 64) mask |= u64{1} << i;
        return mask;
    }

    // Animated bone matrices (computed lazily on demand / snapshot capture from pose_)
    /// Lock-free universal deferred-pose materialization (thread-safe for concurrent readers).
    void ensure_pose() const;
    bool in_manipulator_tick() const noexcept { return in_manipulator_tick_; }
    u32 pose_serial() const { return pose_serial_; }
    /// After its manipulators' tick, each aiming arm keeps where its muzzle stands, as its weapon
    /// will ask on the next tick (AimManipulator::note_pose). It holds while neither the unit nor
    /// its pose changes.
    void note_arms();
    bool arms_noted() const { return arms_noted_here(); }
    bool pose_awaited() const {
        if (!can_defer_pose_) {
            return false;
        }
        const u8 st = pose_state_.load(std::memory_order_acquire);
        return st == kPoseDirty || st == kPoseComputing;
    }
    bool is_bone_pose_dirty(i32 bone) const {
        return pose_awaited() && bone_affected_by_deferred_pose(bone);
    }
    const std::vector<BonePose>& pose() const {
        ensure_pose();
        return pose_;
    }
    bool has_animated_pose() const {
        ensure_pose();
        return !pose_.empty();
    }
    u32 compute_skinning_matrices(std::vector<std::array<f32, 16>>& out) const;
    u32 append_skinning_matrices(std::vector<std::array<f32, 16>>& out) const;
    std::vector<std::array<f32, 16>> animated_bone_matrices() const;
    u32 animated_bone_count() const;
    void init_animated_bones() {}

    // Manipulator system
    Manipulator* add_manipulator(std::unique_ptr<Manipulator> m);
    void remove_manipulator(Manipulator* m);
    void tick_manipulators(f32 dt, lua_State* L);
    void mark_pose_dirty() {
        const u8 next =
            (!in_manipulator_tick_ && can_defer_pose_) ? kPosePendingNextTick : kPoseDirty;
        pose_state_.store(next, std::memory_order_release);
        ++owner_pose_epoch_;
        if (layer_.kind() == UnitLayer::Seabed) note_target_world_changed();
    }
    void mark_pose_order_dirty() {
        pose_order_dirty_ = true;
        const u8 next =
            (!in_manipulator_tick_ && can_defer_pose_) ? kPosePendingNextTick : kPoseDirty;
        pose_state_.store(next, std::memory_order_release);
        ++owner_pose_epoch_;
    }
    void rebuild_manipulator_flags();
    void on_bone_data_changed() override;
    u32 manipulator_version() const { return manipulator_version_; }
    bool has_builder_arm() const { return has_builder_arm_; }
    bool has_collision_detector() const { return has_collision_detector_; }
    bool has_aim_manipulator() const { return has_aim_manipulator_; }
    /// Moho's CCollisionManipulator::ManipulatorUpdate, once the pose has
    /// moved: each enabled collision detector's watched bones that crossed
    /// their line this tick, told to the script as
    /// OnAnimCollision / OnAnimTerrainCollision / OnNotAnimTerrainCollision
    /// (bone name, x, y, z): the bone in the unit's frame, or in the world
    /// for the terrain's two.
    void check_collision_detectors(lua_State* L);
    /// Turn the builder arms to `at`, or back with none; Moho's mobile build
    /// task calls OnPrepareArmToBuild as an arm takes its site
    void aim_builder_arms(const Vector3* at, lua_State* L);
    /// At `target`'s bone -1, as Moho's CUnitRepairTask and CUnitCaptureTask do; FAF's exe
    /// moves only target_point(-1).
    void aim_builder_arms_at(const Unit& target, lua_State* L);
    /// Moho's IAiBuilder on-target latch: what its builder arms last said,
    /// true for a unit without one.
    bool builder_on_target() const { return builder_on_target_; }
    void set_builder_on_target(bool b) { builder_on_target_ = b; }
    void destroy_all_manipulators();
    const std::vector<std::unique_ptr<Manipulator>>& manipulators() const { return manipulators_; }

    /// A bone's model-space transform in the unit's pose: the bind pose as
    /// its manipulators leave it (animators, aim controllers, rotators,
    /// sliders, in precedence order), recomputed each tick after they move.
    BonePose bone_pose(i32 bone) const;
    /// A bone's world position in the sim pose (the unit's position if the
    /// bone doesn't exist).
    Vector3 bone_world_position(i32 bone) const;
    /// The way a bone faces in the world (its +Z, as a muzzle fires): the
    /// unit's facing if the bone doesn't exist.
    Vector3 bone_world_forward(i32 bone) const;
    /// Where `local`, a point in a bone's frame (in world units), is in the
    /// world as the sim poses it: an effect's offset from its bone (the
    /// unit's own frame if the bone doesn't exist).
    Vector3 bone_world_point(i32 bone, const Vector3& local) const;
    /// A bone's rotation in the world as the sim poses it (the unit's own if
    /// the bone doesn't exist).
    Quaternion bone_world_rotation(i32 bone) const;
    /// Where an entity attached to a bone of ours sits before its parent
    /// offset (Moho's Unit::GetBoneWorldTransform, M211k): the bone's world
    /// place and turn as the sim poses it; for bone -1 half our height above
    /// our position, for one we haven't our position.
    BonePose bone_world_transform(i32 bone) const override;
    /// Its blueprint's AI.TargetBones: the points weapons aim at on it
    /// (Moho's target points). How many it has.
    i32 target_point_count() const;
    /// Where target point `index` is in the world (Moho's
    /// Unit::GetTargetPoint): its bone, the last for an index past them;
    /// for -1, or one with no bone in the mesh, its centre, half its
    /// height up. On FAF's data, -1's is its collision box's centre.
    Vector3 target_point(i32 index) const;
    /// One of its target points at random (Moho's Unit::PickTargetPoint):
    /// -1, drawing nothing, with none.
    i32 pick_target_point(SimRandom& rng) const;
    /// One of its target points above `water` (`above`), or below it, at
    /// random: Moho's PickTargetPointAboveWater / BelowWater. `out` is -1
    /// with none. Returns whether there is one; with no target points,
    /// whether the unit itself is above the water (at or below it). With
    /// no `rng` it only answers, drawing nothing.
    bool pick_target_point_by_water(SimRandom* rng, f32 water, bool above, i32& out) const;
    /// Free every manipulator, first detaching their Lua tables (see
    /// Manipulator::lua_table_ref). Called when the unit leaves the sim.
    /// A Script order's Lua task (Moho's CUnitScriptTask, M206w): whether one
    /// runs, and its end -- OnDestroy runs and its object goes -- when its
    /// order is gone, done, or the unit dies or is destroyed.
    bool has_script_task() const {
        return structure_cold_ && structure_cold_->script_task.object_ref >= 0;
    }
    u32 script_task_serial() const {
        return structure_cold_ ? structure_cold_->script_task.serial : 0u;
    }
    void end_script_task(lua_State* L);
    /// The last AI result a task of the unit's gave (SetAIResult; 0 unknown).
    i32 script_task_result() const { return script_task_result_; }
    void set_script_task_result(i32 result) { script_task_result_ = result; }

    void release_manipulators(lua_State* L);
    /// Detach the weapons' Lua tables (null _c_object and _c_unit) and drop
    /// every Lua ref the weapons and the on-given callbacks hold. Idempotent;
    /// runs however the unit leaves the sim (entity_Destroy or C++ removal),
    /// each table's script OnDestroy first unless `run_on_destroy` is false.
    void release_weapon_scripts(lua_State* L, bool run_on_destroy = true);
    /// Hand a teleport to the script (OnTeleportUnit(self, location,
    /// orientation)); false if the unit's class has no handler.
    bool call_on_teleport_unit(lua_State* L, const Vector3& location);

    // Intel system (fixed-array hot storage + lazy custom fallback + lazy map view)
    bool is_intel_enabled(UnitIntelType type) const {
        return (intel_enabled_mask_ & static_cast<u16>(1u << static_cast<u8>(type))) != 0;
    }
    bool is_intel_enabled(std::string_view type) const;
    /// Its jammer (Intel.JammerBlips and JamRadius; M215e): the fake blips
    /// it gives each enemy army that senses it while its Jammer intel is on,
    /// and how far from it they fall.
    u32 jammer_blips() const { return jammer_blips_; }
    f32 jam_radius_min() const { return jam_radius_min_; }
    f32 jam_radius_max() const { return jam_radius_max_; }
    void set_jammer(u32 blips, f32 radius_min, f32 radius_max) {
        const bool had = jammer_blips_ > 0;
        jammer_blips_ = blips;
        jam_radius_min_ = radius_min;
        jam_radius_max_ = radius_max;
        if (had != (blips > 0)) {
            note_jammer_changed();
        }
    }
    f32 get_intel_radius(UnitIntelType type) const {
        const auto idx = static_cast<size_t>(type);
        return (intel_present_mask_ & static_cast<u16>(1u << idx)) != 0 ? intel_radii_[idx] : 0.0f;
    }
    f32 get_intel_radius(std::string_view type) const;
    /// InitIntel: give the unit this intel, a new handle, off until
    /// EnableIntel (Moho).
    void init_intel(std::string_view type, f32 radius);
    /// Register intel the unit has (from its blueprint), switched off until
    /// the script enables it. Leaves intel the unit already has untouched.
    void add_intel(std::string_view type, f32 radius);
    /// EnableIntel: a no-op for intel the unit doesn't have, as in Moho.
    void enable_intel(std::string_view type);
    void disable_intel(std::string_view type);
    /// Disable all enabled maintenance-gated intel types in a single bitmask op.
    bool disable_maintenance_intel();
    void set_intel_radius(std::string_view type, f32 radius);
    u16 intel_present_mask() const { return intel_present_mask_; }
    u16 intel_enabled_mask() const { return intel_enabled_mask_; }
    const std::array<f32, kUnitIntelCount>& intel_radii() const { return intel_radii_; }
    const std::unordered_map<std::string, IntelState>& intel_states() const;

    // Inline painted intel handles (avoids SimState::painted_intel_ map lookups for live units).
    bool has_painted_intel() const { return has_painted_intel_; }
    void set_has_painted_intel(bool on) { has_painted_intel_ = on; }
    PaintedIntel& painted_intel() { return painted_intel_; }
    const PaintedIntel& painted_intel() const { return painted_intel_; }
    void clear_painted_intel() {
        has_painted_intel_ = false;
        painted_intel_ = PaintedIntel{};
        painted_enabled_mask_ = 0;
        intel_dirty_ = true;
    }
    u8 painted_enabled_mask() const { return painted_enabled_mask_; }
    void set_painted_enabled_mask(u8 mask) { painted_enabled_mask_ = mask; }
    bool intel_dirty() const { return intel_dirty_; }
    void clear_intel_dirty() { intel_dirty_ = false; }

    /// Moho's Unit::mReconBlips.
    std::vector<EntityId>& recon_blips() { return recon_blips_; }
    const std::vector<EntityId>& recon_blips() const { return recon_blips_; }


    // Transient recon masks mirrored from SimState::prev_entity_vis_ / los_ever_
    // (rebuilt on StateIO::load in SimState::build_intel_grids()).
    // Full 4-bit/army snapshot (vision=1, radar=2, sonar=4, omni=8) packed inline for 32 armies.
    u32 recon_any_mask() const { return recon_any_mask_; }
    u32 recon_omni_mask() const { return recon_omni_mask_; }
    u32 los_ever_mask() const { return los_ever_mask_; }
    u8 recon_vis_bits(u32 army) const {
        if (army >= 32) return 0;
        return static_cast<u8>((recon_vis_[army >> 4] >> ((army & 15u) << 2)) & 0xFu);
    }
    bool has_any_recon_vis() const { return (recon_vis_[0] | recon_vis_[1]) != 0; }
    void clear_recon_vis() { recon_vis_ = {0, 0}; }
    void set_recon_vis_bits(u32 army, u8 bits) {
        if (army >= 32) return;
        const size_t w = army >> 4;
        const u32 sh = (army & 15u) << 2;
        const u64 mask = u64{0xFu} << sh;
        recon_vis_[w] = (recon_vis_[w] & ~mask) | (static_cast<u64>(bits & 0xFu) << sh);
        set_recon_army_state(army, (bits & 0xFu) != 0, (bits & 0x8u) != 0);
    }
    void set_recon_masks(u32 any_mask, u32 omni_mask, u32 los_ever_mask) {
        const bool changed = recon_any_mask_ != any_mask || recon_omni_mask_ != omni_mask ||
                             los_ever_mask_ != los_ever_mask;
        recon_any_mask_ = any_mask;
        recon_omni_mask_ = omni_mask;
        los_ever_mask_ = los_ever_mask;
        if (changed) note_target_world_changed();
    }
    void set_recon_army_state(u32 army, bool any, bool omni) {
        if (army >= 32) return;
        const u32 bit = u32{1} << army;
        const u32 prev_any = recon_any_mask_;
        const u32 prev_omni = recon_omni_mask_;
        if (any) recon_any_mask_ |= bit;
        else recon_any_mask_ &= ~bit;
        if (omni) recon_omni_mask_ |= bit;
        else recon_omni_mask_ &= ~bit;
        if (recon_any_mask_ != prev_any || recon_omni_mask_ != prev_omni) {
            note_target_world_changed();
        }
    }
    void set_los_ever_army(u32 army, bool seen) {
        if (army >= 32) return;
        const u32 bit = u32{1} << army;
        const u32 prev = los_ever_mask_;
        if (seen) los_ever_mask_ |= bit;
        else los_ever_mask_ &= ~bit;
        if (los_ever_mask_ != prev) note_target_world_changed();
    }

    // Transient 16u per-army targeting-grid handle (owned by EntityRegistry).
    i32 target_grid_cell() const { return target_grid_cell_; }
    u32 target_grid_slot() const { return target_grid_slot_; }
    u8 target_grid_army_slot() const { return target_grid_army_slot_; }
    void set_target_grid_handle(i32 cell, u32 slot, u8 army_slot) const {
        target_grid_cell_ = cell;
        target_grid_slot_ = slot;
        target_grid_army_slot_ = army_slot;
    }
    void set_target_grid_slot(u32 slot) const { target_grid_slot_ = slot; }

    // Adjacency system
    /// Adjacent structures in id order: their callbacks fire in this order.
    const std::set<EntityId>& adjacent_unit_ids() const {
        static const std::set<EntityId> kEmpty;
        return structure_cold_ ? structure_cold_->adjacent_unit_ids : kEmpty;
    }
    void add_adjacent(EntityId id) { ensure_structure_cold().adjacent_unit_ids.insert(id); }
    void remove_adjacent(EntityId id) {
        if (structure_cold_) structure_cold_->adjacent_unit_ids.erase(id);
    }
    void clear_adjacents() {
        if (structure_cold_) structure_cold_->adjacent_unit_ids.clear();
    }

    f32 skirt_size_x() const { return skirt_size_x_; }
    f32 skirt_size_z() const { return skirt_size_z_; }
    f32 skirt_offset_x() const { return skirt_offset_x_; }
    f32 skirt_offset_z() const { return skirt_offset_z_; }
    void set_skirt(f32 sx, f32 sz, f32 ox, f32 oz) {
        skirt_size_x_ = sx; skirt_size_z_ = sz;
        skirt_offset_x_ = ox; skirt_offset_z_ = oz;
        note_skirt_changed();
    }

    /// Moho's Unit::CollectAllOverlapping.
    std::vector<EntityId> overlapping_structures(SimState& sim) const;
    void fire_adjacency_callbacks(SimState& sim, lua_State* L);

    /// Whether this unit's place has been taken by a replacement of another
    /// army (ChangeUnitArmy, M206v): its Destroy is a hand-over, not a loss.
    bool transferred() const { return transferred_; }
    void set_transferred() { transferred_ = true; }

    // OnUnitBuilt callback system (for factory production notification)
    struct UnitBuiltCallback {
        int func_ref;
        int cat_ref;
    };
    void add_on_unit_built_callback(int func_ref, int cat_ref) {
        ensure_structure_cold().on_unit_built_callbacks.push_back({func_ref, cat_ref});
    }
    void fire_on_unit_built_callbacks(lua_State* L, Entity* built_unit);
    void clear_on_unit_built_callbacks(lua_State* L);

private:
    const Weapon* slaved_weapon(const EntityRegistry& registry, Vector3& at) const;
    bool track_slaved_arc(const Weapon& slaved, const Vector3& at);
    f32 steering_turn_rate() const;
    bool steer_toward(const Vector3& aim, bool turn);
    Vector3 attack_angle_aim(const Vector3& target) const;
    void call_on_reclaimed(EntityId target_id, EntityRegistry& registry, lua_State* L);
    void run_on_reclaimed(Entity& target, lua_State* L);
    /// Ask for this tick's step along the navigator's path, no faster than
    /// `speed_cap` if set (a formation keeping its slowest unit's pace). True
    /// while the move goes on, as the last motion step left it.
    bool nav_update(f32 speed_cap = 0);
    /// A tick of a walk step_aside began, its orders run (build_site_units.cpp).
    void keep_stepping_aside();
    /// Moho's mobile build task, its frame not yet made (TASKSTATE_Processing):
    /// with units on the footprint of `cmd`'s site (Sim::LocationIsFree), its
    /// army's resting ones are sent off (SIM_TryToBuild) and the build waits
    /// kSiteRetryTicks to look again. Whether it waits (build_site_units.cpp).
    bool units_on_site(UnitCommand& cmd, SimContext& ctx);
    /// Moho's CFactoryBuildTask, its unit not yet made (TASKSTATE_Preparing):
    /// with idle units on its own footprint, its army's idle ones are sent off
    /// and it looks again kSiteRetryTicks later, for as long as it takes.
    /// Whether it waits (build_site_units.cpp).
    bool units_on_pad(UnitCommand& cmd, SimContext& ctx);
    bool nav_step(f64 dt, const map::Terrain* terrain);
    void set_course(const AirCourse& course);
    /// Moho's one CalcMove* a tick: the course its orders set, else its navigator's step.
    bool step_course(f64 dt, SimContext& ctx);
    /// Moho's CAiNavigatorAir::AbortMove for an aircraft.
    void stop_air();
    /// CUnitMoveTask's constructor works the speed-through flag out: for an aircraft here, for a
    /// ground unit in set_path_goal.
    void air_move_task_made() {
        if (is_air_unit()) {
            update_speed_through();
        }
    }
    /// CUnitGuardTask::UpdateGuardFollowMoveGoal for a flier flown by a course or held: the flag
    /// is worked out unless its cell is within the goal's (IsOwnerCellInsideGoalBounds).
    void follow_goal_set(const Vector3& goal);
    /// CUnitMotion::SetTarget on an aircraft: its vertical states cleared, its landing given up.
    void drop_landing_for_goal(SimState* sim);
    /// Walk toward work out of reach (the goal set when the order sent the
    /// unit): nav_update, first asking again for a path the pathfinder put
    /// off (the navigator keeps a throttled request without retrying it).
    /// True until the unit gets there.
    bool approach_update(SimContext& ctx, f32 speed_cap = 0);
    /// Where work on `site` (a skirt of the given size) is done from: the
    /// place nearest the site clear of its skirt grown by a cell, else the
    /// point toward the unit where its own cell clears it.
    Vector3 build_place(const Vector3& site, f32 skirt_x, f32 skirt_z, SimContext& ctx) const;
    Vector3 build_place(const Vector3& site, const StructureSite& skirt, SimContext& ctx) const;
    /// Where a reclaim of `target` is done from: Moho's CUnitReclaimTask
    /// takes the place nearest the unit whose cell doesn't touch the
    /// target's cells (PrepareMove(1)), else the target's position.
    Vector3 reclaim_place(const Entity& target, SimContext& ctx) const;
    Vector3 reclaim_place(const Vector3& at, f32 footprint_x, f32 footprint_z,
                          SimContext& ctx) const;
    /// CUnitRepairTask's place: nearest the unit clear of `target`'s skirt
    /// grown by a cell (PrepareMove(1)).
    Vector3 repair_place(const Unit& target, SimContext& ctx) const;
    /// CUnitCaptureTask's place: nearest the unit clear of `target`'s skirt
    /// (PrepareMove(1)); an AIR unit's is the target's position.
    Vector3 capture_place(const Unit& target, SimContext& ctx) const;
    /// Where a guard of `ward` stands: the place nearest it clear of its skirt
    /// (Moho's EnsureReservedGuardMoveAnchorPosition); with none bound, the place nearest the
    /// nearest of its queue's Guard targets (ResolveRebuilderGuardQueueAnchorPosition).
    Vector3 guard_anchor_place(const Unit* ward, SimContext& ctx) const;
    /// Whether a guard of `guarded` (null: of a point) has such a place: an ENGINEER of the
    /// unit it guards, a REBUILDER of anything else.
    bool guard_takes_place(const Unit* guarded) const;
    /// The place of guard order `cmd`, found and reserved once.
    const Vector3& guard_place(UnitCommand& cmd, const Unit* guarded, SimContext& ctx);
    void leave_guard_place(UnitCommand& cmd, SimState* sim);
    /// Moho's CUnitGuardTask::UpdateGuardFollowMoveGoal, for a guard with a place or of a point.
    void set_guard_goal(UnitCommand& cmd, const Unit* guarded, SimContext& ctx);
    void walk_to_guard_place(UnitCommand& cmd, const Unit* guarded, SimContext& ctx);
    /// An order that walked toward its target lets the navigator go when it
    /// ends before it got there (its target gone, taken or whole): Moho's
    /// task ends its move with it, so the unit isn't left Moving.
    void end_approach(const UnitCommand& cmd) {
        if (cmd.approached) abort_move();
    }
    /// `cmd`, order `id` as its step began, is done: it goes, unless a script took it away
    /// already (still_heads) -- what heads the queue then is not its to remove.
    void finish_order(const UnitCommand& cmd, u32 id) {
        if (still_heads(cmd, id)) command_queue_.pop_front();
    }
    /// An order ending before its tick's move (its target gone) lets go of
    /// the move it was making, if any: the head order's is the only one.
    void release_navigator() {
        if (navigator_.busy()) abort_move();
    }
    /// ~CUnitAttackTargetTask: its navigator's AbortMove, busy or not.
    void end_attack_task() {
        if (is_mobile()) {
            abort_move();
        }
    }

    void take_attached_step(f64 dt, SimContext& ctx);
    /// CUnitMotion::MotionTick's Attached state.
    bool take_holder_layer(SimContext& ctx);
    void stay_aboard(f64 dt, SimContext& ctx);
    /// Run orders from the head of the queue until one holds (unit_orders.cpp).
    bool tick_orders(f64 dt, SimContext& ctx, f32 econ_eff);
    /// An order's first run (on a patrol, each leg's): what Moho's task
    /// does as it is made. A Move, Patrol, Guard or Attack drops the weapons'
    /// targets of an immobile NeedUnpack unit, so its weapon packs up and
    /// the unit can go.
    void begin_order(UnitCommand& cmd, SimContext& ctx);
    /// Moho's move task's goal for a factory-issued move (see begin_order):
    /// `dest` moved to a place the unit fits that no unit stands on or has
    /// reserved, which the order then reserves.
    void settle_factory_move(UnitCommand& cmd, Vector3 dest, SimContext& ctx);
    /// The unit's place in its order's formation, or a FormAttack's slot about its target.
    /// `under_way`: the order was moved with the formation formed.
    void take_formation_place(UnitCommand& cmd, SimContext& ctx, bool under_way);
    Vector3 move_goal(UnitCommand& cmd, SimContext& ctx);
    bool guard_walks_up(const UnitCommand& cmd, const Unit& ward) const;
    /// Moho's move task's goal for an aircraft's move onto the land layer
    /// (ShouldRecentreOnGoalCell): `goal`'s cell centre, settled as a factory
    /// move's and reserved for the order until end_land_goal.
    Vector3 land_goal(const Vector3& goal, SimContext& ctx);
    /// ~CUnitMoveTask: the reservation goes; with `forget`, the goal too.
    void end_land_goal(SimState* sim, bool forget);
    /// Flies to land_goal(goal); true once there.
    bool reach_land_goal(const Vector3& goal, SimContext& ctx);
    /// Moho's CAiAttackerImpl::SetDesiredTarget: every weapon drops its
    /// target and looks again at once, and one that needs prep (NeedPrep)
    /// hears OnGotTarget. False when a script took the unit or the order.
    bool engage(UnitCommand& cmd, lua_State* L);
    /// Moho's ~CUnitAttackTargetTask: once the attack order whose task ran
    /// is gone from the head of the queue (done, cleared or replaced), the
    /// attacker stops. False when a script took the unit.
    bool end_gone_attack(lua_State* L);
    /// ~CUnitFireAtTask, once the launch order whose task runs no longer heads the queue.
    void end_gone_fire_at();
    /// The attack order a weapon's search asked for (request_auto_attack),
    /// issued now to this unit alone, its queue cleared.
    void issue_auto_attack(Weapon& weapon, EntityId target_id, SimContext& ctx);
    /// Fuel, the layer, the step its orders asked for, coasting.
    bool motion_tick(f64 dt, SimContext& ctx);
    /// CUnitMotion::CalcMoveCommon off its valid layers.
    void stand_off_layer(const EntityRegistry& registry);
    /// Moho's CUnitMotion::UpdateCurrentLayer starting a shore crossing:
    /// from where it stands to `to`, facing `to_facing`.
    void begin_layer_transition(const Vector3& to, const Quaternion& to_facing);
    /// Moho's CUnitMotion::TransitionBetweenLayers: one tick of the blend.
    void transition_between_layers();
    void take_step(f64 dt, SimContext& ctx, bool known_stationary = false);
    void take_dead_step(f64 dt, SimContext& ctx);
    /// The step of a living unit that falls: Moho's MotionTick in UMS_Ballistic, with no move of
    /// its own (CalcMoveBallistic).
    void take_falling_step(f64 dt, SimContext& ctx);
    /// CalcMoveLand, CalcMoveHover or CalcMoveWater of a dead unit, none of them with
    /// CalcMoveCommon's move, then MoveTo.
    void step_dead_on_surface(const map::Terrain* terrain, SimRandom& random, lua_State* L,
                              const SimState* sim);
    OrderStep retry_build(u32 order_id, EntityRegistry& registry, lua_State* L);
    void drop_rebuild();
    bool tick_silo(SimContext& ctx) {
        if (is_being_built_ || (!silo_ && !auto_mode_)) return false;
        return tick_silo_impl(ctx);
    }
    bool tick_silo_impl(SimContext& ctx);
    bool take_grant(EconRequest& request, const SimContext& ctx);
    void tick_upkeep(f64 dt, SimContext& ctx);
    void end_silo_assist(lua_State* L, EntityRegistry& registry);
    void tend_unfinished(SimContext& ctx);
    void decay(lua_State* L);
    /// Moho's Unit::Materialize: `step` more of it built, its health with it.
    /// Unfinished, a step forward first brings it level with its health (which
    /// starts at 1, so a step smaller than that hit point's share lifts it to
    /// the share); a step back (decay, reclaim) takes off just the step.
    void materialize(f32 step);

    // The order handlers (unit_orders.cpp), one per kind of order.
    OrderStep run_order(UnitCommand& cmd, f64 dt, SimContext& ctx, f32 econ_eff);
    OrderStep order_stop(lua_State* L);
    OrderStep order_move(UnitCommand& cmd, SimContext& ctx);
    /// A move task's tick, to `goal`: the order ends once its unit is there.
    OrderStep order_move_to(UnitCommand& cmd, const Vector3& goal, SimContext& ctx);
    /// Close to the best weapon's range of the target, and stay on it.
    OrderStep order_attack(UnitCommand& cmd, SimContext& ctx);
    /// An Attack with no target unit: at a point on the ground.
    OrderStep order_attack_ground(UnitCommand& cmd, SimContext& ctx);
    /// `behind`: the unit still behind the lost target, if any.
    OrderStep order_attack_lost(UnitCommand& cmd, const Unit* behind, const ReconBlip* blip,
                                bool mobile_target, const Weapon* task_weapon, SimContext& ctx);
    /// CAiTarget::GetTargetPosGun for an attack's target, while it has one.
    std::optional<Vector3> attack_aim(const UnitCommand& cmd, const SimContext& ctx) const;
    /// The attack task's back-off from a target too close (TaskTick's Starting state).
    void back_off(UnitCommand& cmd, const Entity& target, SimContext& ctx);
    /// CUnitAttackTargetTask::SetWeaponGoal
    void set_weapon_goal(const Weapon& weapon, f32 x, f32 z, f32 y, SimContext& ctx);
    bool attack_completes(UnitCommand& cmd, bool taken, SimContext& ctx);
    void face_attacked(UnitCommand& cmd, const Vector3& at);
    /// Reach the site, start the structure, build it.
    OrderStep order_build_mobile(UnitCommand& cmd, f64 dt, SimContext& ctx, f32 econ_eff);
    /// A factory's build, or an upgrade: started where the unit stands.
    OrderStep order_build_in_place(UnitCommand& cmd, f64 dt, SimContext& ctx, f32 econ_eff);
    /// A finished factory build order's end: to the back of a repeating
    /// queue, else out of it.
    OrderStep end_factory_build_order(UnitCommand& cmd);
    /// A sacrifice's donation to `target` (Moho's CUnitSacrificeTask).
    void donate_sacrifice(Unit& target, lua_State* L);
    void destroy_through_script(EntityRegistry& registry, lua_State* L);
    /// Whether a factory whose unit is built still holds for the roll-off,
    /// counting `wait` down (see the definition).
    bool holds_for_rolloff(i32& wait) const;
    /// Whether a task the unit cap or a pause stopped still waits, counting
    /// its task_wait down (it tries again once that runs out).
    static bool waits_out_task(UnitCommand& cmd);
    /// Moho's CFactoryBuildTask::Execute ends unfinished once its command is
    /// gone, deleted in the Sync after it left every queue.
    static bool lost_work(const UnitCommand& cmd, const SimContext& ctx);
    /// Whether the unit is paused, `cmd` then waiting kTaskRetryTicks.
    bool waits_paused(UnitCommand& cmd) const;
    /// A build its army's unit cap stopped, or a mobile one whose unit couldn't be
    /// made: the order `command_id` (if still at the head -- scripts ran) waits
    /// kTaskRetryTicks.
    OrderStep hold_for_unit_cap(u32 command_id);
    /// A leg of Moho's CUnitPatrolTask; done, the order goes to the back, or ends.
    OrderStep order_patrol(UnitCommand& cmd, SimContext& ctx);
    bool patrol_leg_reached(const UnitCommand& cmd, const EntityRegistry& registry) const;
    /// An enemy a patrol on leg `cmd` breaks off to attack (Moho's
    /// CUnitPatrolTask::FindTarget), or null: one of those about it at its weapons' last look.
    Entity* find_patrol_target(const UnitCommand& cmd, SimContext& ctx);
    Entity* best_near_enemy(const UnitCommand& cmd, const Weapon& weapon, const SimState& sim,
                            const EntityRegistry& registry) const;
    /// Whether a guard of `guarded` (null: of a point) takes on enemies.
    bool guard_reacts(const Unit* guarded) const;
    /// Whether Moho's guard task of `guarded` returns 7, not 1: its constructor
    /// set neither mDisableReactionState nor mDisableBestEnemySearch.
    bool guard_sleeps(const Unit* guarded) const;
    /// Moho's RefreshGuardedUnitFromTarget: a REBUILDER binds no structure it guards.
    bool guard_binds(const Unit& ward) const;
    /// The ends CUnitGuardTask::Execute looks for in a ward it binds, at the top of each run.
    bool guard_ends_with(const Unit& ward) const;
    /// Whether a build its Guard took from the guarded factory is under way or waits to start.
    bool guard_build_out() const;
    /// What it guards if it binds it, else null.
    const Unit* bound_ward(const Unit* guarded) const;
    /// Moho's CUnitGuardTask::ResolveGuardReferencePosition.
    Vector3 guard_point_place(UnitCommand& cmd, SimContext& ctx);
    /// A guard's fight (Moho's guard task, GetBestEnemy and its Starting
    /// state): going home after one, or, every 6 ticks, an enemy within its
    /// GuardScanRadius taken on as an Attack ahead of the guard. The step,
    /// or nothing while the guard goes on as before. `ref` is what it
    /// guards: the guarded unit's position, or the point.
    std::optional<OrderStep> guard_engage(UnitCommand& cmd, const Unit* guarded, const Vector3& ref,
                                          SimContext& ctx, bool& looks, bool task_out = false);
    /// Moho's CUnitGuardTask::GetBestEnemy and SetEnemy.
    std::optional<OrderStep> guard_look(UnitCommand& cmd, const Unit* guarded, const Vector3& ref,
                                        SimContext& ctx);
    /// Moho's CUnitGuardTask's Processing state, after GetBestEnemy.
    std::optional<OrderStep> guard_runs(UnitCommand& cmd, Unit& ward, SimContext& ctx);
    /// Moho's CUnitGuardTask constructor's flag.
    bool guard_ward_unfinished(const UnitCommand& cmd, EntityRegistry& registry) const;
    /// Moho's CUnitGuardTask::ShouldAbortGuardForBuilderContext.
    bool guard_ends_for_builder(const UnitCommand& cmd, Unit* ward, SimContext& ctx);
    bool guard_finds_work(Unit* ward, const Vector3& point, SimContext& ctx);
    /// Moho's CUnitGuardTask::ResolveGuardedReclaimFocusEntity.
    Entity* guard_reclaim_target(const Unit& ward, const SimContext& ctx) const;
    /// Moho's CUnitGuardTask::TryResolveGuardBuildBlueprint.
    const UnitCommand* guard_build_to_take_up(const Unit& ward, SimContext& ctx) const;
    /// The next structure its guard rebuilds (Moho's BuilderGetNextRebuildStructure), taken
    /// off rebuilds(): the oldest whose site the fallen one has left. One no Guard of its
    /// queue names any more is dropped.
    std::optional<Rebuild> next_rebuild(const EntityRegistry& registry);
    /// Whether one of its Guard orders names `blueprint_id` at `at`.
    bool guards_structure(const std::string& blueprint_id, const Vector3& at) const;
    /// Moho's CUnitGuardTask::DispatchMobileBuildTask: a build of its own for what it is to
    /// rebuild, or for what `ward` (null: a point) builds. Nothing without either.
    std::optional<OrderStep> take_up_guard_build(UnitCommand& cmd, const Unit* ward,
                                                 SimContext& ctx);
    void hand_out_guard_task(UnitCommand& cmd, const Unit* ward, UnitCommand task);
    /// Moho's CUnitGuardTask::SelectAssistOrCaptureCandidateUnit.
    Unit* guard_assist_candidate(Unit& ward, SimContext& ctx) const;
    /// Moho's CUnitGuardTask::SelectAssistOrCaptureCandidateUnit.
    Unit* guard_point_candidate(const Vector3& point, SimContext& ctx) const;
    /// Moho's CUnitGuardTask::DispatchAssistOrCaptureTask.
    bool guard_dispatch(UnitCommand& cmd, const Unit* ward, Unit& help, SimContext& ctx);
    OrderStep end_guard();
    /// A Guard of a point: go there, and take on enemies near it.
    OrderStep order_guard_point(UnitCommand& cmd, SimContext& ctx);
    /// Head for `goal`, setting a new path only when it moved by a unit.
    void walk_to(const Vector3& goal, SimContext& ctx);
    /// Moho's FindBestEnemy with the unit's primary weapon: of `candidates`
    /// (in id order), the enemy within `range` (XZ) of the unit it takes on
    /// first, or null (unit_patrol.cpp).
    Entity* best_enemy(const std::vector<Entity*>& candidates, f32 range, SimContext& ctx,
                       bool may_target_checked = false);
    /// An enemy its scans leave alone (Moho's IsTargetExempt): the target of
    /// a reclaim or capture in its queue, or a unit its army's engineers are
    /// capturing.
    bool target_exempt(const Unit& enemy, const EntityRegistry& registry) const;
    /// What a patrolling PATROLHELPER breaks off to reclaim or repair
    /// (Moho's EvaluatePatrolReclaimAttack), or null.
    Entity* find_patrol_work(const UnitCommand& cmd, SimContext& ctx);
    OrderStep order_reclaim(UnitCommand& cmd, f64 dt, SimContext& ctx);
    OrderStep reclaim_work(UnitCommand& cmd, SimContext& ctx);
    OrderStep order_repair(UnitCommand& cmd, f64 dt, SimContext& ctx, f32 econ_eff);
    OrderStep order_capture(UnitCommand& cmd, f64 dt, SimContext& ctx);
    /// A repair of a unit under construction (Moho's repair task builds it):
    /// it builds alongside any builder, and completes it if it gets there
    /// first.
    OrderStep order_repair_construction(UnitCommand& cmd, f64 dt, SimContext& ctx, f32 econ_eff,
                                        Unit& target, bool arrives);
    /// `arrives`: the repair order's step that found its target in reach.
    void aim_at_repair(const Unit& target, bool arrives, lua_State* L);
    /// The factory building `target`, or `target` itself.
    static const Unit* building_factory(const Unit& target, EntityRegistry& registry);
    static Unit* guard_repair_target(Unit& target, EntityRegistry& registry);
    /// Moho's CUnitRepairTask with isSilo.
    OrderStep order_silo_assist(UnitCommand& cmd, f64 dt, SimContext& ctx, f32 econ_eff, Unit& silo,
                                bool arrives);
    OrderStep order_guard(UnitCommand& cmd, f64 dt, SimContext& ctx, f32 econ_eff);
    /// A factory guarding a factory takes work from its queue (Moho's guard
    /// task for an immobile FACTORY, TryDispatchFactoryOrUpgradeFromGuardQueues).
    OrderStep guard_factory_queue(UnitCommand& cmd, Unit& target_unit, f64 dt, SimContext& ctx,
                                  f32 econ_eff);
    /// A tick of the build a factory guarding a factory has taken up; nullopt when it has none.
    std::optional<OrderStep> guard_factory_build(UnitCommand& cmd, f64 dt, SimContext& ctx,
                                                 f32 econ_eff);
    /// Moho's CUnitGuardTask::Execute with its bound ward gone: the task above it runs to its end,
    /// and the guard ends at its next run.
    OrderStep guard_outlives_ward(UnitCommand& cmd, bool walked_up, f64 dt, SimContext& ctx,
                                  f32 econ_eff);
    /// Moho's CUnitGuardTask::ResolveGuardCommandSourceUnit from `ward` on; null where it gives
    /// this factory.
    Unit* guard_work_source(Unit& ward, const EntityRegistry& registry) const;
    OrderStep start_assist_build(UnitCommand& cmd, SimContext& ctx);
    /// A guard's move after its help this tick (Moho's CUnitGuardTask). A
    /// hovering aircraft flies as a winged one, never hanging still
    /// (flies_winged_on_guard): to `winged_goal` when its help set one, else
    /// round the wreck or unit it reclaims or captures (which don't make it
    /// hover), else round `target`. Any other unit not `working` follows: to
    /// its place, if it has one (set_guard_goal); else it stays put within 10
    /// and past that comes back to just clear of `target`. Never ends: Hold.
    OrderStep guard_follow(UnitCommand& cmd, const Unit& target, bool working,
                           const std::optional<Vector3>& winged_goal, SimContext& ctx);
    /// A guard order ends: a factory's assisted build (M206h) is cancelled,
    /// as a factory's build is when its order goes; an assist just stops.
    void end_guard_build(EntityRegistry& registry, lua_State* L);
    /// The unit this factory just finished takes the rally orders of
    /// `rally_id` (itself, or the factory it built the unit for); Moho's
    /// CFactoryBuildTask::InheritQueuedCommandsTo.
    void hand_over_rally_orders(EntityId built_id, EntityId rally_id, SimContext& ctx);
    /// A submarine dives or surfaces.
    OrderStep order_dive(lua_State* L);
    /// Set off down (Water to Sub) or up (Sub to Water): the layer changes
    /// when the sub gets there (Moho's SetNewTargetLayer).
    void start_dive(lua_State* L);
    void start_surfacing(lua_State* L);
    /// A tick of a dive or surfacing, stationary or not (Moho's
    /// HandleDivingAndSurfacing), and a sub held at its depth; then a unit on the
    /// water leans into its dive (SnapToWater).
    void tick_dive(const map::Terrain* terrain, lua_State* L, bool moved, bool normalize);
    bool left_raised_platform() const;
    /// Moho's CUnitMotion::SnapToWater; steps its rock and its lean.
    GroundStance snap_to_water(const map::Terrain& terrain, f32 x, f32 z, const Quaternion& facing,
                               f32 diving_speed);
    /// An idle aircraft's landing (Moho's CUnitMotion landing phase):
    /// AutoLandTime after its orders ran out, near where it is, it finds a
    /// place (PrepareMove), reserves it and comes down onto it. True if it
    /// moved the aircraft.
    bool tick_idle_landing(f64 dt, SimContext& ctx, bool flown);
    /// faf-re CUnitMotion::MotionTick: CalcMoveAir every tick; CAiNavigatorAir::AbortMove target.
    void fly_unflown_tick(f64 dt, SimContext& ctx);
    void rest_air_body();
    /// A hovering aircraft at work circles it (Moho's ComputeAirControl: its
    /// focus while Building, Repairing, Reclaiming or Capturing).
    bool circles_its_work() const;
    /// Its circling this tick: round what it builds or repairs, or round
    /// where it stopped to reclaim or capture. True if it flew.
    bool tick_work_circling(f64 dt, SimContext& ctx, bool flown);
    /// A landed aircraft given an order goes back to the air.
    void take_off(SimContext& ctx);
    OrderStep order_enhance(UnitCommand& cmd, f64 dt, SimContext& ctx, f32 econ_eff);
    /// A Script order (M206w): its task made at the front of the queue, then
    /// its TaskTick each tick it asks for, its status deciding what follows.
    OrderStep order_script(UnitCommand& cmd, SimContext& ctx);
    /// Make `cmd`'s task: its class, its object, OnCreate(args). False if
    /// the scripts destroyed the unit.
    bool start_script_task(UnitCommand& cmd, lua_State* L);
    /// One TaskTick: its status (an error, or no number: done).
    int tick_script_task(lua_State* L);
    /// A load order (M206m, Moho's shared TransportLoadUnits): the transport
    /// it targets runs the pickup, and the units it carries call it.
    OrderStep order_transport_load(UnitCommand& cmd, SimContext& ctx);
    /// The transport's side (CUnitLoadUnits): slots for the units calling
    /// it, a flight to their centre, a low hover while they board.
    OrderStep order_transport_pickup(UnitCommand& cmd, SimContext& ctx);
    /// A unit's side (CUnitCallTransport): to its place, then a beam up. A
    /// load order calls its target; an AssistMove, the transport that took
    /// the unit.
    OrderStep order_call_transport(UnitCommand& cmd, SimContext& ctx);
    /// A reverse load: its transport loads it, its target calls the transport.
    OrderStep order_reverse_load(UnitCommand& cmd, SimContext& ctx);
    /// An air staging platform's side of a reverse load (Moho's CUnitLoadUnits).
    OrderStep order_staging_load(UnitCommand& cmd, SimContext& ctx);
    /// An aircraft's side of a reverse load onto an air staging platform (Moho's
    /// CUnitCallAirStagingPlatform).
    OrderStep order_call_staging(UnitCommand& cmd, SimContext& ctx);
    /// Whether Moho's command dispatch (IAiCommandDispatchImpl) makes a task
    /// for this unit's share of a reverse load.
    bool reverse_load_makes_task(const UnitCommand& cmd, EntityRegistry& registry) const;
    /// A pickup's start (CUnitLoadUnits::DoTask): slots for `wanted`, the
    /// largest first, and the flight to their centre (or, on the ground,
    /// the wait where it is). `announce_full`: the army's brain hears
    /// OnTransportFull when one has no room. False if a script destroyed
    /// the unit; pickup_ids_ empty when none got a slot.
    bool begin_pickup(const std::vector<Unit*>& wanted, bool announce_full, lua_State* L);
    /// The pickup under way: its flight, its descent to its hover height,
    /// its wait while the units board. Done: the wait is over, and the
    /// pickup finished.
    enum class PickupStep : u8 { Running, Done, Gone };
    PickupStep pickup_step(SimContext& ctx);
    /// End the pickup (~CUnitLoadUnits): slots of units that never came are given up, and unless
    /// it `completed` the units it gave a slot that aren't aboard stop.
    void finish_pickup(bool completed, lua_State* L);
    /// A transport at its drop (M206n, Moho's CUnitUnloadUnits): it comes
    /// down to its hover height, then sets down the cargo (`ids`, or all of
    /// it) whose footprint fits the ground under it; the rest stays aboard.
    /// True once it has set them down.
    bool unload_step(SimContext& ctx, const std::vector<EntityId>& ids);
    /// A beam up cut short (~CUnitCallTransport): the script is told it has stopped, and once it
    /// has risen the unit falls from where it is.
    void abandon_beam_up(const map::Terrain* terrain, lua_State* L);
    /// The states ~CUnitCallTransport clears: CallTransportPending (UNITSTATE_TransportLoading)
    /// and WaitingForTransport.
    bool holds_call_states() const;
    void end_call_states();
    /// end_work's part for the load, the call for a transport, the AssistMove and the teleport.
    void end_transport_tasks(SimContext& ctx);
    /// Hold still at `altitude` over the ground, climbing or sinking to it.
    void hold_altitude(f64 dt, const map::Terrain* terrain, f32 altitude);
    /// A transport down to its TransportHoverHeight as to a landing (Moho's
    /// ShouldHoverInsteadOfLand): MovingDown, then the Hover event. True there.
    bool hover_low(f64 dt, SimContext& ctx, const char* layer = "Land");
    /// Moho's CUnitMotion::ShouldHoverInsteadOfLand: a transport with a TransportHoverHeight
    /// that is loading or has cargo aboard.
    bool hovers_instead_of_landing() const;
    /// The torque it tumbles by as it falls, drawn from `random` for a body at `facing`.
    void draw_tumble(const BodyMass& mass, const Quaternion& facing, SimRandom& random);
    /// CalcMoveAir's dead aircraft: on the Air layer, Ballistic, its tumble drawn, one free fall
    /// step of its flight body under gravity, then its ground collision.
    void start_fall(const map::Terrain* terrain, SimRandom& random, lua_State* L,
                    const SimState* sim);
    /// CalcMoveBallistic: a tick's fall under gravity, turned by its tumble, to where it meets
    /// the ground or the water.
    void fall(const map::Terrain* terrain, lua_State* L, SimState* sim);
    /// (`from`: the state its script hears it was in, if not its last: "Attached")
    void set_motion_state(MotionState next, lua_State* L, const char* from = nullptr);
    /// Whether a unit that fell alive lives where it lands (CalcMoveBallistic): its footprint fits
    /// there (`from`, where its last step began), it is on the playable area, and it is upright.
    bool survives_landing(const Vector3& from, const map::Terrain* terrain,
                          const SimState& sim) const;
    /// A transport flies to the point and drops all its cargo.
    OrderStep order_transport_unload(UnitCommand& cmd, SimContext& ctx);
    /// Whether any of `ids` (none: any cargo at all) is aboard.
    bool cargo_aboard(const std::vector<EntityId>& ids) const;
    /// A transport's drop at `at` (CUnitUnloadUnits): it flies within 5 of
    /// it, then unload_step sets `ids` (or all of it) down. Done at once
    /// with none of them aboard.
    enum class UnloadStep : u8 { Holding, Done, Gone };
    UnloadStep unload_at(Vector3 at, const std::vector<EntityId>& ids, SimContext& ctx);
    /// An AssistMove (unit_assist_move.cpp; Moho's IAiCommandDispatchImpl
    /// arm for it): a transport carries the land units given it, and a land
    /// unit drives to the goal or boards the transport that takes it.
    OrderStep order_assist_move(UnitCommand& cmd, SimContext& ctx);
    /// A transport's (CUnitAssistMoveTask): it picks up the units that need a
    /// lift, sets them down at the goal, and goes on until none is left; then
    /// it goes to the goal, and the order ends.
    OrderStep order_assist_transport(UnitCommand& cmd, SimContext& ctx);
    /// The units it picks up next (GetEntitiesAlreadyAtLoc); `pathfinding`:
    /// one of the order's is still waiting for its path.
    std::vector<Unit*> assist_pickups(const UnitCommand& cmd, SimContext& ctx, bool& pathfinding);
    /// Whether this land unit gets to its goal sooner if `transport` comes
    /// for it (Unit::NeedsPickup).
    bool needs_pickup(const Unit& transport) const;
    /// A transport's AssistMove is over (~CUnitAssistMoveTask):
    /// AssistMoving goes, and its cargo loses its orders.
    void end_assist_move(SimContext& ctx);
    /// A cheat's DestroySelf order: the unit destroyed.
    OrderStep order_destroy_self(SimContext& ctx);
    /// A KillSelf order: the unit killed, as its own instigator.
    OrderStep order_kill_self(UnitCommand& cmd, SimContext& ctx);
    /// A SpecialAction order: its script hears OnSpecialAction(location), and
    /// the order ends (IAiCommandDispatchImpl, Moho's dispatch of it).
    OrderStep order_special_action(UnitCommand& cmd, SimContext& ctx);
    /// A Pause order: the unit's pause toggled, if it can pause.
    OrderStep order_pause(lua_State* L);
    /// An aircraft's refuel at a staging platform (M206r, Moho's CUnitRefuel):
    /// a slot, the flight to its bone, docking, and the climb away once full.
    OrderStep order_refuel(UnitCommand& cmd, SimContext& ctx);
    void tick_docked(SimContext& ctx, Unit& platform);
    /// A patrolling aircraft that needs fuel or repair (Moho's
    /// Unit::FindPlatform): the first of its army's idle staging platforms
    /// in reach with room for it; null when it needs none or finds none.
    Unit* find_platform(SimContext& ctx);
    void end_dock_cost();
    /// Fuel (Moho's CUnitMotion::ProcessFuelLevels): it refuels and repairs
    /// docked at `platform`, and burns in flight. False if a script killed it.
    bool tick_fuel(f64 dt, SimContext& ctx, Unit* platform);
    /// An aircraft ordered aboard a carrier (M206s): it lands, and is stored.
    OrderStep order_carrier_landing(UnitCommand& cmd, SimContext& ctx);
    /// A carrier's share of a load order onto it (Moho's CUnitCarrierRetrieve):
    /// it stops (surfacing, if under water) and waits while its aircraft land.
    OrderStep order_carrier_retrieve(UnitCommand& cmd, SimContext& ctx);
    /// The retrieve is over: the script hears it, the reservations start over,
    /// and, cut short, the aircraft still coming stop.
    void end_retrieve(bool complete, SimContext& ctx);
    /// A tick of a landing on `carrier` (Moho's CUnitCarrierLand): reserve a
    /// place, fly in, wait its turn, come down, be stored. `refuel`: landing
    /// to refuel, which needs the carrier idle rather than loading.
    enum class LandStep : u8 { Landing, Stored, Failed };
    LandStep carrier_land_step(Unit& carrier, bool refuel, SimContext& ctx);
    /// A landing given up: its place and its loading state go.
    void abandon_landing(EntityRegistry& registry);
    /// Fly to `at` until it is within the unit's turning circle, then glide
    /// over it, coming down to `y` turned to `heading` (M206r's approach).
    /// True once its last step settled it there, facing within `facing_cos`.
    bool settle_over(const Vector3& at, f32 heading, bool& glided, SimContext& ctx,
                     std::optional<f32> facing_cos = std::nullopt);
    void settle_step(const Vector3& at, f32 heading, f64 dt, const map::Terrain* terrain);
    /// CUnitPodAssist::CUnitPodAssist.
    void begin_pod_assist(UnitCommand& cmd, SimContext& ctx);
    /// CUnitPodAssist::Execute.
    OrderStep order_pod_assist(UnitCommand& cmd, SimContext& ctx);
    /// ~CUnitPodAssist.
    void end_pod_assist(EntityId assist, SimContext& ctx);
    /// CUnitPodAssist::Kill.
    void pod_assist_kill(EntityId& assist, SimContext& ctx);
    /// CUnitPodAssist::TryIssueFocusedAssistTask.
    bool pod_focused_assist(UnitCommand& cmd, SimContext& ctx);
    /// CUnitPodAssist::TryIssueNearbyAssistTask.
    bool pod_nearby_assist(UnitCommand& cmd, SimContext& ctx);
    /// CUnitPodAssist::DispatchRepairTask and DispatchReclaimTask.
    void pod_dispatch(UnitCommand& cmd, CommandType type, Entity* target, bool silo,
                      SimContext& ctx);
    void dock_step(const AirCourse& course, f64 dt, SimContext& ctx);
    /// A staging platform's unload (M206r): its aircraft go from where they
    /// sit to the drop point.
    OrderStep order_staging_release(UnitCommand& cmd, SimContext& ctx);
    /// A carrier's unload: its stored units are launched (M206q).
    OrderStep order_carrier_launch(UnitCommand& cmd, SimContext& ctx);
    /// A Nuke or Tactical order: Moho's CUnitFireAtTask::Execute.
    OrderStep order_fire_at(UnitCommand& cmd, SimContext& ctx);
    void walk_to_fire(const Vector3& goal, SimContext& ctx);
    OrderStep order_sacrifice(UnitCommand& cmd, SimContext& ctx);
    /// Handed to the script, and held until the warp.
    OrderStep order_teleport(UnitCommand& cmd, lua_State* L);
    /// A ferry's cycle along its route (the leading Ferry orders).
    OrderStep order_ferry(UnitCommand& cmd, SimContext& ctx);
    /// Wait at a beacon until a ferry takes the unit, then board it.
    OrderStep order_wait_for_ferry(UnitCommand& cmd, SimContext& ctx);
    /// Its WaitForFerry order at the head of its queue ends.
    void end_ferry_wait();
    /// A tick of its WaitForFerry order while a ferry carries it.
    void tick_carried_wait(EntityRegistry& registry);
    /// The army's units waiting at beacon `beacon_id` that this ferry may take.
    std::vector<EntityId> ferry_waiting(EntityId beacon_id, SimContext& ctx);

    void on_command_added(const UnitCommand& cmd, bool front_changed);
    void on_command_removed(u32 cmd_id, CommandType type, bool front_changed);
    void on_commands_clearing();
    /// ~CUnitReclaimTask clears the focus and the Reclaiming state its OnEvent left.
    void drop_unstarted_reclaim(CommandType ended);
    void on_category_added(u32 cat_id);
    void note_command_edited();
    void note_skirt_changed();
    void note_raised_platforms_changed();
    void note_target_world_changed();
    void note_proj_world_changed();
    void note_intel_world_changed();
    void note_order_work_changed();
    void note_unit_step_and_blocker_changed();
    void on_layer_changed();
    void on_economy_allocated();
    void on_cap_cost_changed();
    void normalize_pending_orientation();
    bool bone_affected_by_deferred_pose(i32 bone) const;
    void note_motion_type_changed();
    void update_motion_horz(lua_State* L, bool crossing, const Vector3& from);
    /// The end of CUnitMotion::CalcMoveAir.
    bool raise_air_vert_event(lua_State* L);
    void raise_motion_horz(MotionHorz next, lua_State* L);
    MotionHorz common_motion_horz(const Vector3& at) const;
    void update_motion_turn(lua_State* L);
    /// With no navigator driving it, it brakes to a stop along its heading. False if it
    /// stood still.
    bool coast(f64 dt, const map::Terrain* terrain);
    Vector3 braked(const Vector3& v) const;
    bool brake_in_place(bool moho);
    /// Moho's CUnitMotion::CalcRollHack: the up its hull tilts to, from its
    /// lean into a dive and its rock (add_recoil_impulse).
    Vector3 dive_lean_normal(f32 diving_speed);
    void update_pose() const;
    void update_pose_locked() const;
    /// CAniPoseBone::GetCompositeTransform: a bone composed down from our transform.
    BonePose posed_bone(const BoneData& bd, i32 bone) const;
    BonePose posed_bone_impl(const BoneData& bd, i32 bone, bool use_posed) const;
    /// Give up slots whose unit is no longer aboard (it died, was taken off
    /// the cargo list, or left), as Moho's TransportUnreserveUnattachedSpots.
    void release_stale_slots(const EntityRegistry& registry);
    /// The beacon a ferry route loads at: the one a transport of its army
    /// already keeps there, else a new one from AI.BeaconName. 0 without one.
    EntityId ferry_beacon(SimContext& ctx, UnitCommand& head);
    /// Fly a ferry leg toward `to`; true while under way.
    bool ferry_fly(SimContext& ctx, const Vector3& to, bool through = false);
    /// A teleport whose order went unfinished: the script hears OnFailedTeleport.
    void settle_interrupted_orders(lua_State* L);
    bool end_gone_loading(SimContext& ctx);
    bool end_gone_tasks(SimContext& ctx);
    /// Take the missile under way off the silo: its request, the unit
    /// state. The script hears nothing: it was not finished (the Yolona
    /// Oss's tells a cancel by the state going without OnSiloBuildEnd).
    void abandon_silo_build();
    void prepare_silo_build(lua_State* L);
    void lay_silo_segment(bool billed);
    void finish_silo_build(lua_State* L);
    void set_silo_upkeep(EconValue per_tick);
    void set_motion_step(const Vector3& step);
    void note_rally_unit_changed();
    void note_jammer_changed();

    /// What Moho's CalcMoveCommon returned this tick, where its motion runs it: held, or on the
    /// ground with Moho pathing.
    enum class CommonMove : u8 { None, Stood, Moved };
    /// A carrier taking in aircraft ordered aboard (Moho's CUnitCarrierRetrieve).
    enum class RetrievePhase : u8 { None, Gather, Surface, Watch };
    /// An aircraft landing on a carrier (Moho's CUnitCarrierLand).
    enum class LandPhase : u8 { None, Approach, Hold, Descend };
    /// A transport's pickup (M206m).
    enum class PickupPhase : u8 { None, Holding, Flying, Landing, Waiting };
    /// A ferry's cycle (M206f, Moho's CUnitFerryTask).
    enum class FerryPhase : u8 { Load, Out, Unload, Back, Loading, Home };
    /// Diving and surfacing (M206o).
    enum class VertMotion : u8 { None, Down, Up };
    /// Vertical motion event (1 byte vs 32 B std::string).
    enum class VertEvent : u8 { Top = 0, Bottom = 1, Hover = 2, Up = 3, Down = 4 };
    static VertEvent parse_vert_event(std::string_view s) noexcept;
    static const std::string& vert_event_name(VertEvent e) noexcept;

    /// The running Script order's task (M206w).
    struct ScriptTaskRun {
        u32 serial = 0;         ///< its order's task_serial
        int object_ref = -2;    ///< its Lua object (LUA_NOREF: none runs)
        u32 wait = 0;           ///< ticks to skip before its next TaskTick
        bool suspended = false; ///< asleep until its order goes (Suspend)
    };
    struct CarrierLanding {
        EntityId carrier{};
        LandPhase phase = LandPhase::None;
        StoragePlace place{};
        Vector3 approach{};
        i32 wait = 0;
        bool glided = false;   // came near enough to glide the rest
        bool deck_set = false; // its turn and the deck's height fixed
    };
    struct LandGoal {
        bool held = false;
        u32 order = 0;
        Vector3 asked{};
        Vector3 at{};
        bool arrived = false;
    };

    /// Moho's mBlipsInRange and mBlipLastUpdateTick: only a mobile unit with weapons has them.
    struct NearEnemies {
        std::vector<EntityId> ids; // in id order
        u32 looked_at = 0;
        bool due = false; // within the weapons' phase only
    };

    /// Cold silo state: allocated lazily only for nuke/tactical missile launchers.
    struct SiloCold {
        std::deque<bool> silo_orders; // builds ordered, oldest first (true: a nuke)
        SiloBuild silo_build;
        i32 nuke_ammo = 0;
        i32 tactical_ammo = 0;
    };
    /// Cold enhancement state: allocated lazily only for units with enhancements (ACUs/sACUs).
    struct EnhanceCold {
        std::map<std::string, std::string> enhancements; // slot -> enh name
        f64 enhance_build_time = 0;
        std::string enhance_name;
        std::string enhance_slot; // blueprint Slot of enhance_name, "" if none
    };
    /// Cold structure/builder/transport-layout state: allocated lazily when populated.
    struct StructureCold {
        CategoryExpr build_restriction;
        std::set<EntityId> adjacent_unit_ids;
        std::vector<UnitBuiltCallback> on_unit_built_callbacks;
        std::vector<f32> raised_platforms;
        std::vector<EntityId> raised_platform_candidates;
        EntityId raised_platform_id{};
        EntityId last_raised_platform_id{};
        TransportLayout transport_layout;
        std::vector<UnitCommand> rally_orders;
        std::string build_order;
        std::string assist_pending_bp;
        std::vector<Rebuild> rebuilds;
        f64 build_time = 0;
        f64 build_cost_mass = 0;
        f64 build_cost_energy = 0;
        f64 repair_build_time = 0;
        f64 repair_cost_mass = 0;
        f64 repair_cost_energy = 0;
        bool repair_inherits_work = false;
        OrderReservation order_reservation;
        LandGoal land_goal;
        ScriptTaskRun script_task;
    };
    /// Cold transport/carrier/pickup state (out-of-line ctor/dtor for incomplete TransportSlots).
    struct TransportCold {
        TransportCold();
        ~TransportCold();
        std::vector<EntityId> cargo_ids;
        std::vector<EntityId> stored_ids;
        std::vector<EntityId> storage_reserved;
        std::vector<EntityId> retrieve_ids;
        std::vector<EntityId> pickup_ids;
        std::vector<EntityId> pickup_called;
        std::vector<EntityId> pickup_slotted;
        std::vector<EntityId> load_requested;
        std::unique_ptr<TransportSlots> transport_slots;
        Vector3 pickup_center{};
        Quaternion pickup_facing{};
        Vector3 beam_from{};
        Quaternion beam_from_orientation{};
    };
    /// Cold rarely-used Lua state (stats, hidden bones, custom mod caps/states/intel).
    struct RareLuaCold {
        std::unordered_map<std::string, f64> stats;
        std::unordered_set<i32> hidden_bones;
        std::unique_ptr<std::unordered_set<std::string>> custom_toggle_caps;
        std::unique_ptr<std::unordered_set<std::string>> original_custom_toggle_caps;
        std::unique_ptr<std::unordered_set<std::string>> custom_unit_states;
        std::unique_ptr<std::unordered_map<std::string, IntelState>> custom_intel_states;
        std::unique_ptr<std::unordered_map<std::string, IntelState>> intel_states_cache;
        std::unique_ptr<std::unordered_set<std::string>> custom_command_caps;
        std::unique_ptr<std::unordered_set<std::string>> original_custom_command_caps;
    };
    /// Cold aircraft flight/combat/staging/landing state: allocated lazily for aircraft/carriers.
    struct AirFlightCold {
        AirCourse course;
        IdleLanding idle_landing;
        StagingRules staging_rules;
        AirCombatRules air_combat_rules;
        AirCombatState air_combat;
        CarrierLanding landing;
        Vector3 air_dv{};
        Vector3 air_facing{};
        /// This tick's flight: its motion target beyond StartTurnDistance or at top speed, and
        /// in combat tactics (CalcMoveAir's tests for its horizontal motion event).
        bool horz_far = false;
        bool horz_combat = false;
        bool flew = false;
        bool comes_down = false;
        bool comes_down_final = false;
    };
    /// Cold shore-crossing, hover-wobble, and dive/recoil tilt state.
    struct MotionFxCold {
        f32 layer_transition_ticks = 0.0f;
        Vector3 layer_transition_from{};
        Quaternion layer_transition_from_facing{};
        Vector3 layer_transition_to{};
        Quaternion layer_transition_to_facing{};
        Vector3 layer_transition_step{};
        Vector3 hover_tilt{};
        Vector3 wobble_offset{};
        Vector3 wobble_velocity{};
        Vector3 wobble_target{};
        Vector3 dive_lean{};
        Vector3 recoil_impulse{};
        Vector3 body_tilt{};
        f32 roll_damping = 0.5f;   // Physics.RollDamping
        f32 roll_stability = 0.2f; // Physics.RollStability
    };

    SiloCold& ensure_silo() {
        if (!silo_) silo_ = std::make_unique<SiloCold>();
        return *silo_;
    }
    EnhanceCold& ensure_enhance() {
        if (!enhance_) enhance_ = std::make_unique<EnhanceCold>();
        return *enhance_;
    }
    StructureCold& ensure_structure_cold() {
        if (!structure_cold_) structure_cold_ = std::make_unique<StructureCold>();
        return *structure_cold_;
    }
    RareLuaCold& ensure_rare_lua() const {
        if (!rare_lua_) rare_lua_ = std::make_unique<RareLuaCold>();
        return *rare_lua_;
    }
    AirFlightCold& ensure_air_flight() {
        if (!air_flight_) air_flight_ = std::make_unique<AirFlightCold>();
        return *air_flight_;
    }
    MotionFxCold& ensure_motion_fx() {
        if (!motion_fx_) motion_fx_ = std::make_unique<MotionFxCold>();
        return *motion_fx_;
    }
    TransportCold& ensure_transport_cold();

    /// Thin wrapper over StableQueue<UnitCommand> that keeps EntityRegistry's
    /// transient command-holder index synchronized across every queue mutation.
    class CommandQueue {
    public:
        using value_type = UnitCommand;
        using iterator = StableQueue<UnitCommand>::iterator;
        using const_iterator = StableQueue<UnitCommand>::const_iterator;
        using size_type = StableQueue<UnitCommand>::size_type;
        using reference = StableQueue<UnitCommand>::reference;
        using const_reference = StableQueue<UnitCommand>::const_reference;

        explicit CommandQueue(Unit* owner) : owner_(owner) {}
        CommandQueue(const CommandQueue&) = delete;
        CommandQueue& operator=(const CommandQueue&) = delete;
        CommandQueue(CommandQueue&&) = delete;
        CommandQueue& operator=(CommandQueue&&) = delete;
        ~CommandQueue() = default;

        const StableQueue<UnitCommand>& items() const { return q_; }
        operator const StableQueue<UnitCommand>&() const { return q_; }

        bool empty() const { return q_.empty(); }
        size_type size() const { return q_.size(); }
        reference front() { return q_.front(); }
        const_reference front() const { return q_.front(); }
        reference back() { return q_.back(); }
        const_reference back() const { return q_.back(); }
        reference operator[](size_type i) { return q_[i]; }
        const_reference operator[](size_type i) const { return q_[i]; }
        iterator begin() { return q_.begin(); }
        iterator end() { return q_.end(); }
        const_iterator begin() const { return q_.begin(); }
        const_iterator end() const { return q_.end(); }
        const_iterator cbegin() const { return q_.cbegin(); }
        const_iterator cend() const { return q_.cend(); }

        void push_back(const UnitCommand& cmd) {
            const bool was_empty = q_.empty();
            q_.push_back(cmd);
            owner_->on_command_added(q_.back(), was_empty);
        }
        void push_back(UnitCommand&& cmd) {
            const bool was_empty = q_.empty();
            q_.push_back(std::move(cmd));
            owner_->on_command_added(q_.back(), was_empty);
        }
        void push_front(const UnitCommand& cmd) {
            q_.push_front(cmd);
            owner_->on_command_added(q_.front(), true);
        }
        void push_front(UnitCommand&& cmd) {
            q_.push_front(std::move(cmd));
            owner_->on_command_added(q_.front(), true);
        }
        void pop_front() {
            if (q_.empty()) return;
            const u32 id = q_.front().command_id;
            const CommandType type = q_.front().type;
            q_.pop_front();
            owner_->on_command_removed(id, type, true);
        }
        void pop_back() {
            const bool was_front = (q_.size() == 1);
            const u32 id = q_.back().command_id;
            const CommandType type = q_.back().type;
            q_.pop_back();
            owner_->on_command_removed(id, type, was_front);
        }
        void clear() {
            if (q_.empty()) return;
            owner_->on_commands_clearing();
            q_.clear();
        }
        iterator insert(const const_iterator& pos, const UnitCommand& cmd) {
            const bool at_front = (pos == q_.cbegin());
            iterator it = q_.insert(pos, cmd);
            owner_->on_command_added(*it, at_front);
            return it;
        }
        iterator insert(const const_iterator& pos, UnitCommand&& cmd) {
            const bool at_front = (pos == q_.cbegin());
            iterator it = q_.insert(pos, std::move(cmd));
            owner_->on_command_added(*it, at_front);
            return it;
        }
        iterator erase(const const_iterator& pos) {
            const bool at_front = (pos == q_.cbegin());
            const u32 id = pos->command_id;
            const CommandType type = pos->type;
            iterator it = q_.erase(pos);
            owner_->on_command_removed(id, type, at_front);
            return it;
        }
        void resize(size_type n) { q_.resize(n); }

    private:
        StableQueue<UnitCommand> q_;
        Unit* owner_;
    };

    static constexpr u8 kPoseClean = 0;
    static constexpr u8 kPoseDirty = 1;
    static constexpr u8 kPoseComputing = 2;
    static constexpr u8 kPosePendingNextTick = 3;
    // What nearly every pass over the units asks, a cache line at a time (the unit starts on one,
    // and so does each group below). A field that a pass over all units reads belongs here.
    EntityId transport_id_{}; // entity ID of transport this unit is on (0 = not loaded)
    u64 unit_state_bits_ = 0; // known EUnitState bitmask (strict ASCII order)

    // alive, where and whether it moves
    LayerField layer_;
    MotionTypeField motion_type_; // raw MotionType from blueprint
    bool dying_ = false;
    bool is_being_built_ = false;
    bool immobile_ = false;
    bool pushed_ = false;
    bool surface_collision_ = true;
    VertMotion vert_motion_ = VertMotion::None;
    MotionState motion_state_ = MotionState::None;
    MotionHorz motion_horz_ = MotionHorz::Stopped;
    MotionTurn motion_turn_ = MotionTurn::Straight;
    MotionTurn motion_turn_next_ = MotionTurn::Straight;
    bool slaved_turning_ = false;
    bool turned_in_place_ = false;
    bool nav_requested_ = false;
    bool stepping_aside_ = false;
    RetrievePhase retrieve_phase_ = RetrievePhase::None;
    PickupPhase pickup_phase_ = PickupPhase::None;
    bool attack_task_ = false;
    bool overcharge_armed_ = false;
    bool teleporting_ = false;
    bool factory_assist_build_ = false;
    bool has_manual_fire_weapon_ = false; // transient: cached from weapons_ (rebuilt on load)
    bool has_builder_arm_ = false;
    bool lifts_off_ = false;
    bool arm_awaited_ = false;
    bool silo_assist_renewed_ = false;
    void set_alt_footprint(bool on);
    bool using_alt_footprint_ = false;
    bool force_alt_footprint_ = false;
    bool holds_storage_ = false;
    EconValue held_storage_;
    bool auto_mode_ = false;
    bool has_painted_intel_ = false;
    bool intel_dirty_ = true;
    u8 painted_enabled_mask_ = 0;

    // its weapons and its speeds
    std::vector<std::unique_ptr<Weapon>> weapons_;
    std::unique_ptr<AirFlightCold> air_flight_;
    i32 stun_ticks_ = 0; ///< ticks of stun left (set_stunned)
    /// Moho's mInfoCache.mFormationLeadRef, noted as its motion step begins (UpdateInfoCache)
    EntityId formation_lead_{};
    i32 fire_state_ = 0; // 0=ReturnFire, 1=HoldFire, 2=HoldGround
    i32 beam_up_ticks_ = 0;
    f32 max_speed_ = 0;
    f32 fuel_ratio_ = -1.0f; // -1 = no fuel system (sentinel)
    f32 sub_elevation_ = 0.0f;
    f32 ground_speed_ = 0;
    u32 orders_at_ = 0;

    // its orders, arms and economy
    CommandQueue command_queue_{this};
    std::vector<std::unique_ptr<Manipulator>> manipulators_;
    EconomyCell economy_;

    // what it works at, and its rarer parts
    std::unique_ptr<StructureCold> structure_cold_;
    std::unique_ptr<TransportCold> transport_cold_;
    std::unique_ptr<MotionFxCold> motion_fx_;
    std::unique_ptr<SiloCold> silo_;
    std::unique_ptr<NearEnemies> near_enemies_;
    EntityId build_target_id_{};  // entity ID of unit being built
    EntityId reclaim_target_id_{};
    EntityId repair_target_id_{};
    EntityId capture_target_id_{};

    // its motion
    Vector3 velocity_{};
    Vector3 tick_velocity_{};
    Vector3 motion_step_{};
    Vector3 motion_velocity_{}; ///< CUnitMotion's mVelocity, a tick's step
    Vector3 attack_facing_{};   // a parked attack's or a build's facing; zero: none
    u32 recon_any_mask_ = 0;

    // its order's head, and what its arms and pose wait for
    EntityId silo_assist_id_{};     // the silo a Guard lends its build power, Repairing it
    EntityId auto_attack_target_{}; // request_auto_attack's, used the same tick
    std::optional<std::pair<u32, CommandType>> noted_head_;
    u32 build_command_id_ = 0;
    u32 sacrifice_order_ = 0;
    u32 attack_task_order_ = 0;
    std::optional<u32> fire_at_order_; ///< the launch order whose task runs
    u32 owner_weapon_epoch_ = 1;
    u32 owner_pose_epoch_ = 1;
    u32 manipulator_version_ = 1;
    bool manipulators_deferred_ = false; // transient: W7-S2 Phase B deferred pure manipulator tick
    bool has_aim_manipulator_ = false;
    bool has_collision_detector_ = false;
    bool has_external_manip_ = false;
    bool can_defer_pose_ = false;
    bool in_manipulator_tick_ = false;
    mutable std::atomic<u8> pose_state_{kPoseDirty};
    mutable bool pose_order_dirty_ = true;
    bool destroyed_before_orders_ = false;
    bool need_unpack_ = false;
    bool drove_ = false;
    CommonMove common_move_ = CommonMove::None;

    // what it is and where it fits
    CategoryBits category_bits_; // categories_, as ids
    blueprints::UnitFootprints footprints_;

    // its pose
    mutable PoseLocals pose_locals_;
    mutable const BoneData* pose_bone_data_ = nullptr;
    mutable std::vector<BonePose> pose_; // empty: the bind pose
    mutable std::vector<Manipulator*> pose_order_;
    mutable u32 pose_serial_ = 1;
    void note_pose_changed() const {
        ++pose_serial_;
        set_arms_noted_here(false);
    }
    u32 los_ever_mask_ = 0;
    mutable i32 target_grid_cell_ = -1;
    mutable u32 target_grid_slot_ = 0;

    // its way
    Navigator navigator_;

    // --- The rest ---
    InternedString unit_id_;
    InternedString armor_type_{"Default"};
    std::array<f32, kUnitIntelCount> intel_radii_{};
    EntityId focus_entity_id_{};
    EntityId target_blip_id_{};
    EntityId shield_entity_id_{}; // entity ID of shield (set by _c_CreateShield)
    EntityId last_attacker_id_{};
    EntityId creator_id_{};
    EntityId ferry_for_{};      // the beacon the cycle runs from: a new route starts afresh
    u32 command_caps_bits_ = 0;
    u32 original_command_caps_bits_ = 0;
    u32 recon_omni_mask_ = 0;
    f32 speed_mult_ = 1.0f; // speed multiplier (reduced when carrying cargo)
    f32 shield_ratio_ = 0.0f;
    f32 size_x_ = 1.0f;
    f32 size_y_ = 1.0f;
    f32 size_z_ = 1.0f;
    Vector3 motion_pos_{};      ///< CUnitMotion's mPos
    Vector3 motion_target_{};
    Vector3 motion_accel_{};                      ///< CUnitMotion's mVector44
    u32 creation_tick_ = 0;                       // the tick it was made (Moho's mCreationTick)
    u32 jammer_blips_ = 0;                        // Intel.JammerBlips
    std::vector<EntityId> recon_blips_;
    f32 jam_radius_min_ = 0, jam_radius_max_ = 0; // Intel.JamRadius
    f32 build_rate_ = 1.0f;
    f32 cap_cost_ = 1.0f;           // Moho's RUnitBlueprint default
    f32 max_build_distance_ = 5.0f; // Moho's RUnitBlueprint default
    f32 guard_scan_radius_ = 25.0f;
    f32 guard_return_radius_ = 50.0f;
    f32 attack_angle_ = 0.0f; // AI.AttackAngle, degrees
    f32 work_progress_ = 0.0f;
    f32 build_progress_seen_ = 0.0f; // Moho's CBuildTaskHelper mFractionComplete
    f32 reclaim_time_ = 0;           // Moho's reclaimTime: ticks to reclaim all of it
    i32 reclaim_wait_ = 0;
    i32 capture_ticks_ = 0;
    i32 capture_progress_ = 0;
    i32 captor_count_ = 0;
    f32 target_speed_ = 0;
    f32 top_speed_ = 0;
    f32 surface_threat_ = 0;
    f32 air_threat_ = 0;
    f32 sub_threat_ = 0;
    f32 economy_threat_ = 0;
    f32 layer_change_offset_ = -0.1f; // Physics.LayerChangeOffsetHeight (Moho's default)
    f32 layer_transition_duration_ = 0.0f;
    f32 naval_draft_ = 0; // abs(Physics.Elevation) for naval units
    f32 average_density_ = 0.49f;
    Vector3 inertia_tensor_{};
    f32 skirt_size_x_ = 0;
    f32 skirt_size_z_ = 0;
    f32 skirt_offset_x_ = 0;
    f32 skirt_offset_z_ = 0;
    f32 accel_mult_ = 1.0f;
    f32 turn_mult_ = 1.0f;
    f32 break_off_distance_mult_ = 1.0f;
    f32 break_off_trigger_mult_ = 1.0f;
    f32 fuel_use_time_ = 0.0f;
    f32 fuel_recharge_rate_ = 0.0f;
    f32 elevation_ = 0;
    f32 blueprint_elevation_ = 0;
    f32 blueprint_elevation_target_ = 18.0f;
    f32 elevation_target_ = 18.0f; // target altitude above its air floor, from Physics.Elevation
    f32 dive_surface_speed_ = 1.0f; // Physics.DiveSurfaceSpeed
    f32 heading_ = 0;
    f32 pitch_ = 0;
    f32 bank_angle_ = 0;
    f32 current_airspeed_ = 0;
    f32 nav_speed_ = 0;
    f32 current_altitude_ = 0;
    f32 max_airspeed_ = 0;
    f32 turn_rate_rad_ = 0;
    f32 accel_rate_ = 0;
    f32 climb_rate_ = 5.0f;
    f32 lift_velocity_ = 0.0f;
    f32 lift_ground_ = 0.0f;
    f32 transport_hover_height_ = 0.0f; // Air.TransportHoverHeight
    f32 auto_land_time_ = 0.0f;         // Air.AutoLandTime
    f32 start_turn_distance_ = 0.0f;    // Air.StartTurnDistance
    Vector3 air_velocity_{};
    Vector3 air_spin_{};
    Vector3 aside_goal_{};
    Vector3 tumble_torque_{};
    Quaternion fall_orientation_{}; // of its SPhysBody, which MoveTo's normalizing doesn't reach
    u32 lift_tick_ = 0;
    u32 next_task_serial_ = 0;
    u32 launch_index_ = 0;
    u32 next_generic_ = 0;
    u32 teleport_snap_ = 0;
    u32 aborted_command_ = 0;
    i32 script_task_result_ = 0;
    i32 assist_rolloff_wait_ = 0;
    i32 storage_slots_ = 0;
    i32 generic_overflow_ = 0;
    i32 retrieve_wait_ = 0;
    i32 transport_class_ = 1;
    i32 transport_capacity_ = 0;
    i32 pickup_ticks_ = 0;
    i32 ferry_index_ = 0;
    int selection_priority_ = 1;
    i32 docking_slots_ = 0;
    u16 intel_present_mask_ = 0;
    u16 intel_enabled_mask_ = 0;
    u16 script_bits_ = 0; // 9 toggle bits (0-8)
    u16 toggle_caps_bits_ = 0;
    u16 original_toggle_caps_bits_ = 0;
    mutable u8 target_grid_army_slot_ = 0;
    u8 vet_level_ = 0;
    u8 terrain_type_ = 0; // Moho's CurrentTerrainType
    FerryPhase ferry_phase_ = FerryPhase::Load;
    VertEvent vert_event_ = VertEvent::Top;
    bool needs_kill_cleanup_ = false;
    bool transferred_ = false;
    bool paused_ = false;
    bool busy_ = false;
    bool block_command_queue_ = false;
    bool orders_staged_ = false;
    bool can_take_damage_ = true;
    bool can_be_killed_ = true;
    bool cloaked_ = false;
    bool radar_stealth_ = false;
    bool sonar_stealth_ = false;
    bool repeat_queue_ = false;
    bool auto_surface_mode_ = false;
    bool auto_overcharge_ = false;
    bool overcharge_paused_ = false;
    bool ending_reclaim_ = false; // stop_reclaiming is running its script
    bool ending_enhance_ = false; // finish_enhance or cancel_enhance is running its script
    bool jostled_ = false;
    bool in_state_transition_ = false;
    bool stand_upright_ = false;
    bool sink_lower_ = false;
    bool need_to_face_target_to_build_ = false;
    bool builder_on_target_ = true;
    bool capturable_ = true;
    bool enhancing_ = false;
    bool build_released_with_order_ = false;
    bool mobile_build_ended_ = false;
    bool build_repairs_ = false;
    bool ferry_leg_set_ = false;
    bool refuel_started_ = false;
    bool dock_repair_asked_ = false;
    bool air_class_ = false;                // Transport.AirClass
    bool lift_ground_set_ = false;
    bool fly_in_water_ = false; // Air.FlyInWater
    mutable bool intel_states_cache_dirty_ = true;
    bool has_slaver_ = false;
    bool has_anim_manipulator_ = false;
    bool has_always_active_pose_ = false;
    u64 pose_affected_mask_ = ~u64{0};
    std::array<u64, 2> recon_vis_{0, 0};

    // --- Large inline subsystems & 8-byte aligned containers ---
    PaintedIntel painted_intel_{};
    Drive drive_;
    HoverPhysics hover_physics_;
    LifeBar life_bar_;

    // --- Lazily-allocated cold sidecars (nullptr on standard mobile combat units); more above ---
    std::unique_ptr<EnhanceCold> enhance_;
    mutable std::unique_ptr<RareLuaCold> rare_lua_;
};

/// Whether a reclaim may start on `target` (Moho's Sim.cpp UNITCOMMAND_Reclaim
/// check and CUnitReclaimTask).
bool reclaim_target_valid(const Entity& target);

/// W7-S2 Phase A: Pure read-only per-unit prepass computed on WorkerPool threads before
/// serial SimState::step_entity commit (prop collision, raised platforms, terrain/layer/air
/// lift probes, and ready-to-plug slot for Branch A W7-P4 unit collision hits).
struct UnitStepPrepass {
    const Unit* unit = nullptr;
    const u64* terrain_epoch = nullptr;
    u64 snapshot_terrain_epoch = 0;
    const u64* occupancy_epoch = nullptr;
    u64 snapshot_occupancy_epoch = 0;
    Vector3 snapshot_pos{};
    Quaternion snapshot_ori{};
    Vector3 snapshot_pending_pos{};
    Quaternion snapshot_pending_ori{};
    Vector3 snapshot_motion_vel{};
    Vector3 snapshot_vel{};
    u8 snapshot_spatial_flags = 0;
    f32 snapshot_foot_x = 0.0f;
    f32 snapshot_foot_z = 0.0f;
    bool snapshot_snaps_to_ground = false;

    bool has_surface_collision = false;
    bool surface_collision_nonempty = false;

    bool has_platform_check = false;
    bool platform_overflow = false;
    u8 platform_hit_count = 0;
    std::array<EntityId, 4> platform_hits{};

    bool has_layer_terrain = false;
    f32 layer_terrain_height = 0.0f;
    u8 terrain_type_value = 0;

    bool has_ground_stance = false;
    bool ground_stance_normalize = false;
    EntityId ground_stance_platform{};
    Unit::GroundStance ground_stance_result{};

    bool has_air_lift = false;
    bool air_fly_in_water = false;
    f32 air_look_speed = 0.0f;
    f32 air_look_height = 0.0f;
    bool has_air_near = false;
    f32 air_near_height = 0.0f;

    // W7-S2 Phase B: Pure read-only kinematics prepass for coast_moho (applied serially).
    bool has_coast_moho = false;
    f32 coast_accel_mult = 1.0f;
    EntityId coast_platform{};
    Vector3 coast_next_vel{};
    Vector3 coast_next_pos{};
    Quaternion coast_next_ori{};
    Vector3 coast_next_motion_pos{};
    f32 coast_next_ground_speed = 0.0f;

    // W9-P6: Pure read-only kinematics prepass for Navigator::drive_spline (applied serially).
    bool has_drive_spline = false;
    bool drive_refused = false;
    bool drive_through_target = false;
    bool drive_has_steer_dest = false;
    bool drive_near_target = false;
    Unit::MotionTurn drive_turning = Unit::MotionTurn::Straight;
    EntityId drive_platform{};
    UnitLayer drive_layer = UnitLayer::Land;
    bool drive_alt_footprint = false;
    MoveArea drive_area{};
    path::Node drive_node{};
    Vector3 drive_steer_dest{};
    f32 drive_ground_speed = 0.0f;
    f32 drive_turn_mult = 1.0f;
    f32 drive_eff_speed = 0.0f;
    Vector3 drive_pos{};
    Quaternion drive_facing{};
    Quaternion drive_refused_ori{};
    f32 drive_speed = 0.0f;

    // W9-P5: Pure read-only flight kinematics prepass for aircraft (points into SimState scratch).
    const AirStepPrepass* air_step = nullptr;
};

/// Moho's Unit::CanBuild of `cmd`'s blueprint.
bool unit_can_build(lua_State* L, const Unit& builder, const UnitCommand& cmd,
                    const SimContext& ctx);

} // namespace osc::sim
