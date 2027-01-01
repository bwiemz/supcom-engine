#pragma once

#include "core/types.hpp"
#include "core/interned_string.hpp"
#include "sim/debug_canvas.hpp"
#include "sim/entity.hpp"
#include "sim/ieffect.hpp"
#include "sim/resource_deposit.hpp"
#include "sim/unit_command.hpp"

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace osc::sim {

class SimState;

using BoneMatrix = std::array<f32, 16>;

/// What a unit's strategic icon shows, from its categories (in this order:
/// COMMAND, ENGINEER or CONSTRUCTION, STRUCTURE, AIR, NAVAL, LAND).
enum class IconClass : u8 { Land, Air, Naval, Engineer, Commander, Structure, Generic };

/// Assignable interned path wrapper (pointer-sized, zero heap alloc on copy/assign
/// from InternedString, source-compatible with string literal assignment/comparison).
struct InternedPath {
    InternedString value;

    InternedPath() = default;
    InternedPath(InternedString v) : value(v) {}     // NOLINT(google-explicit-constructor)
    InternedPath(std::string_view sv) : value(sv) {} // NOLINT(google-explicit-constructor)
    InternedPath(const char* s)                      // NOLINT(google-explicit-constructor)
        : value(s ? std::string_view(s) : std::string_view()) {}
    InternedPath(const std::string& s) : value(s) {} // NOLINT(google-explicit-constructor)

    InternedPath& operator=(InternedString v) {
        value = v;
        return *this;
    }
    InternedPath& operator=(std::string_view sv) {
        value = InternedString(sv);
        return *this;
    }
    InternedPath& operator=(const char* s) {
        value = s ? InternedString(s) : InternedString();
        return *this;
    }
    InternedPath& operator=(const std::string& s) {
        value = InternedString(s);
        return *this;
    }

    const std::string& str() const { return value.str(); }
    // NOLINTNEXTLINE(google-explicit-constructor)
    operator const std::string&() const { return value.str(); }
    // NOLINTNEXTLINE(google-explicit-constructor)
    operator InternedString() const { return value; }
    const char* c_str() const { return value.c_str(); }
    size_t size() const { return value.size(); }
    bool empty() const { return value.empty(); }

    friend bool operator==(const InternedPath& a, const InternedPath& b) {
        return a.value == b.value;
    }
    friend bool operator==(const InternedPath& a, const InternedString& b) { return a.value == b; }
    friend bool operator==(const InternedPath& a, std::string_view b) { return a.value == b; }
    friend bool operator==(const InternedPath& a, const char* b) { return a.value == b; }
    friend bool operator==(const InternedPath& a, const std::string& b) { return a.value == b; }
};

inline std::string_view format_as(const InternedPath& s) {
    return s.str();
}

/// Known Moho intel types for O(1) enum comparisons without heap strings.
enum class IntelType : u8 {
    Unknown = 0,
    Vision,
    WaterVision,
    Radar,
    Sonar,
    Omni,
    RadarStealth,
    RadarStealthField,
    SonarStealth,
    SonarStealthField,
    Cloak,
    CloakField,
    Spoof,
};

/// Map a standard Moho intel type name to its enum value (or Unknown).
IntelType parse_intel_type(std::string_view name);
/// Pre-interned canonical name for a known IntelType (empty for Unknown).
InternedString intel_type_interned(IntelType type);

/// Zero-alloc intel type identifier carrying both O(1) IntelType enum and
/// pre-interned string name (source-compatible with string literal construction/comparison).
struct IntelTypeName {
    IntelType kind = IntelType::Unknown;
    InternedString text;

    IntelTypeName() = default;
    IntelTypeName(IntelType k) // NOLINT(google-explicit-constructor)
        : kind(k), text(intel_type_interned(k)) {}
    IntelTypeName(std::string_view sv) // NOLINT(google-explicit-constructor)
        : kind(parse_intel_type(sv)),
          text(kind != IntelType::Unknown ? intel_type_interned(kind) : InternedString(sv)) {}
    IntelTypeName(const char* s) // NOLINT(google-explicit-constructor)
        : IntelTypeName(s ? std::string_view(s) : std::string_view()) {}
    IntelTypeName(const std::string& s) // NOLINT(google-explicit-constructor)
        : IntelTypeName(std::string_view(s)) {}

    const std::string& str() const { return text.str(); }
    operator const std::string&() const {
        return text.str();
    } // NOLINT(google-explicit-constructor)
    size_t size() const { return text.size(); }
    bool empty() const { return text.empty(); }
    char operator[](size_t i) const { return text.str()[i]; }

    friend bool operator==(const IntelTypeName& a, IntelType b) { return a.kind == b; }
    friend bool operator==(const IntelTypeName& a, const IntelTypeName& b) {
        return a.text == b.text;
    }
    friend bool operator==(const IntelTypeName& a, std::string_view b) { return a.text == b; }
    friend bool operator==(const IntelTypeName& a, const char* b) { return a.text == b; }
    friend bool operator==(const IntelTypeName& a, const std::string& b) { return a.text == b; }
};

/// A queued order, as the renderer draws its line.
struct CommandRecord {
    CommandType type = CommandType::Stop;
    EntityId target_id{};
    Vector3 target_pos;
    InternedPath blueprint_id; ///< what a build order builds
    bool pending = false;
    bool from_guard = false; ///< a fight its Guard (behind it) broke off for
    u32 command_id = 0;
    u8 moho_command = 0; ///< its Moho UNITCOMMAND number (moho_command_number)
};

struct PendingQueue {
    EntityId id{};
    u32 offset = 0, count = 0; ///< into WorldSnapshot::pending_commands
};

/// An intel range a unit has, on or off (the renderer rings it).
struct IntelRecord {
    IntelTypeName type; ///< "Radar", "Sonar", "Omni", "Vision", ...
    f32 radius = 0;
    bool enabled = true;
};

/// A weapon's reach now, by its index in the unit's blueprint (Moho's
/// UnitWeaponInfo, which the range rings read).
struct WeaponRangeRecord {
    u32 index = 0;
    f32 min_radius = 0, max_radius = 0;
};

/// One entity at the end of a beat: its pose, and everything the renderer
/// draws it with.
struct EntityRecord {
    EntityId id{};

    // Pose (interpolated between two ticks by FrameView)
    Vector3 position;
    Quaternion orientation;
    Vector3 beam_end;     ///< collision beams' far end (unused otherwise)
    u32 snap_serial = 0;  ///< changes when the entity teleports (see Entity::note_snap)
    f32 step_scale = 1;   ///< Moho's mCurImpactValue
    bool launched = false;
    Vector3 launch_position;
    Quaternion launch_orientation;
    Scroll scroll_start, scroll_end;
    u32 bone_offset = 0;  ///< into WorldSnapshot::bones
    u32 bone_count = 0;   ///< 0 = no animated pose
    u32 pose_version =
        0; ///< monotonic pose serial (0 = unknown; equal across ticks => identical bones)
    u64 hidden_bones = 0; ///< a unit's hidden bones (Unit:HideBone), bit i bone i, i < 64

    // Kind
    bool is_unit = false;
    bool is_prop = false;
    bool is_projectile = false;
    bool is_shield = false;
    bool is_collision_beam = false;
    bool beam_enabled = false;
    bool is_wreckage = false;

    i32 army = -1;
    /// Who is shown it (Moho's SetVizToFocusPlayer, ...Allies, ...Enemies,
    /// ...Neutrals): a VizMode each, two bits apiece in that order; Intel
    /// for all by default.
    u8 viz = kVizDefault;
    static constexpr u8 kVizDefault = 0x55;
    /// The VizMode for its own army's player (0), allies (1), enemies (2),
    /// neutrals (3).
    VizMode viz_to(int relation) const {
        return static_cast<VizMode>((viz >> (relation * 2)) & 3u);
    }
    // (interned: a record is plain memory, copied whole each tick)
    InternedString blueprint_id;
    InternedString mesh_override;
    u32 mesh_changes = 0; ///< Entity::mesh_changes
    f32 scale_x = 1, scale_y = 1, scale_z = 1;
    f32 fraction_complete = 1;
    f32 health = 0, max_health = 0;

    // Units
    InternedString unit_id;
    InternedString custom_name;
    InternedString strategic_underlay; ///< Unit:SetStrategicUnderlay's icon name
    IconClass icon = IconClass::Generic;
    f32 footprint_size_x = 1;
    f32 footprint_size_z = 1;
    bool is_structure = false;
    f32 skirt_size_x = 0, skirt_size_z = 0, skirt_offset_x = 0, skirt_offset_z = 0;
    bool is_being_built = false;
    bool is_mobile = false; ///< Unit::is_mobile: its blueprint's motion type (M215a)
    u16 skeleton_bones = 0; ///< skeleton bone count (used by HideBone when bone_count == 0)
    /// Each army's recon of it (bit per army; M215d): in its line of sight
    /// now (a cloak defeats vision, omni the cloak), and detected by any
    /// sense (stealth defeats radar and sonar; radar reaches it only above
    /// the water, sonar only in or under it).
    u32 los_now = 0, detected = 0;
    u32 held = 0;               ///< a recon blip's: the armies that hold it, bit per army
    EntityId build_target_id{}; ///< building when non-zero
    EntityId focus_id{};        ///< Moho's focus entity: its build, repair, capture or reclaim
    EntityId reclaim_target_id{};
    EntityId repair_target_id{};
    EntityId capture_target_id{};
    f32 work_progress = 0;
    u8 vet_level = 0;
    u32 cargo_count = 0;
    i32 nuke_silo_ammo = 0;
    i32 tactical_silo_ammo = 0;
    i32 weapon_count = 0;
    u32 command_offset = 0, command_count = 0;   ///< into WorldSnapshot::commands
    u32 rally_offset = 0, rally_count = 0;       ///< a factory's rally orders, likewise
    u32 intel_offset = 0, intel_count = 0;       ///< into WorldSnapshot::intel
    f32 vision_radius = 0;                       ///< Vision intel radius (>= 1), or 0 if none
    u32 adjacent_offset = 0, adjacent_count = 0; ///< into WorldSnapshot::adjacent
    u32 weapon_range_offset = 0, weapon_range_count = 0; ///< into WorldSnapshot::weapon_ranges
    u16 script_bits = 0; ///< its toggles' script bits (Unit::script_bits)
    u16 toggle_caps = 0; ///< Unit::toggle_cap_bits

    // What the UI's unit objects read (UserUnit, M191 step 3)
    bool auto_mode = false;
    bool repeat_queue = false;
    bool overcharge_paused = false;
    bool auto_surface = false;
    bool stunned = false;
    bool paused = false;
    bool is_dying = false;
    f32 fuel_ratio = -1;
    f32 shield_ratio = 0;
    // Its lifebar (Unit::LifeBar), and what keeps it off
    f32 life_bar_size = 0, life_bar_height = 0, life_bar_offset = 0;
    bool life_bar_render = true;
    bool hide_lifebars = false;
    bool being_upgraded = false; ///< unit state BeingUpgraded
    bool attached = false;       ///< Unit::attached, Moho's mIsBusy
    bool in_carrier = false;     ///< held by a CARRIER unit
    bool can_fly = false;        ///< Unit::can_fly
    f32 build_rate = 0;
    EntityId creator_id{};
    f32 mass_produced = 0, energy_produced = 0;   ///< per second, when producing
    f32 mass_consumed = 0, energy_consumed = 0;   ///< per second, when consuming
    f32 mass_requested = 0, energy_requested = 0; ///< per second, asked
    i32 nuke_silo_max = 0, tactical_silo_max = 0;
    i32 nuke_silo_builds = 0, tactical_silo_builds = 0;

    // Shields
    EntityId shield_owner_id{};
    bool shield_on = false; ///< up: turned on, or wearing its mesh (retail)
    f32 shield_size = 0;

    bool is_building() const { return static_cast<bool>(build_target_id); }
    bool is_reclaiming() const { return static_cast<bool>(reclaim_target_id); }
    bool is_repairing() const { return static_cast<bool>(repair_target_id); }
    bool is_capturing() const { return static_cast<bool>(capture_target_id); }
};

/// A visual effect (IEffect) at the end of a beat.
struct EffectRecord {
    u32 id = 0;
    EffectType type = EffectType::EMITTER_AT_ENTITY;
    InternedPath blueprint_path;
    EntityId entity_id{};
    EntityId target_entity_id{};
    f32 offset_x = 0, offset_y = 0, offset_z = 0;
    f32 scale = 1;
    f32 light_size = 0;
    f32 light_lifetime = 0; ///< ticks
    InternedPath glow_texture, ramp_texture;
    f32 thickness = 0; ///< the THICKNESS param
    f32 length = 0;    ///< the LENGTH param
    /// A beam's reach (M214a), found at capture: none; from `beam_start` to
    /// `beam_end`; or from `beam_start` along `beam_dir` (a bone's +Z) for
    /// the blueprint's Length. Attached emitters carry the latter too: a
    /// beam blueprint's (CreateBeamEmitterOnEntity) is drawn as a beam.
    enum class BeamReach : u8 { None, Ends, Along };
    BeamReach beam = BeamReach::None;
    Vector3 beam_start, beam_end, beam_dir;
    /// A trail's point this tick (M214b), found at capture: its entity's
    /// bone with the effect's offset in the bone's frame. Unset while it
    /// has no entity.
    bool anchored = false;
    Vector3 anchor;
    /// A particle emitter's frame this tick (M214c): an attached one's bone
    /// as posed, an At-emitter's from when it was made, or the world's for
    /// one with no entity (its offset then is where it is).
    bool framed = false;
    Vector3 frame_position;
    Quaternion frame_rotation;
    /// A decal's or splat's record, and the armies that see it (M212c).
    std::shared_ptr<const DecalSpec> decal;
    u32 seen_by = 0;
    /// An emitter's runtime overrides (M214d): the params a script set (a
    /// bit per EEmitterParam) and their values, its curve ops, and the
    /// serial that changes with any of them.
    u32 emitter_params_set = 0;
    std::array<f32, 26> emitter_params{};
    std::vector<IEffect::EmitterCurveOp> curve_ops;
    u32 overrides_serial = 0;
};

struct ResourceRecord {
    f64 stored = 0, max_storage = 0, income = 0, requested = 0;
};

/// One army at the end of a beat: its colour and economy.
struct ArmyRecord {
    bool valid = false; ///< the army has a brain
    bool has_color = false;
    u8 r = 0, g = 0, b = 0;
    ResourceRecord mass, energy;
    f64 mass_efficiency = 1, energy_efficiency = 1;
    u32 allies = 0; ///< bit j: allied with army j (its intel shares; M215a)
    u32 enemies = 0;              ///< bit j: at war with army j
    f32 no_rush_x = 0, no_rush_z = 0; ///< its No Rush zone's centre
};

/// A jammer's fake blip an army senses and doesn't know fake (M215e): the
/// jammer, the army (0-based), which of its fakes, and where it is.
/// A jammer's fake blip's id of its own: a Moho id with the high bit set, which
/// no entity's has, its jammer's below it, and which fake as its generation.
/// The army's influence map keys it so (M215f), and the renderer draws it.
constexpr u32 kFakeBlipBit = 0x80000000u;
constexpr EntityId fake_blip_id(EntityId source, u32 index) {
    return EntityId::of(kFakeBlipBit | source.moho(), (index & 31u) + 1);
}
constexpr bool is_fake_blip(EntityId id) {
    return (id.moho() & kFakeBlipBit) != 0;
}

struct FakeBlipRecord {
    EntityId source{};
    u8 viewer = 0;
    u8 index = 0;
    Vector3 position;
};

/// What one army sees now, for the renderer (M215g): Moho's
/// UserArmy::CanSeePoint, which reads the army's own vision and water grids
/// and those of every army that calls it an ally, here flattened to seen or
/// not, cell by cell.
struct SightMap {
    i32 army = -1;           ///< whose (-1: none captured)
    bool everywhere = false; ///< no fog of war: it sees everything
    f32 water_surface = -10000.0f;
    u32 vision_cell = 2;
    u32 vision_width = 0;
    u32 vision_height = 0;
    std::vector<u8> vision; ///< 1 where seen, row by row
    u32 water_cell = 4;
    u32 water_width = 0;
    u32 water_height = 0;
    std::vector<u8> water; ///< under the water's surface

    /// Whether it sees (x, y, z): under the water's surface by its water
    /// grid, else by its vision grid.
    bool sees(f32 x, f32 y, f32 z) const;
    /// Whether its vision grid holds (x, z) (the ground's fog of war).
    bool sees_ground(f32 x, f32 z) const;
    void clear();
};

/// Army `army`'s sight in `sim` now (nothing for an army it hasn't).
void capture_sight(const SimState& sim, i32 army, SightMap& out);

/// Immutable copy-on-write snapshot of stationary props (trees, rocks, static
/// wrecks), ascending by EntityId. Shared across unchanged beats via
/// std::shared_ptr so capture_world never re-copies stationary map props.
struct StaticPropTable {
    u64 generation = 0;                 ///< EntityRegistry::static_prop_gen() at build time
    std::vector<EntityRecord> entities; ///< ascending id, all is_prop == true
    std::vector<BoneMatrix> bones;      ///< TryCopyPose skinning matrices for static wrecks

    const EntityRecord* find(EntityId id) const;
    std::span<const BoneMatrix> bones_of(const EntityRecord& e) const {
        if (e.bone_count == 0) return {};
        return {bones.data() + e.bone_offset, e.bone_count};
    }
};

/// One settled or unsettled decal/splat record in a snapshot.
struct DecalRecord {
    u32 id = 0;
    std::shared_ptr<const DecalSpec> decal;
    u32 seen_by = 0;
};

/// Immutable copy-on-write table of settled decals & splats (decal_sight_settled == true),
/// ascending by effect id. Never mutated after publication, so Phase B reads safely
/// while SimThread builds new ticks.
struct DecalSplatTable {
    u64 generation = 0;
    std::vector<DecalRecord> entries; ///< ascending id, all settled & immutable
};

/// Persistent cache for settled decals/splats across captures in a WorldHistory.
struct DecalSplatCache {
    struct Slot {
        u32 id = 0;
        u32 index = 0;
        u32 generation = 0;
    };

    std::shared_ptr<const DecalSplatTable> table;
    std::vector<Slot> id_to_slot;
    u32 slot_mask = 0;
    u32 slot_gen = 1;
    u64 generation = 0;
    const SimState* last_sim = nullptr;
    u32 last_tick = 0;
    u64 last_reload_epoch = 0;
    u64 last_change_seq = 0;
    u32 last_lookers = 0;
    size_t dead_count = 0;
    std::vector<u8> alive_scratch;
    std::vector<u32> tombstoned_ids;
    std::vector<u32> tracked_unsettled_ids;
    std::vector<DecalRecord> pending_settled;

    void clear();
    bool find_slot(u32 id, u32& out_index) const;
    void rebuild_index();
};

/// Reusable per-capture buffers retained across ticks to eliminate per-tick
/// heap allocations in Capture::entities / Capture::effects.
struct CaptureScratch {
    struct SideLists {
        size_t begin = 0, end = 0;
        std::vector<BoneMatrix> bones;
        std::vector<CommandRecord> commands;
        std::vector<IntelRecord> intel;
        std::vector<WeaponRangeRecord> weapon_ranges;
        std::vector<EntityId> adjacent;
    };

    std::vector<const Entity*> live_entities;
    std::vector<SideLists> sides;
    std::vector<const IEffect*> dynamic_effects;
    void clear() {
        live_entities.clear();
        for (auto& s : sides) {
            s.bones.clear();
            s.commands.clear();
            s.intel.clear();
            s.weapon_ranges.clear();
            s.adjacent.clear();
        }
        dynamic_effects.clear();
    }
};

/// The world as the renderer draws it, captured once per sim beat.
struct WorldSnapshot {
    u32 tick = 0;
    /// Dynamic entities (units, projectiles, shields, beams, script entities,
    /// and moving/falling/sinking/attached/scrolling props), ascending id.
    std::vector<EntityRecord> entities;
    /// Versioned COW table of stationary props (trees, rocks, static wrecks),
    /// ascending id. Shared across beats with a small tombstone overlay until
    /// compaction threshold is reached.
    std::shared_ptr<const StaticPropTable> static_props;
    /// Ascending EntityIds present in `static_props->entities` that have since
    /// been mutated (now live in `entities`) or destroyed (skipped everywhere).
    std::vector<EntityId> static_prop_tombstones;
    /// Kind-partitioned indices into `entities` (each strictly ascending id),
    /// populated by capture_world(). Helpers fall back to scanning `entities`
    /// when a snapshot is hand-constructed or edited in place by tests.
    std::vector<u32> unit_indices;
    std::vector<u32> projectile_indices;
    std::vector<u32> beam_indices;
    std::vector<u32> dynamic_prop_indices;
    bool kind_indices_built = false;
    size_t kind_indexed_count = 0;
    std::vector<BoneMatrix> bones;      ///< pooled animated poses
    std::vector<CommandRecord> commands;
    std::vector<IntelRecord> intel;
    std::vector<WeaponRangeRecord> weapon_ranges;
    std::vector<EntityId> adjacent;
    std::vector<EffectRecord> effects;  ///< live effects, in creation order
    /// Kind-partitioned indices into `effects`, populated by capture_world().
    /// Self-validating: falls back to scanning `effects` when hand-edited by tests.
    std::vector<u32> emitter_effect_indices;
    std::vector<u32> beam_effect_indices;
    std::vector<u32> trail_effect_indices;
    bool effect_indices_built = false;
    size_t effect_indexed_count = 0;
    /// Settled immutable decals/splats (shared across beats) + tombstones + unsettled overlay.
    /// When populated (WorldHistory captures), decals/splats are omitted from `effects` so
    /// dynamic effect passes never scan tens of thousands of terrain decals/splats.
    std::shared_ptr<const DecalSplatTable> decal_table;
    std::vector<u32> decal_tombstones; ///< ascending ids in `decal_table` that have died
    std::vector<DecalRecord> unsettled_decals;
    bool decal_split_active = false;
    std::vector<ArmyRecord> armies;
    SightMap sight;        ///< the sight army's (WorldHistory::set_sight_army)
    i32 player_result = 0; ///< SimState::player_result()
    /// The no-rush zone's radius while its timer runs (0: none), about each
    /// army's start.
    f32 no_rush_radius = 0;
    std::vector<FakeBlipRecord> fake_blips; ///< in jammer, army, fake order
    /// Units' recon blips as a session holds them (Moho's UserUnit of a ReconBlip), ascending id
    std::vector<EntityRecord> blips;
    /// The sim's debug drawing, both canvases (Sim::Sync ships them): the last tick's, then
    /// what has been drawn since
    std::vector<DebugLine> debug_lines;
    std::vector<ResourceDeposit> deposits;
    std::vector<CommandRecord> pending_commands;
    std::vector<PendingQueue> pending_queues; ///< ascending id
    u64 pending_serial = 0;

    /// Unique per capture (WorldHistory::capture), 0 for one made otherwise.
    u64 serial = 0;
    /// Each entity's place in the snapshot captured before this one (the
    /// one whose serial is `previous_serial`): the same entity, not
    /// teleported since (its snap_serial), else kNoPrevious. High bit
    /// `kPrevInStaticBit` (when != kNoPrevious) indexes `prev.static_props->entities`
    /// for a prop that just transitioned from static to dynamic.
    std::vector<u32> previous;
    u64 previous_serial = 0;
    static constexpr u32 kNoPrevious = 0xFFFFFFFFu;
    static constexpr u32 kPrevInStaticBit = 0x80000000u;

    const EntityRecord* find(EntityId id) const;
    const EntityRecord* find_unit(EntityId id) const;
    const EntityRecord* find_blip(EntityId id) const;
    bool has_valid_kind_indices() const {
        return kind_indices_built && kind_indexed_count == entities.size();
    }
    bool has_valid_effect_indices() const {
        return effect_indices_built && effect_indexed_count == effects.size();
    }
    bool has_decal_split() const { return decal_split_active; }
    bool is_decal_tombstoned(u32 id) const {
        if (decal_tombstones.empty()) return false;
        const auto it = std::lower_bound(decal_tombstones.begin(), decal_tombstones.end(), id);
        return it != decal_tombstones.end() && *it == id;
    }
    template <typename Fn> void for_each_emitter_effect(Fn&& fn) const {
        if (has_valid_effect_indices()) {
            for (const u32 idx : emitter_effect_indices) fn(effects[idx]);
            return;
        }
        for (const EffectRecord& fx : effects)
            if (fx.framed) fn(fx);
    }
    template <typename Fn> void for_each_beam_effect(Fn&& fn) const {
        if (has_valid_effect_indices()) {
            for (const u32 idx : beam_effect_indices) fn(effects[idx]);
            return;
        }
        for (const EffectRecord& fx : effects)
            if (fx.beam != EffectRecord::BeamReach::None || fx.type == EffectType::BEAM_EMITTER ||
                fx.type == EffectType::ATTACHED_BEAM ||
                fx.type == EffectType::BEAM_ENTITY_TO_ENTITY ||
                fx.type == EffectType::ATTACHED_EMITTER)
                fn(fx);
    }
    template <typename Fn> void for_each_trail_effect(Fn&& fn) const {
        if (has_valid_effect_indices()) {
            for (const u32 idx : trail_effect_indices) fn(effects[idx]);
            return;
        }
        for (const EffectRecord& fx : effects)
            if (fx.type == EffectType::TRAIL_EMITTER) fn(fx);
    }
    bool is_static_prop_record(const EntityRecord& e) const {
        if (!static_props || static_props->entities.empty()) return false;
        const EntityRecord* first = static_props->entities.data();
        const std::less<const EntityRecord*> before;
        return !before(&e, first) && before(&e, first + static_props->entities.size());
    }
    bool is_static_prop_tombstoned(EntityId id) const {
        if (static_prop_tombstones.empty()) return false;
        const auto it =
            std::lower_bound(static_prop_tombstones.begin(), static_prop_tombstones.end(), id);
        return it != static_prop_tombstones.end() && *it == id;
    }
    std::span<const EntityRecord> static_prop_entities() const {
        return static_props ? std::span<const EntityRecord>(static_props->entities)
                            : std::span<const EntityRecord>();
    }
    size_t total_entity_count() const {
        const size_t static_n = static_props ? static_props->entities.size() : 0;
        const size_t live_static = static_n >= static_prop_tombstones.size()
                                       ? static_n - static_prop_tombstones.size()
                                       : 0;
        return entities.size() + live_static;
    }

    template <typename Fn> void for_each_unit(Fn&& fn) const {
        if (has_valid_kind_indices()) {
            for (const u32 idx : unit_indices) fn(entities[idx]);
            return;
        }
        for (const EntityRecord& e : entities)
            if (e.is_unit) fn(e);
    }
    template <typename Fn> void for_each_projectile(Fn&& fn) const {
        if (has_valid_kind_indices()) {
            for (const u32 idx : projectile_indices) fn(entities[idx]);
            return;
        }
        for (const EntityRecord& e : entities)
            if (e.is_projectile) fn(e);
    }
    template <typename Fn> void for_each_beam(Fn&& fn) const {
        if (has_valid_kind_indices()) {
            for (const u32 idx : beam_indices) fn(entities[idx]);
            return;
        }
        for (const EntityRecord& e : entities)
            if (e.is_collision_beam) fn(e);
    }
    /// Visit dynamic `entities` and live (non-tombstoned) `static_props` merged
    /// in ascending EntityId order, passing `(const EntityRecord&, bool is_static_prop)`
    /// so callers can preserve EntityId ordering while skipping interpolation on static props.
    template <typename Fn> void for_each_entity_ordered_with_static(Fn&& fn) const {
        const auto sp = static_prop_entities();
        if (sp.empty()) {
            for (const EntityRecord& e : entities) fn(e, false);
            return;
        }
        const auto& tombs = static_prop_tombstones;
        const size_t dn = entities.size();
        const size_t sn = sp.size();
        const size_t tn = tombs.size();
        size_t i = 0;
        size_t j = 0;
        size_t t = 0;
        const auto skip_tombstoned = [&] {
            while (j < sn && t < tn) {
                if (tombs[t] < sp[j].id) {
                    ++t;
                } else if (tombs[t] == sp[j].id) {
                    ++j;
                    ++t;
                } else {
                    break;
                }
            }
        };
        skip_tombstoned();
        while (i < dn && j < sn) {
            if (entities[i].id < sp[j].id) {
                fn(entities[i++], false);
            } else {
                fn(sp[j++], true);
                skip_tombstoned();
            }
        }
        while (i < dn) fn(entities[i++], false);
        while (j < sn) {
            fn(sp[j++], true);
            skip_tombstoned();
        }
    }
    /// Visit dynamic `entities` and `static_props` merged in ascending EntityId order.
    template <typename Fn> void for_each_entity_ordered(Fn&& fn) const {
        for_each_entity_ordered_with_static([&](const EntityRecord& e, bool) { fn(e); });
    }

    const ArmyRecord* army(i32 index) const {
        return index >= 0 && static_cast<size_t>(index) < armies.size()
                   ? &armies[static_cast<size_t>(index)]
                   : nullptr;
    }
    std::span<const BoneMatrix> bones_of(const EntityRecord& e) const {
        if (e.bone_count == 0) return {};
        if (is_static_prop_record(e)) return static_props->bones_of(e);
        return {bones.data() + e.bone_offset, e.bone_count};
    }
    std::span<const CommandRecord> rally_of(const EntityRecord& e) const {
        return {commands.data() + e.rally_offset, e.rally_count};
    }
    std::span<const CommandRecord> commands_of(const EntityRecord& e) const {
        return {commands.data() + e.command_offset, e.command_count};
    }
    /// Moho's UserUnit:GetCommandQueue: the queue with the orders not yet run
    std::span<const CommandRecord> orders_of(const EntityRecord& e) const;
    std::span<const IntelRecord> intel_of(const EntityRecord& e) const {
        return {intel.data() + e.intel_offset, e.intel_count};
    }
    std::span<const WeaponRangeRecord> weapon_ranges_of(const EntityRecord& e) const {
        return {weapon_ranges.data() + e.weapon_range_offset, e.weapon_range_count};
    }
    std::span<const EntityId> adjacent_of(const EntityRecord& e) const {
        return {adjacent.data() + e.adjacent_offset, e.adjacent_count};
    }
    void clear();
};

/// Capture `sim`'s current tick into `out`, reusing its storage, with army
/// `sight_army`'s sight (none for -1). Destroyed entities and effects are
/// left out. Ids are sequential and never reused within a session, so two
/// snapshots can be matched by id.
void capture_world(const SimState& sim, WorldSnapshot& out, i32 sight_army = -1);
/// Capture `sim` using persistent scratch buffers and settled-decal COW splitting.
void capture_world(const SimState& sim, WorldSnapshot& out, i32 sight_army,
                   DecalSplatCache& decal_cache, CaptureScratch* scratch = nullptr);

void capture_pending(const SimState& sim, WorldSnapshot& out);

/// The blueprints of everything in the world (meshes to preload).
std::vector<std::string> world_blueprints(const SimState& sim);

/// One-shot events the renderer shows: a unit's death flash, a camera
/// shake. The sim hands each tick's to the capture and forgets them.
struct DeathEventRecord {
    f32 x = 0, y = 0, z = 0;
    f32 scale = 1;
    i32 army = -1;
};
struct ShakeEventRecord {
    f32 x = 0, z = 0;
    f32 radius = 30;
    f32 max_shake = 1;
    f32 min_shake = 0;
};
struct CameraFollowRecord {
    EntityId source{};
    EntityId projectile{};
    f32 timeout = 1.0f;
};
/// A FlushIntelInRect (SimState::IntelFlushEvent): the rect, and each unit
/// whose blips were lost, with a bit per army that lost one, in id order.
struct IntelFlushRecord {
    i32 x0 = 0, z0 = 0, x1 = 0, z1 = 0;
    std::vector<std::pair<EntityId, u32>> forgotten;
};
/// A script's one-shot world sound (SimState::SoundRequest) and its tick,
/// for the audio side.
struct SoundEventRecord {
    u32 tick = 0;
    InternedPath bank, cue, lod_cutoff;
    Vector3 pos;
    bool underwater = false;
    EntityId entity_id{};
};
/// Events of every tick captured since the renderer (and, for sounds, the
/// audio) last took them.
struct WorldEvents {
    std::vector<DeathEventRecord> deaths;
    std::vector<ShakeEventRecord> shakes;
    std::vector<CameraFollowRecord> camera_follows;
    std::vector<IntelFlushRecord> intel_flushes;
    std::vector<SoundEventRecord> sounds;
    bool empty() const {
        return deaths.empty() && shakes.empty() && camera_follows.empty() &&
               intel_flushes.empty() && sounds.empty();
    }
    /// Drain all events from `src` into `*this`, swapping empty destination
    /// buffers to avoid reallocations.
    void append_from(WorldEvents& src);
    /// Drain render-consumed events (all except sounds) from `src` into `*this`.
    void append_render_from(WorldEvents& src);
    void clear() {
        deaths.clear();
        shakes.clear();
        camera_follows.clear();
        intel_flushes.clear();
        sounds.clear();
    }
};

/// The last three published ticks, and the events not yet shown. A frame
/// draws between two of them (TickClock: a sped-up game is drawn a little
/// behind the newest, to have ticks ahead to go on into).

class WorldHistory {
public:
    /// The previous current becomes previous; `sim` is captured as current
    /// (capture_staged, then publish).
    void capture(const SimState& sim);
    /// The sim thread's half (OE-134): `sim`, as its tick left it, captured
    /// aside with its events, where the frame being drawn doesn't read. A
    /// later capture before the publish replaces it.
    void capture_staged(const SimState& sim);
    /// capture_staged in its two parts. A job of several ticks keeps each
    /// tick's events (the sim forgets them) but needs the world only as its
    /// last tick left it: no frame sees the others.
    void stage_events(const SimState& sim);
    void stage_world(const SimState& sim);
    /// The main thread's half, between ticks: the staged capture becomes
    /// current (the current previous) and its events the renderer's. False
    /// when nothing was staged.
    bool publish();
    /// Whose sight the captures carry: the army the player watches. Given
    /// the sim, a new army's sight is taken into the newest capture at once,
    /// not at the next tick.
    void set_sight_army(i32 army, const SimState* sim = nullptr);
    void refresh_pending(const SimState& sim);
    i32 sight_army() const { return sight_army_; }
    /// Forget everything (a new session).
    void clear();

    const WorldSnapshot& older() const { return snaps_[older_]; }
    const WorldSnapshot& prev() const { return snaps_[prev_]; }
    const WorldSnapshot& cur() const { return snaps_[cur_]; }
    u32 ticks_captured() const { return captured_; }
    /// The renderer takes these (and clears them) as it shows them.
    WorldEvents& events() { return events_; }
    /// Drain the front event buffer into `dst` (for an overlapped render pass
    /// isolated from subsequent staged-to-front publishes).
    void take_events(WorldEvents& dst) { dst.append_from(events_); }
    /// Drain only the render-consumed events (deaths, shakes, camera follows,
    /// intel flushes) from the front buffer into `dst`, leaving `sounds` intact.
    void take_render_events(WorldEvents& dst) { dst.append_render_from(events_); }

private:
    /// The older, the previous, the current and the staged capture (a
    /// rotation of the four: the sim thread writes the staged one while a
    /// frame reads the others).
    std::array<WorldSnapshot, 4> snaps_;
    int older_ = 3;
    int prev_ = 1;
    int cur_ = 0;
    int staged_ = 2;
    bool staged_ready_ = false;
    u32 captured_ = 0;
    std::atomic<i32> sight_army_{-1}; ///< (set between ticks, read by the sim thread)
    WorldEvents events_;
    WorldEvents staged_events_;
    DecalSplatCache decal_cache_;
    CaptureScratch capture_scratch_;
};

/// What one frame draws: the last two beats and how far between them the
/// frame is (0 = the previous beat, 1 = the newest). Everything the renderer
/// places at an entity reads its pose here, so a mesh and its overlays agree.
///
/// The renderer draws only what the snapshots hold. The Entity overloads
/// (for input, which works on the live sim) fall back to the live entity
/// when the snapshots don't know it, as does a default-constructed view.
class FrameView {
public:
    FrameView() = default;
    FrameView(const WorldSnapshot* prev, const WorldSnapshot* cur, f32 alpha)
        : prev_(prev), cur_(cur), alpha_(alpha) {}

    f32 alpha() const { return alpha_; }
    /// The game time drawn, in ticks, a tick on from the tick it is drawn
    /// past (cur's tick + alpha when the two are a tick apart): it runs on
    /// evenly when they are several apart.
    f64 time() const;
    const WorldSnapshot* prev() const { return prev_; }
    const WorldSnapshot* cur() const { return cur_; }

    /// The newest tick's dynamic entities (empty without history).
    std::span<const EntityRecord> entities() const {
        return cur_ ? std::span<const EntityRecord>(cur_->entities) : std::span<const EntityRecord>();
    }
    /// The newest tick's stationary props (empty without history).
    std::span<const EntityRecord> static_props() const {
        return cur_ ? cur_->static_prop_entities() : std::span<const EntityRecord>();
    }
    const EntityRecord* find(EntityId id) const { return cur_ ? cur_->find(id) : nullptr; }
    const EntityRecord* find_unit(EntityId id) const {
        return cur_ ? cur_->find_unit(id) : nullptr;
    }

    template <typename Fn> void for_each_unit(Fn&& fn) const {
        if (cur_) cur_->for_each_unit(std::forward<Fn>(fn));
    }
    template <typename Fn> void for_each_projectile(Fn&& fn) const {
        if (cur_) cur_->for_each_projectile(std::forward<Fn>(fn));
    }
    template <typename Fn> void for_each_beam(Fn&& fn) const {
        if (cur_) cur_->for_each_beam(std::forward<Fn>(fn));
    }
    template <typename Fn> void for_each_entity_ordered(Fn&& fn) const {
        if (cur_) cur_->for_each_entity_ordered(std::forward<Fn>(fn));
    }
    template <typename Fn> void for_each_entity_ordered_with_static(Fn&& fn) const {
        if (cur_) cur_->for_each_entity_ordered_with_static(std::forward<Fn>(fn));
    }

    Vector3 position(const EntityRecord& e) const;
    Quaternion orientation(const EntityRecord& e) const;
    Vector3 beam_end(const EntityRecord& e) const;
    Scroll scroll(const EntityRecord& e) const;

    Vector3 position(const Entity& e) const;
    Quaternion orientation(const Entity& e) const;
    Vector3 beam_end(const Entity& e) const;

    /// The entity's animated bone pose for this frame, into `out`. False
    /// when the snapshots hold no pose for it.
    bool bones(EntityId id, std::vector<BoneMatrix>& out) const;
    bool bones(const EntityRecord& e, std::vector<BoneMatrix>& out) const;

private:
    /// The two records to blend. `from` is null when the entity should be
    /// drawn as it is in `cur` (just spawned, or teleported).
    struct Pair {
        const EntityRecord* from = nullptr;
        const EntityRecord* to = nullptr;
    };
    Pair lookup(EntityId id) const;
    Pair pair_for(const EntityRecord& e) const;

    const WorldSnapshot* prev_ = nullptr;
    const WorldSnapshot* cur_ = nullptr;
    f32 alpha_ = 1.0f;
};

} // namespace osc::sim
