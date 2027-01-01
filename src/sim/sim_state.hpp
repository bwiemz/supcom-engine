#pragma once

#include "core/worker_pool.hpp"
#include "core/interned_string.hpp"
#include "sim/ai_personality.hpp"
#include "sim/armor_definition.hpp"
#include "sim/army_brain.hpp"
#include "sim/bounded_props.hpp"
#include "sim/build_placement.hpp"
#include "sim/command_scheduler.hpp"
#include "sim/economy_event.hpp"
#include "sim/entity_registry.hpp"
#include "sim/formation.hpp"
#include "sim/id_pool.hpp"
#include "sim/debug_canvas.hpp"
#include "sim/ieffect.hpp"
#include "sim/intel_sources.hpp"
#include "sim/occupancy.hpp"
#include "sim/prepare_move.hpp"
#include "sim/replay.hpp"
#include "sim/resource_deposit.hpp"
#include "sim/shield_index.hpp"
#include "sim/sim_console.hpp"
#include "sim/thread_manager.hpp"
#include "sim/unit_blocking.hpp"

#include <array>
#include <atomic>
#include <functional>
#include <iosfwd>
#include <map>
#include <set>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

struct lua_State;

namespace osc::blueprints {
class BlueprintStore;
}

namespace osc::map {
class Terrain;
class PathfindingGrid;
class Pathfinder;
class IntelGrids;
}

namespace osc::audio {
class SoundManager;
}

namespace osc::vfs {
class VirtualFileSystem;
}

namespace osc::sim {

class LineColliderGrid;
struct SurfaceCollisionHits;
struct UnitStepPrepass;
struct ProjectileBlueprintInfo;
struct ProjectileSpeculativeStep;

class AnimCache;
class BoneCache;
class PathTables;
class SimState;
class Unit;

/// Victory condition (game mode) governing when an army is eliminated.
/// Maps to FA's lobby `Victory` option keys:
///   Demoralization = Assassination (lose all COMMAND/ACU units)
///   Domination     = Supremacy     (lose all structures + significant units)
///   Eradication    = Annihilation  (lose every unit)
///   Sandbox        = no win condition
enum class VictoryMode : i32 {
    Demoralization = 0,
    Domination = 1,
    Eradication = 2,
    Sandbox = 3,
};

/// Parse an FA `Victory` option string (or a friendly alias) into a mode.
/// Unknown values fall back to Demoralization (FA's default).
VictoryMode parse_victory_mode(const std::string& value);

/// Share condition (FA lobby `Share` option) governing what happens to a
/// defeated army's units.
enum class ShareMode : i32 {
    ShareUntilDeath = 0,  // FA default — the defeated army's units are destroyed
    FullShare = 1,        // units transfer to a surviving ally (else destroyed)
    CivilianDeserter = 2, // units transfer to a civilian army (else destroyed)
    // Killer-relative modes (TransferToKiller / Defectors) and PartialShare are
    // accepted but, lacking per-unit killer attribution, resolve to destruction.
    PartialShare = 3,
    TransferToKiller = 4,
    Defectors = 5,
};

/// Parse an FA `Share` option string into a ShareMode (default ShareUntilDeath).
ShareMode parse_share_mode(const std::string& value);

/// Fog-of-war mode (FA lobby `FogOfWar` option).
enum class FogMode : i32 {
    Explored = 0, // normal fog: unexplored hidden, explored dimmed, seen lit
    None = 1,     // no fog: the whole map and all units are always revealed
};

/// Parse an FA `FogOfWar` option string into a FogMode (default Explored).
FogMode parse_fog_mode(const std::string& value);

/// Camera shake event queued by ShakeCamera moho method.
struct CameraShakeEvent {
    f32 x = 0, z = 0;       // world position of shake source
    f32 radius = 30;         // max radius of effect
    f32 max_shake = 1;       // intensity at epicenter
    f32 min_shake = 0;       // intensity at edge of radius
    f32 duration = 0.5f;     // seconds
};

/// A projectile whose blueprint has Display.CameraFollowsProjectile: a
/// camera following `source` goes on to it (Moho's SCamFollowParams).
struct CameraFollowEvent {
    EntityId source{};
    EntityId projectile{};
    f32 timeout = 1.0f;
};

/// Moho's ReconBlip: one per unit, shared by every army that holds it, and its jammer's fakes.
struct ReconBlip {
    static constexpr u32 kArmies = 16;
    EntityId id{};
    EntityId source{};
    i32 army = -1;
    u64 seq = 0;
    bool fake = false;
    bool delete_when_stale = false;
    bool destroyed = false;
    u8 layer = 0;
    Vector3 jam_offset;
    Vector3 position;
    Vector3 last_position;
    Vector3 pending_position;
    Quaternion orientation;
    Quaternion pending_orientation;
    std::string blueprint_id;
    u32 in_use = 0;
    std::array<u8, kArmies> flags{};
    int lua_ref = -2;

    bool used_by(u32 a) const { return a < kArmies && ((in_use >> a) & 1u) != 0; }
};

/// Lightweight context passed to a unit's phases each tick.
struct SimContext {
    EntityRegistry& registry;
    lua_State* L;
    const map::Terrain* terrain;
    const map::Pathfinder* pathfinder;
    map::PathfindingGrid* pathfinding_grid; // non-const for obstacle marking
    SimState* sim;
};

enum class UnitTarget : u8 { Kept, Place };

class SimState {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    SimState(lua_State* L, blueprints::BlueprintStore* store);
    ~SimState();

    EntityRegistry& entity_registry() { return entity_registry_; }
    const EntityRegistry& entity_registry() const { return entity_registry_; }
    SimContext sim_context();

    BoundedProps& bounded_props() { return bounded_props_; }

    ThreadManager& thread_manager() { return thread_manager_; }

    blueprints::BlueprintStore* blueprint_store() { return blueprint_store_; }
    blueprints::BlueprintStore* blueprint_store() const { return blueprint_store_; }
    /// Ferry beacons made for ferry routes (M206f); one no route holds any
    /// more is destroyed at the end of the tick.
    void track_ferry_beacon(EntityId id) { ferry_beacons_.push_back(id); }
    /// What a projectile blueprint says of its projectiles as targets (its
    /// categories, its DesiredShooterCap), read once per blueprint (M206b).
    std::shared_ptr<const ProjectileBlueprintInfo>
    projectile_blueprint_info(const std::string& bp_id);

    // Terrain & Pathfinding
    void set_terrain(std::unique_ptr<map::Terrain> terrain);
    map::Terrain* terrain() const { return terrain_.get(); }
    /// Moho's Sim::FlattenMapRect.
    bool flatten_map_rect(i32 x, i32 z, i32 size_x, i32 size_z, f32 elevation);
    void build_pathfinding_grid();
    /// The footprint classes' path clusters, made again for the map and
    /// the ground's claims, every cluster dirty (a new map, a load).
    void reset_path_tables();
    /// Ground units path as Moho's do (roadmap item 4c-2c): their army's
    /// queue searches the footprint classes' cluster maps, and they follow
    /// the cells as CAiPathNavigator does. Off by default for now.
    /// Moho's debug canvases (Sim::GetDebugCanvas): the one the sim's scripts draw into this
    /// tick (DrawLine, DrawLinePop, DrawCircle), and the last tick's, which AdvanceBeat rolls
    /// it into. The UI draws both, until the next beat replaces them.
    DebugCanvas& debug_canvas() { return debug_canvas_; }
    const DebugCanvas& debug_canvas() const { return debug_canvas_; }
    const std::vector<DebugLine>& debug_lines() const { return debug_lines_; }
    bool moho_pathing() const { return moho_pathing_; }
    void set_moho_pathing(bool on) { moho_pathing_ = on; }
    /// How far along its path, in cells, a navigator may pick a target to
    /// slide straight to: Moho's 50 (TryAdvanceTargetPoint), which FAF's
    /// patched exe makes a global that SetNavigatorPersonalPosMaxDistance sets
    /// (FA-Binary-Patches section/PathfindingTweaks.cpp). No save holds it
    /// there: FAF's simInit sets it each session and again in OnPostLoad.
    f32 navigator_personal_pos_max_distance() const { return nav_personal_pos_max_distance_; }
    void set_navigator_personal_pos_max_distance(f32 cells) {
        nav_personal_pos_max_distance_ = cells;
    }
    /// Whether the game runs on FAF's data, so the engine plays FAF's
    /// patched exe (FA-Binary-Patches) where it changes Moho's rules:
    /// ChangeUnitArmy gives commanders and units being built
    /// (hooks/HTransferACUs.cpp). The host's, as the executable is.
    bool faf_exe() const { return faf_exe_; }
    void set_faf_exe(bool on) {
        faf_exe_ = on;
        entity_registry_.set_faf_exe(on);
    }
    /// Moho's CAiBrain::IsOpponentAIRunning: off with the process's /noai (its sim variable
    /// AI_RunOpponentAI, true by default, has no console here). The host's, not saved.
    bool run_opponent_ai() const { return run_opponent_ai_; }
    void set_run_opponent_ai(bool on) { run_opponent_ai_ = on; }
    /// The sim console's variables (Moho's TSimConVar instances): NoDamage,
    /// AI_RunOpponentAI. Saved with the game.
    SimConVars& con_vars() { return con_vars_; }
    const SimConVars& con_vars() const { return con_vars_; }
    /// CAiBrain::IsOpponentAIRunning: no /noai, and AI_RunOpponentAI on.
    bool opponent_ai_running() const { return run_opponent_ai_ && con_vars_.run_opponent_ai; }
    /// The AI brains' personality (CAiPersonality), the same for every
    /// brain: read from /lua/aipersonality.lua as the first is asked for
    /// (lua/bindings/sim/aipersonality.cpp); nullptr until then.
    const AiPersonality* ai_personality() const {
        return ai_personality_ ? &*ai_personality_ : nullptr;
    }
    void set_ai_personality(AiPersonality p) { ai_personality_ = std::move(p); }
    map::PathfindingGrid* pathfinding_grid() { return pathfinding_grid_.get(); }
    const map::PathfindingGrid* pathfinding_grid() const { return pathfinding_grid_.get(); }

    /// Block a completed structure's footprint on the pathfinding grid for as
    /// long as the unit exists (released automatically when it is removed
    /// from the registry). No-op for non-structures and repeat calls.
    void occupy_footprint(Unit& unit);

    /// The occupation grid (roadmap item 4b, Moho's COGrid): the cells
    /// structures and props stand on, one map cell each.
    const OccupancyGrid& occupancy() const { return occupancy_; }
    /// The footprint classes' path clusters (roadmap item 4c): made with
    /// the pathfinding grid, dirtied as ground is claimed and released,
    /// rebuilt kBackgroundBudget a tick. Null without a map or classes.
    PathTables* path_tables() { return path_tables_.get(); }
    const PathTables* path_tables() const { return path_tables_.get(); }
    /// The mobile units in a unit's way, as the path code asks (4c-3).
    const UnitBlockers& unit_blockers() const { return unit_blockers_; }
    size_t ground_occupant_count() const { return ground_occupants_.size(); }
    /// Entity `id` stands on `occupant`'s rects (Moho's ExecuteOccupyGround,
    /// a prop's reclaim-area claim), in place of any claim it had.
    void occupy_ground(EntityId id, GroundOccupant occupant);
    /// Its claim's rects occupied again (Moho's ExecuteOccupyGround).
    void occupy_ground_again(EntityId id);
    /// Its claim goes, and `cells` (by default the claim's rects) clear for
    /// its caps, whoever else stands there (Moho's COGrid::ReleaseOccupy).
    void release_ground(EntityId id);
    void release_ground(EntityId id, const OccupancyRect& cells);
    /// A unit's: its footprint where it stands (Moho's ReleaseOccupyGround).
    void release_ground(const Unit& unit);
    /// Its claim goes and its cells stay occupied (Moho's FootprintDown
    /// cleared).
    void drop_ground_claim(EntityId id) { ground_occupants_.erase(id); }
    /// Set or clear `r`'s cells on the grids `caps` writes, held by no
    /// occupant (Moho's COGrid::ExecuteOccupy and ReleaseOccupy of a rect).
    void occupy_cells(u8 caps, const OccupancyRect& r, bool occupied);
    /// Reserve, or free, a place a unit will come to rest (Moho's
    /// Unit::ReserveOgridRect, an aircraft's landing place).
    void reserve_ground(const OccupancyRect& r, bool reserved) { occupancy_.reserve(r, reserved); }
    /// Where `army`'s units may go: the playable area (the whole map without
    /// one, or for an army that may go anywhere when `whole_map_if_allowed`).
    OccupancyRect move_bounds(i32 army, bool whole_map_if_allowed = true) const;
    MoveArea move_area(i32 army) const;
    /// The caps footprint `fp` has centred at (wx, wz): Moho's
    /// SFootprint::FitsAt (OCCUPY_FootprintFits). None without a map.
    u8 footprint_fits_at(const blueprints::Footprint& fp, f32 wx, f32 wz) const;
    /// Moho's UnitWontFitAt. Read-only: the drive's prepass calls it on worker threads.
    bool unit_wont_fit_at(const Unit& unit, f32 x, f32 z) const;

    /// Run the entity's script OnDestroy, once (see
    /// Entity::script_destroy_notified). Both removal paths call it before
    /// the Lua table is detached, so the script still sees a live object.
    void notify_script_destroy(Entity& entity);
    /// Moho's Unit::OnDestroy and Entity::OnDestroy, as the deletion queue reaches the entity.
    void on_destroy(Entity& entity);
    /// Moho's Kill and OnDestroy: OnNotAdjacentTo with the structures it overlaps now.
    void drop_adjacency(Unit& unit);
    /// Moho's CAiTransportImpl::TransportDetachAllUnits (ai/CAiTransportImpl.cpp:1533).
    void detach_all_units(Unit& transport, bool destroy_some);
    /// ~Unit of a transport destroyed without a kill: the end of the units still aboard.
    void destroy_cargo(Unit& transport);
    /// Moho's CAiTransportImpl::TransportDetachUnit.
    void transport_detach_unit(Unit& transport, Unit& unit, const map::Terrain* terrain = nullptr);
    /// A killed unit: its army's loss, and the kill for the killer's army if
    /// it is an enemy (Moho's Unit::Kill)
    void record_unit_death(Unit& unit, i32 killer_army);

    /// Whether this entity currently blocks the grid (tests / diagnostics).
    bool occupies_footprint(EntityId entity_id) const {
        return occupied_footprints_.count(entity_id) != 0;
    }
    const map::Pathfinder* pathfinder() const { return pathfinder_.get(); }
    /// Every army's intel grids (M215g), made for the map, its armies and
    /// its fog of war (and made again should those change).
    void build_intel_grids();
    void build_spatial_grid();
    const map::IntelGrids* intel_grids() const { return intel_grids_.get(); }
    /// Intel a script gave an entity that isn't a unit: retail's VizMarker
    /// calls InitIntel(army, type, radius) to reveal an area. Painted like a
    /// unit's, until the entity goes.
    struct EntityIntel {
        struct Source {
            f32 radius = 0;
            bool enabled = false;
        };
        i32 army = -1; ///< 0-based
        std::map<std::string, Source> sources;
        // Transient sync_intel() caches (not serialized; invalidated on mutation/reload).
        bool dirty = true;
        std::array<std::pair<bool, u32>, kIntelSources> cached_wanted{};
        PaintedIntel* painted_hint = nullptr;
    };
    EntityIntel& entity_intel(EntityId id) {
        EntityIntel& ei = entity_intel_[id];
        ei.dirty = true;
        return ei;
    }
    const EntityIntel* find_entity_intel(EntityId id) const {
        const auto it = entity_intel_.find(id);
        return it != entity_intel_.end() ? &it->second : nullptr;
    }
    /// Moho's Entity::UpdateIntel (CIntel::Update), on a unit's Stopped event and on a warp.
    void update_intel(Entity& e);

    void add_temp_vision(u32 army, f32 x, f32 z, f32 radius, f32 lifetime_sec) {
        temp_visions_.push_back(
            {army, x, z, radius, static_cast<i32>(lifetime_sec * 10.0f), false});
    }

    /// Moho's recon senses (EReconFlags' low bits).
    enum ReconSense : u8 {
        kReconLOS = 1,
        kReconRadar = 2,
        kReconSonar = 4,
        kReconOmni = 8,
        kReconAll = 15,
        kReconLOSEver = 0x10,
        kReconKnownFake = 0x20,
        kReconMaybeDead = 0x40,
    };
    /// What army `viewer` senses now of entity `e` at `pos` (Moho's
    /// ReconCanDetect): nothing off the playable area; everything of its own
    /// or an ally's; else its own grids and those of every army allied to
    /// it, by the entity's layer (under the water, the water grid, sonar and
    /// omni; on it, sight, radar, sonar and omni; else sight, radar and
    /// omni), less what fields and the unit's own cloak and stealth hide.
    u8 recon_of(const Entity& e, const Vector3& pos, u32 viewer) const;
    u8 recon_of(const Entity& e, u32 viewer) const { return recon_of(e, e.position(), viewer); }
    /// ... of a point, no entity there (an effect, a decal): under the water
    /// by its height.
    u8 recon_at(const Vector3& pos, u32 viewer) const;
    /// ... of any part of a world rectangle at height `y` (GetReconFlagsForRect;
    /// a decal's bounds).
    u8 recon_in(f32 x0, f32 z0, f32 x1, f32 z1, f32 y, u32 viewer) const;
    /// Fast exact `(recon_in(...) & kReconLOS) != 0` query for decal sight checks.
    bool los_in(f32 x0, f32 z0, f32 x1, f32 z1, f32 y, u32 viewer) const;
    /// The armies whose grids army `viewer` reads: its own, and every army
    /// that calls it an ally (a bit each).
    u32 intel_sharers(u32 viewer) const;
    /// The height of the water's surface, or far below the map without water.
    f32 water_surface() const;

    // Audio
    /// The application's sound engine (not owned: it outlives the sim, and
    /// the front end plays sound too).
    void set_sound_manager(audio::SoundManager* mgr);
    audio::SoundManager* sound_manager() { return sound_manager_; }

    // Bones
    void set_bone_cache(std::unique_ptr<BoneCache> cache);
    BoneCache* bone_cache() { return bone_cache_.get(); }

    // Animation
    void set_anim_cache(std::unique_ptr<AnimCache> cache);
    AnimCache* anim_cache() { return anim_cache_.get(); }

    // Army/Brain management
    ArmyBrain& add_army(const std::string& name, const std::string& nickname);
    /// Moho's CArmyImpl::GenerateArmyStart, which its constructor runs for every army.
    void generate_army_start(ArmyBrain& brain);
    ArmyBrain* get_army(i32 index);
    const ArmyBrain* get_army(i32 index) const;
    ArmyBrain* get_army_by_name(const std::string& name);
    size_t army_count() const { return armies_.size(); }

    /// Moho's Sim::CreateUnit gate: whether `army` may make a unit that
    /// costs `cap_cost` -- yes when it ignores its cap, or its units' cost
    /// plus this stays within it. Over it, its brain hears
    /// OnUnitCapLimitReached when `tell` is set (a script's or a builder's
    /// unit; a transfer's is silent).
    bool unit_cap_allows(i32 army, f32 cap_cost, bool tell);
    /// The army's brain hears `method`, a script callback with no
    /// arguments (looked up through its class; its errors are logged).
    void brain_hears(i32 army, const char* method);

    /// Iterate armies (for range-for or indexed access).
    ArmyBrain* army_at(size_t i) {
        return i < armies_.size() ? armies_[i].get() : nullptr;
    }
    const ArmyBrain* army_at(size_t i) const {
        return i < armies_.size() ? armies_[i].get() : nullptr;
    }

    // Alliance convenience
    void set_alliance(i32 army1, i32 army2, Alliance alliance);
    void set_alliance_one_way(i32 army, i32 other, Alliance alliance);
    bool is_ally(i32 army1, i32 army2) const;
    bool is_enemy(i32 army1, i32 army2) const;
    bool is_neutral(i32 army1, i32 army2) const;
    /// Bitmask over armies 0..31 of armies considered enemies by `army` (0 if out of range).
    u32 enemy_army_mask(i32 army) const {
        if (army < 0 || static_cast<size_t>(army) >= armies_.size()) return 0;
        return armies_[static_cast<size_t>(army)]->enemy_mask();
    }

    // Armor definitions
    const ArmorDefinition& armor_definition() const { return armor_def_; }
    ArmorDefinition& armor_definition() { return armor_def_; }

    // Lua state access (for weapon/projectile updates)
    lua_State* lua_state() const { return L_; }

    /// Process-wide worker pool for deterministic read-only sim parallelism.
    osc::WorkerPool& worker_pool() const { return osc::WorkerPool::instance(); }

    /// Resolve the owning SimState for an EntityRegistry, or nullptr for standalone registries.
    static SimState* from_registry(const EntityRegistry* reg);
    bool destroying() const { return destroying_; }

    /// Fast digest of all army alliance bitmasks so speculative weapon/order/projectile
    /// commits catch direct one-way alliance changes (e.g. SetAllianceOneWay).
    u64 alliance_digest() const;

    /// Precise world-mutation epochs for speculative parallel passes (S1, S3, S4, S5).
    u64 target_world_epoch() const { return target_world_epoch_; }
    void bump_target_world_epoch() { ++target_world_epoch_; }
    u64 proj_world_epoch() const { return proj_world_epoch_; }
    void bump_proj_world_epoch() {
        ++proj_world_epoch_;
        entity_registry_.line_colliders_mut().note_delta_overflow();
    }
    void note_proj_collider_changed(const Entity& entity) {
        ++proj_world_epoch_;
        entity_registry_.line_colliders_mut().record_collider_changed(entity);
    }
    void note_proj_collider_removed(EntityId id) {
        ++proj_world_epoch_;
        entity_registry_.line_colliders_mut().record_removed(id);
    }
    u64 intel_world_epoch() const { return intel_world_epoch_; }
    void bump_intel_world_epoch() { ++intel_world_epoch_; }
    u64 order_work_epoch() const { return order_work_epoch_; }
    u64 occupancy_epoch() const { return occupancy_epoch_; }
    void bump_order_work_epoch() { ++order_work_epoch_; }
    void bump_repair_epoch() { ++repair_epoch_; }
    void bump_unit_step_world_epoch() { ++unit_step_world_epoch_; }
    void bump_platform_world_epoch() { ++platform_world_epoch_; }
    bool path_speculator_active() const noexcept { return path_speculator_.active(); }
    void note_path_blocker_entity(const Entity& entity) noexcept;
    const path::CrossArmyPathSpeculator& path_speculator() const { return path_speculator_; }
    struct SteerPrepassCounts {
        u64 hits = 0;
        u64 misses = 0;
    };
    const SteerPrepassCounts& steer_prepass_counts() const { return steer_prepass_counts_; }
    void note_steer_prepass(bool hit) {
        ++(hit ? steer_prepass_counts_.hits : steer_prepass_counts_.misses);
    }

    /// Lifecycle hooks invoked by Entity mutators (zero edits to EntityRegistry required).
    void on_entity_registered(Entity& entity);
    void on_entity_unlinking(Entity& entity);
    void on_entity_destroyed_flag(Entity& entity);
    void on_entity_army_changed(Entity& entity);
    void on_entity_shape_changed(Entity& entity);
    void on_entity_coords_advanced(Entity& entity);
    void mark_raised_platforms_grid_dirty() { raised_platforms_grid_dirty_ = true; }

    /// The live shields, kept as they come, move and go; rebuilt after a load.
    const ShieldIndex& shields() const;
    const std::vector<Entity*>& shield_entities() const { return shields().all(); }

    /// Diagnostic parity switches: force speculative parallel passes onto serial execution.
    void set_force_serial_weapons(bool on) { force_serial_weapons_ = on; }
    void set_force_serial_orders(bool on) { force_serial_orders_ = on; }
    void set_force_serial_projectiles(bool on) { force_serial_projectiles_ = on; }
    void set_force_serial_recon(bool on) { force_serial_recon_ = on; }
    void set_force_serial_units(bool on) { force_serial_units_ = on; }

    /// One beat, Moho's Sim::AdvanceBeat: its commands, its tick unless the game is paused or
    /// over, then the deletion queue, the effects, the Lua collection and the checksum.
    void tick();

    /// Called at the end of every beat, whoever runs it (the game loop, the
    /// lockstep session, a test harness): the renderer's snapshots hang here.
    void set_beat_observer(std::function<void(const SimState&)> fn) {
        beat_observer_ = std::move(fn);
    }
    /// Moho's Sim::Printf: a console line the beat's sync carries to the user side.
    void print_line(std::string line) { print_lines_.push_back(std::move(line)); }
    std::vector<std::string> take_print_lines() { return std::exchange(print_lines_, {}); }
    u32 tick_count() const { return tick_count_; }
    /// The beats begun (Moho's mCurBeat): the commands' clock.
    u32 beat_count() const { return beat_count_; }
    /// How many post-loads (kPostLoadCallback) this sim has run: a loaded
    /// game builds its interface once its own has (the window's wait).
    u32 post_loads_run() const { return post_loads_run_; }
    void note_post_load() { ++post_loads_run_; }
    /// A loaded game's post-load, in the next beat; the game is unpaused, as retail loads a
    /// save made on pause.
    void schedule_post_load();
    void end_pause() {
        paused_by_ = -1;
        single_step_ = false;
    }
    f64 game_time() const { return game_time_; }

    // --- Command scheduling (deterministic / lockstep-ready) ---
    // All player/AI/network orders can be routed through the scheduler so they
    // apply in a fixed future beat, in a canonical order, identically on every
    // client. tick() dispatches the commands due for its beat.
    CommandScheduler& command_scheduler() { return command_scheduler_; }
    const CommandScheduler& command_scheduler() const { return command_scheduler_; }

    /// Beats of delay between submitting an order and it executing (0 = next
    /// beat). Multiplayer raises this to cover network round-trip.
    void set_command_delay(u32 ticks) { command_delay_ = ticks; }
    u32 command_delay() const { return command_delay_; }

    /// Submit an order for `unit_ids` from `source`, to execute after the
    /// command delay. Returns the beat it will run in.
    u32 schedule_command(u32 source, const std::vector<EntityId>& unit_ids,
                         const UnitCommand& command, bool clear_existing);

    /// The army a command source plays (-1: none, an observer's), for the
    /// focus army it starts with. What it may command is the armies' command
    /// sources (below).
    void set_source_army(u32 source, i32 army) { source_armies_[source] = army; }
    const std::map<u32, i32>& source_armies() const { return source_armies_; }

    // --- Command sources (Moho's SSTIArmyVariableData::mValidCommandSources) ---
    /// The game numbers its command sources: from now on an army takes
    /// orders and callbacks only from the sources it lists (none until
    /// given), as Moho's armies do from their launch. Before it (a bare sim:
    /// tests, tools) every source may act for every army.
    void begin_command_sources();
    bool command_sources_known() const { return command_sources_known_; }
    /// Add or remove `source` among the ones `army` takes commands from
    /// (FAF's SetCommandSource). Ignored for an army that doesn't exist.
    void set_command_source(i32 army, u32 source, bool valid);
    bool army_has_command_source(i32 army, u32 source) const;
    /// `army`'s command sources, ascending.
    std::vector<u32> army_command_sources(i32 army) const;
    /// The source whose order or callback is running (Moho's
    /// mCurCommandSource); kEngineSource (none) between them.
    u32 current_command_source() const { return current_command_source_; }
    /// Moho's Sim::OkayToMessWith(army): the running source may command
    /// `army` -- one in the game that lists it -- or cheats are on. (Every
    /// army, before the sources are known.)
    bool okay_to_mess_with(i32 army);
    /// A source left the game (Moho's OnCommandSourceTerminated): no army
    /// takes its commands any more, and an army left with none is abandoned:
    /// its brain's AbandonedByPlayer runs (retail's calls OnDefeat; FAF's may
    /// share the army with allies instead). A brain without one is defeated
    /// outright, as is (before the sources are known) the army the source
    /// plays.
    void terminate_command_source(u32 source);
    void set_command_source_name(u32 source, std::string name) {
        command_source_names_[source] = std::move(name);
    }
    /// Moho's Sim::GetCurrentCommandSourceName.
    std::string current_command_source_name() const;
    /// Moho's console variable sim_ReportCheats, for the process.
    static bool report_cheats() { return report_cheats_; }
    static void set_report_cheats(bool on) { report_cheats_ = on; }
    /// Whether the game may cheat (sim::cheats_allowed).
    void set_cheats_enabled(bool on) { cheats_enabled_ = on; }
    /// Moho's Sim::CheatsEnabled.
    bool cheats_enabled();
    /// Whether cheats are on, unlogged (the user session's copy of it).
    bool cheats_option() const { return cheats_enabled_; }
    /// The army (0-based, -1 none) whose stats each beat's Sync carries as
    /// __ArmyStats: Moho's Sim::mSyncArmy, which SetArmyStatsSyncArmy sets
    /// (retail's ArmyStats.lua, through ExecLuaInSim). Not saved, as Moho's
    /// isn't.
    i32 sync_army() const { return sync_army_; }
    void set_sync_army(i32 army) { sync_army_ = army; }
    /// SubmitXMLArmyStats() asked for the army stats document: Moho's
    /// Sim::mRequestXMLArmyStatsSubmit, which the beat's Sync takes to build
    /// it for the user side. Not saved, as Moho's isn't.
    void request_xml_army_stats() { xml_army_stats_requested_ = true; }
    bool take_xml_army_stats_request() { return std::exchange(xml_army_stats_requested_, false); }
    /// The UI's selection as the last beat's Sync left it, in ascending ids:
    /// Moho's Sim::mSyncFilter.maskB, which CWldSession::SetSelection hands the
    /// sim driver at each change and Sim::Sync copies in (SyncQueue carries it
    /// here). DebugGetSelection reads it. Local to each peer, as Moho's: a
    /// peer's own player's selection, a replay's viewer's.
    const std::vector<EntityId>& debug_selection() const { return debug_selection_; }
    /// Sorted and without repeats, as Moho's id set holds them.
    void set_debug_selection(std::vector<EntityId> ids);
    // --- The sim's own thread (OE-134) ---
    /// A tick runs on the sim's thread: until it is collected, nothing else
    /// may read the live sim (the UI reads its last published snapshot).
    void set_ticking_elsewhere(bool on) { ticking_elsewhere_ = on; }
    bool ticking_elsewhere() const { return ticking_elsewhere_; }


    // --- The game's pause (M218f), as Moho's sim takes it ---
    /// `source` asks to pause, in a beat every peer shares: taken unless
    /// the game is paused already or the source's timeouts are spent; a
    /// taken pause spends one. From that beat on, beats run no tick until a
    /// source resumes it.
    void request_pause(u32 source);
    void resume(u32 source);
    /// Paused, the beat that applies it runs its tick.
    void single_step(u32 source);
    // --- A network game's save (OE-128) ---
    /// A save was asked for (kSaveGameCallback) in this tick: the game is
    /// saved as `name` once it ends (LockstepSession takes it).
    void request_save(std::string name, u32 source = kEngineSource) {
        save_request_ = std::move(name);
        save_request_source_ = source;
    }
    std::optional<std::string> take_save_request() {
        std::optional<std::string> out = std::move(save_request_);
        save_request_.reset();
        return out;
    }
    /// Command source that requested the most recent network save.
    u32 last_save_request_source() const { return save_request_source_; }

    /// Paused: the source that paused (-1: not paused).
    i32 paused_by() const { return paused_by_; }
    bool paused() const { return paused_by_ >= 0; }
    /// The pauses taken so far: the current one's serial, while paused.
    u32 pause_serial() const { return pause_serial_; }
    /// A source's pause timeouts (-1: unlimited, the default).
    void set_pause_timeouts(u32 source, i32 timeouts) { pause_timeouts_[source] = timeouts; }
    i32 pause_timeouts(u32 source) const {
        const auto it = pause_timeouts_.find(source);
        return it == pause_timeouts_.end() ? -1 : it->second;
    }
    /// Whether a pause holds until resumed, or (a replay recorded before
    /// resumes were commands) resumes at once.
    void set_pause_holds(bool holds) { pause_holds_ = holds; }
    /// The army `source` plays (-1: none, an observer's); unmapped, the
    /// army numbered as it.
    i32 army_of_source(u32 source) const {
        const auto it = source_armies_.find(source);
        return it == source_armies_.end() ? static_cast<i32>(source) : it->second;
    }

    /// Whether the next beat may run yet (always true in single-player; in
    /// lockstep, false until every peer has confirmed its command frame).
    bool ready_to_run_next_beat() const { return command_scheduler_.ready_to_run(beat_count_ + 1); }

    // --- Multiplayer local-command routing ---
    // In single-player, player/AI orders apply to their units directly. In
    // multiplayer (lockstep), a client's *local human* orders must instead be
    // handed to the network session so they are broadcast to every peer and
    // scheduled to run on a common future tick — otherwise the clients desync.
    // AI / sim-internal orders stay direct: every client runs the same
    // deterministic AI, so those orders are already identical everywhere and
    // must NOT be re-broadcast (that would double-apply them).
    //
    // The game loop installs a LocalCommandSink (pointing at
    // LockstepSession::submit_local) and raises `human_input_active_` only around
    // local human input (InputHandler and the human UI-command drain).
    // `route_command` forwards to the sink while human input is active and MP is
    // on; otherwise it applies the order directly this instant.
    using LocalCommandSink = std::function<void(const std::vector<EntityId>& unit_ids,
                                                const UnitCommand& command, bool clear_existing)>;
    void set_local_command_sink(LocalCommandSink sink) {
        local_command_sink_ = std::move(sink);
    }
    void clear_local_command_sink() {
        local_command_sink_ = nullptr;
        local_callback_sink_ = nullptr;
    }

    /// A UI script's SimCallback. Moho runs these in the sim, as commands:
    /// in multiplayer it goes to the local callback sink (the lockstep
    /// session broadcasts it and every peer runs it in the same beat); in
    /// single-player it is scheduled for the next beat. Either way it runs
    /// in a beat, before its tick.
    void submit_callback(SimCallbackEntry callback);
    /// Schedule a SimCallback from `source` after the command delay; returns
    /// the beat it will run in. Recorded in a replay like any command.
    u32 schedule_callback(u32 source, SimCallbackEntry callback);
    using LocalCallbackSink = std::function<void(SimCallbackEntry)>;
    void set_local_callback_sink(LocalCallbackSink sink) { local_callback_sink_ = std::move(sink); }
    /// Run a SimCallback now: an engine-handled ProcessInfo, else FA's
    /// /lua/SimCallbacks.lua DoCallback(name, args, units). Called for due
    /// callbacks at the start of a beat.
    void run_sim_callback(const SimCallbackEntry& cb);
    /// True once a network command sink is installed (i.e. this is a networked
    /// multiplayer session rather than local single-player).
    bool multiplayer() const { return static_cast<bool>(local_command_sink_); }

    void set_human_input_active(bool on) { human_input_active_ = on; }
    bool human_input_active() const { return human_input_active_; }

    /// Route an order for `unit_ids`. In multiplayer, local human orders (those
    /// issued while human input is active) go to the network sink to be
    /// broadcast + scheduled; every other order (single-player, or a
    /// deterministic AI/sim order under multiplayer) applies directly now.
    /// Returns the command id an order applied now went into queues with
    /// (a fresh one unless it came with its own), which is what Issue* hands
    /// scripts for IsCommandDone; 0 for a scheduled order, a Stop, a factory
    /// command, or one no unit took.
    u32 route_command(const std::vector<EntityId>& unit_ids, const UnitCommand& command,
                      bool clear_existing, UnitTarget target = UnitTarget::Kept);
    /// The source whose player's orders get ids from its own pool, as Moho's
    /// ISSUE_Command packs the issuing source into the id it allocates.
    void set_issuing_source(u32 source) { issuing_source_ = source; }
    /// Whether `unit` takes `command` as it is issued: Moho checks each unit
    /// of an order and leaves out one that can't carry it out
    /// (func_ProcessUnitCommand). Checked here for some of its order types.
    bool takes_command(const Unit& unit, const UnitCommand& command,
                       bool clear_existing = false) const;
    /// As above, for a queue that ends in `last` (null when empty): with the
    /// orders not yet applied. `rejected`: set when a load is refused because
    /// the transport can't carry the unit.
    bool takes_command(const Unit& unit, const UnitCommand& command, bool clear_existing,
                       const UnitCommand* last, bool* rejected = nullptr) const;
    /// The target point of an order's target unit, drawn as the order is made: one for all its
    /// units, whatever the order (Moho's CUnitCommand decodes its target with
    /// CAiTarget::UpdateTarget, which calls Unit::PickTargetPoint).
    void pick_target_point(UnitCommand& command);
    /// The order's unit or blip given up for the place of a target point it picks
    /// (CAiTarget::GetTargetPosGun).
    void aim_at_target_point(UnitCommand& command);
    /// The one command an order's units share, made as the first of them takes it (Moho's
    /// IssueCommandToSelectedUnitsImpl).
    UnitCommand make_command(UnitCommand order, UnitTarget target = UnitTarget::Kept);
    /// An order naming a blip keeps it, aimed at its unit (CAiTarget::UpdateTarget).
    void aim_at_blip(UnitCommand& command) const;
    /// `fallen`, a structure that died: its army's REBUILDER units whose Guard names it are to
    /// rebuild it (Moho's Unit::LookForStructureRebuilder; Unit::queue_rebuild).
    void look_for_rebuilders(const Unit& fallen);
    /// Whether a live unit still has the command in its queue.
    bool command_queued(u32 command_id) const;
    /// Whether Moho's CUnitCommand still exists (IsCommandDone is its
    /// negation): until the end of the beat in which no unit holds it.
    bool command_alive(u32 command_id) const;
    struct QueueWithPending {
        std::vector<UnitCommand> orders;
        std::vector<bool> pending; ///< each order's: not applied yet
    };
    /// Moho's UserCommandQueue with its pending edits applied
    std::map<EntityId, QueueWithPending> queues_with_pending() const;
    struct CommandToRetarget {
        const Unit* unit = nullptr;
        UnitCommand* command = nullptr;
        bool front = false;
    };
    /// Sim::SetCommandTarget / CUnitCommand::SetTarget: the order moves for
    /// all its units, a formation keeping its shape; whether it moved.
    /// `picks`: the stream a new target unit's target point is drawn from (null for a preview).
    bool retarget_command(const SimCallbackEntry& cb, const std::vector<CommandToRetarget>& orders,
                          std::optional<std::pair<f32, f32>> footprint, SimRandom* picks) const;
    /// A player's order for the units they selected, as Moho's UI issues it
    /// (M206k): a move, patrol or transport call goes to the RALLYPOINT
    /// units among them (factories) as a factory command -- their rally
    /// orders -- and to the rest as an order. Routed like route_command.
    void route_player_command(const std::vector<EntityId>& unit_ids, const UnitCommand& command,
                              bool clear_existing);
    /// Whether a player's order of `type` joins `unit`'s rally orders, as a
    /// factory command, rather than its own queue: a move, patrol or
    /// transport call to a RALLYPOINT unit. The rule route_player_command
    /// routes by, and so the queue an order's anchor is read from.
    static bool joins_rally_orders(const Unit& unit, CommandType type);
    /// CUnitCommand::Move, as `unit` starts `cmd`: the first of the order's units to do so lays
    /// them out in its formation
    void join_formation(const Unit& unit, const UnitCommand& cmd);
    /// The formation `cmd`'s units share; none while only one unit has the order
    const Formation* formation_of(const UnitCommand& cmd) const;
    /// The middle of the cell `unit` has in `cmd`'s formation, its own without a slot; none
    /// without a formation. `under_way`: the unit is in it, whose units leave it their places.
    std::optional<Vector3> formation_place(const Unit& unit, const UnitCommand& cmd,
                                           bool under_way);
    /// CFormationInstance::GetFormationPosition, the formation centred on (x, z)
    std::optional<std::array<f32, 2>> formation_spot(const Unit& unit, const UnitCommand& cmd,
                                                     f32 x, f32 z, bool under_way);
    /// CFormationInstance::SetCoords
    void centre_formation(const UnitCommand& cmd, f32 x, f32 z);
    /// Moho's mFormationLeadRef (CAiFormationInstance::GetLeader)
    EntityId formation_leader(const Unit& unit, const UnitCommand& cmd) const;
    /// A factory command (Moho's UNIT_IssueFactoryCommand): each unit that
    /// keeps rally orders takes it, clearing them first when `clear_existing`.
    void apply_factory_command(const std::vector<EntityId>& unit_ids, const UnitCommand& command,
                               bool clear_existing);

    // --- Replay recording / playback ---
    // With recording on, every scheduled command is captured into a Replay that
    // (thanks to lockstep determinism) reproduces the match when re-fed into a
    // fresh sim.
    /// Record from now on: every command the sim applies, in the beat it
    /// applies it, and the checksum after every beat, with the game's seed
    /// and setup. A replay replays the game from its start.
    void set_recording(bool on);
    bool recording() const { return recording_; }
    const Replay& recorded_replay() const { return recorded_replay_; }
    /// The setup this game started from, for its recording.
    void set_game_setup(GameSetup setup);
    /// Playing a replay: player input is dropped, since the replay's
    /// commands are the game's only input.
    void set_playback(bool on) { playback_ = on; }
    bool playback() const { return playback_; }

    /// Re-submit a recorded command stream into this sim's scheduler. Commands
    /// carry their original beats, so running the sim replays them in
    /// order. Also restores the recorded command delay / victory condition.
    void queue_replay(const Replay& replay);
    /// Load a saved game (M208): its recording plays as a replay's does,
    /// player input dropped, up to the beat it was saved on (its
    /// final_beat); from the end of that beat the game is the player's
    /// again. Orders it holds for later beats (given before the save, not
    /// yet run) run when they fall due.
    void start_resume(const Replay& saved);
    /// A loaded game restored from its snapshot (M208c): the save's history
    /// up to its beat is this game's recording, as if it had been played
    /// here. Its orders for later beats are the restored scheduler's: they
    /// join the recording as they run.
    void adopt_history(const Replay& saved);
    /// Catching up a loaded game. It is not a replay: SessionIsReplay()
    /// stays false.
    bool resuming() const { return resume_beat_ != 0; }
    /// The game began from a saved game, restored (adopt_history) or caught
    /// up (start_resume). Moho's session for a loaded save isn't being
    /// recorded (CSavedGame::CreateSinglePlayerSessionInfo), so
    /// SessionIsBeingRecorded answers false, though this sim records on: its
    /// history is what a later save writes. A session fact: no checksum or
    /// snapshot holds it.
    bool loaded_from_save() const { return loaded_from_save_; }

    // Game end state
    bool game_ended() const { return game_ended_; }
    void set_game_ended(bool v) { game_ended_ = v; }
    /// Moho's mGameOver: game_ended() latched as a beat ends. From then on
    /// beats run no tick (faf-re Sim::AdvanceBeat).
    bool game_over() const { return game_over_; }

    /// Whether the scenario's scripts decide the game (retail and FAF fork
    /// /lua/victory.lua's CheckVictory from BeginSession): then they call
    /// OnDefeat/OnVictory/OnDraw and EndGame, and the engine only keeps its
    /// own adjudication (update_victory) for data without a victory script.
    bool script_victory() const { return script_victory_; }
    void set_script_victory(bool v) { script_victory_ = v; }
    const std::string& victory_condition() const { return victory_condition_; }
    void set_victory_condition(std::string mode);
    VictoryMode victory_mode() const { return victory_mode_; }
    bool sandbox_victory() const { return victory_mode_ == VictoryMode::Sandbox; }
    const std::string& share_condition() const { return share_condition_; }
    void set_share_condition(std::string mode);
    ShareMode share_mode() const { return share_mode_; }
    void set_fog_of_war(const std::string& mode);
    FogMode fog_mode() const { return fog_mode_; }

    /// "No Rush" for the first `seconds` of game time (<= 0: none), each army's
    /// zone `radius` about its start and its no_rush_offset (Moho's
    /// CArmyImpl no-rush fields).
    void set_no_rush(f32 seconds, f32 radius);
    f32 no_rush_seconds() const { return no_rush_seconds_; }
    f32 no_rush_radius() const { return no_rush_radius_; }
    bool no_rush_active() const {
        return no_rush_seconds_ > 0.0f &&
               static_cast<f32>(game_time_) < no_rush_seconds_;
    }
    /// Whether `at` lies outside army `army`'s No Rush zone while No Rush
    /// runs (Moho's IsOutsideArmyNoRushRadius).
    bool outside_no_rush(i32 army, const Vector3& at) const;

    /// The army the player plays and watches (SetFocusArmy; -1 an observer):
    /// Moho's sync filter's focus army.
    i32 focus_army() const;

    /// Whether the focus army won, lost, or the game is still in progress.
    /// Returns: 0 = in progress, 1 = victory, 2 = defeat, 3 = draw.
    i32 player_result() const;

    /// Force an army into the Defeat state and dispose its units per the share
    /// rule. Idempotent + bounds-checked. Used when a networked peer drops so the
    /// match resolves (the survivor wins) instead of hanging. A no-op once the
    /// game has ended, so a player leaving the score screen can't rewrite the
    /// result on the other peers.
    void defeat_army(i32 army);

    /// Kill a unit as Moho does: its script's Kill (OnKilled plays the death
    /// out and destroys it). A unit without a script object is removed.
    /// `damage_type`: the type OnKilled is given, as Moho's own Unit::Kill
    /// passes one (with its instigator, if any, and no excess); none: a
    /// script's bare Kill().
    void kill_unit(Unit& unit, const char* damage_type = nullptr,
                   const Entity* instigator = nullptr);
    /// Whether a KillSelf order takes `unit`: finished, and its script's
    /// CheckCanBeKilled agrees (Moho's ProcessIssuedUnitCommand).
    bool takes_kill_self(const Unit& unit) const;

    /// Number of alliance-connected "teams" still in the game (non-civilian,
    /// non-defeated armies grouped by their alliance graph). Exposed for tests
    /// and diagnostics.
    i32 surviving_team_count() const;

    /// The parts of the sync checksum, hashed separately so a divergence
    /// says what diverged: the random stream (an extra or missing roll
    /// shows the tick it happens), the armies (state, stored economy), and
    /// the entities (id, army, position, health, in id order).
    /// The sim's authoritative state, hashed by domain, so a desync report
    /// names what diverged, not only that something did. Each is FNV-1a over
    /// its state in id order; the total covers them all but threads.
    struct ChecksumParts {
        u64 rng = 0;            ///< the sim's random stream
        u64 armies = 0;         ///< the tick; each army's state, resources, rates, platoons
        u64 entities = 0;       ///< every entity: id, army, destroyed, pose, health, build
        u64 units = 0;          ///< settings, layer, dying, transport, work, silo, economy, facing,
                                ///< stats, states, script flags, veterancy, collision detectors,
                                ///< aircraft flight, circling and idle landing, vertical event
        u64 orders = 0;         ///< every unit's command queue, runtime state included
        u64 navigation = 0;     ///< navigator goals and status, velocities, heading; with Moho
                                ///< pathing its navigators, finders, queues and dirty clusters
        u64 weapons = 0;        ///< targets, ground attacks, fire and target-check clocks,
                                ///< enabled, script-set range/rate/damage/layers
        u64 projectiles = 0;    ///< velocity, target, lifetime, tracking
        u64 shields = 0;        ///< on or off (their health is an entity's)
        u64 economy_events = 0; ///< progress, done, cancelled
        u64 terrain = 0;        ///< the heightfield's digest (its flattenings included)
        /// Live script threads: which, and when they wake. Not compared: the
        /// trace's alone. Retail's sim scripts fork threads by the focus army,
        /// which each client sets for itself, and Moho's checksum hashes no
        /// Lua threads.
        u64 threads = 0;
        u32 total() const;
        static constexpr size_t kCount = 11;
        /// The compared domains in order, with their names (kNames).
        std::array<u64, kCount> values() const;
        static constexpr std::array<const char*, kCount> kNames = {
            "rng",     "armies",      "entities", "units",          "orders", "navigation",
            "weapons", "projectiles", "shields",  "economy_events", "terrain"};
    };
    ChecksumParts checksum_parts() const;
    /// The checksum of the beat just run: computed once however many ask
    /// (the trace, the recording, the lockstep session), as it walks every
    /// unit's weapons and orders.
    const ChecksumParts& beat_checksum() const;

    /// Deterministic checksum of the authoritative sim state (the parts
    /// above, and the tick). Two sims fed identical inputs on the same
    /// build produce identical checksums; a divergence signals a desync.
    /// This is the primitive lockstep multiplayer uses to detect
    /// out-of-sync clients, and validates single-player determinism.
    u32 compute_sync_checksum() const;

    /// Write each beat's checksum and its parts as a line of text
    /// ("tick total", each compared domain of ChecksumParts, then threads,
    /// hex, after a "#" header naming them) -- a trace two runs can be compared by
    /// (tools/checksum_diff.py names the first domain that differs). Null
    /// stops it.
    void set_checksum_trace(std::ostream* out) {
        checksum_trace_ = out;
        checksum_trace_header_ = false;
    }
    /// Write every entity's synced state, and the RNG's, at ticks [from, to]
    /// to `out`, floats as their exact bits. Two platforms' dumps diff to
    /// the entity where their games part (--entity-trace).
    /// Write every random number drawn at ticks [from, to] to `out`, with
    /// the script call site that drew it (--rng-trace): where two
    /// platforms' draws part, their games did.
    void set_rng_trace(std::ostream* out, u32 from, u32 to) {
        rng_trace_ = out;
        rng_trace_from_ = from;
        rng_trace_to_ = to;
    }
    void set_entity_trace(std::ostream* out, u32 from, u32 to) {
        entity_trace_ = out;
        entity_trace_from_ = from;
        entity_trace_to_ = to;
    }
    /// Write each ground unit's steering decisions to `out`, a line each
    /// ("STEER t=<tick> <blueprint> <event>"): the waypoints its navigator sets
    /// and the meetings it resolves and how, as the original's /synclog does
    /// (--steer-log; tools/moho_probes/drivegrid/steer_diff.py). Null stops it.
    void set_steer_log(std::ostream* out) { steer_log_ = out; }
    std::ostream* steer_log() const { return steer_log_; }

    // --- Deterministic sim RNG ---
    // Any sim randomness (e.g. weapon firing spread) must draw from this seeded
    // stream so every lockstep client rolls identically. The host chooses the
    // seed and broadcasts it; single-player uses the fixed default.
    /// Seed the game's random stream (before anything rolls: boot scripts
    /// do too). A recording keeps it, so a replay can seed the same way.
    void set_seed(u64 s) {
        seed_ = s;
        sim_random_.seed(s);
    }
    u64 seed() const { return seed_; }
    bool moho_random() const { return sim_random_.mt19937(); }
    void set_moho_random(bool on) {
        sim_random_.set_mt19937(on);
        sim_random_.seed(seed_);
    }
    /// The session's one random stream: weapons, scripts' Random.
    /// Deterministic from the seed and the calls made on it.
    SimRandom& random() { return sim_random_; }
    const SimRandom& random() const { return sim_random_; }
    u32 sim_rand() { return sim_random_.next_u32(); }
    f32 sim_rand_range(f32 lo, f32 hi) { return sim_random_.range(lo, hi); }

    static constexpr f64 SECONDS_PER_TICK = 0.1;
    /// Every this many ticks the sim forces a full collection of its Lua
    /// state, as Moho's Sim::AdvanceBeat does (faf-re Sim.cpp). After the
    /// first beat's these are its only collections (lua_setmanualgc, M208c):
    /// Lua 5.0 also collects when its heap doubles, which the late game's
    /// never did, and which would fall on different ticks on different
    /// builds (see SimState::tick). The heap is mostly live
    /// (about 150 MB late in a four-AI game), and half of it is the
    /// blueprints: frozen (lua_freeze) and swept lazily, a collection costs
    /// about 30 ms there, not 70 (M224g).
    static constexpr u32 LUA_GC_PERIOD_TICKS = 70;
    /// A collection marks at once and sweeps its objects a slice a beat
    /// (M224g: lua_sweepstep), starting on the beat after the mark's: so its
    /// pause is the mark alone. Work counts a live object 1 and a freed one 8;
    /// the sweep is shared evenly over 20 beats (SWEEPBEATS, lgc.c), and this
    /// is the most one beat takes on.
    static constexpr int LUA_SWEEP_SLICE = 80'000;

    /// Global sim generation — incremented each time a SimState is constructed.
    /// Used by entity handle safety to detect stale references across reloads.
    /// A downed aircraft meeting `surface` ("Terrain" or "Water"): its OnImpact (Moho's
    /// CUnitMotion::CalcMoveBallistic). A unit whose script can't play the death out (no
    /// OnImpact, or one that failed) is destroyed.
    void crash_impact(Unit& unit, const char* surface);
    /// Destroy the stored units of carriers that went this tick (M206q).
    void destroy_orphaned_stored_units();
    /// Moho's KillCleanup for the units killed this tick, army by army.
    void kill_cleanup();
    /// Moho's deletion queue at the end of the beat, then its EntityDB::Purge.
    void run_deletion_queue();
    /// Moho's CCommandDB::PublishSyncData after the purge: an order that no unit or factory holds
    /// is gone, and a sim order's serial given back.
    void delete_unheld_commands();

    static u32 sim_generation() { return s_sim_generation_; }
    static void increment_sim_generation() { ++s_sim_generation_; }

    /// Moho's CCommandDB::AddIssueData and the CUnitCommand it makes: an order without an id
    /// takes the sim's, 0x80000000 | its pool's serial (given back once no unit or factory holds
    /// the order), and every order its mInstanceSerial.
    void number_command(UnitCommand& command);
    u32 next_player_command_id() const;

    // VFX / IEffect registry
    /// Which armies see a decal or splat as it is made (M212c; Moho's
    /// CDecalBuffer::CreateHandle), a bit per army.
    u32 decal_sight(const DecalSpec& spec) const;
    /// A decal or splat effect just made: update_decal_sight looks at it
    /// until its sight can't change any more.
    void track_decal(u32 effect_id) { unsettled_decals_.push_back(effect_id); }
    /// Track `effect_id` only if future ticks can still change its visibility mask.
    void track_decal_if_unsettled(u32 effect_id, const DecalSpec& spec, u32 seen_by);
    /// Combined non-virtual decal_sight() + track_decal_if_unsettled() for hot CreateSplatOnBone.
    u32 init_decal_sight(u32 effect_id, const DecalSpec& spec);
    IEffectRegistry& effect_registry() { return effect_registry_; }
    const IEffectRegistry& effect_registry() const { return effect_registry_; }

    // Economy event registry
    EconomyEventRegistry& economy_events() { return economy_events_; }
    /// Moho's CEconomyEvent::ProcessTick, in its unit's stage-A step.
    void step_economy_events(Unit& unit) {
        if (stepping_events_.empty()) return;
        step_economy_events_impl(unit);
    }
    void step_economy_events_impl(Unit& unit);

    // Resource deposits
    void add_resource_deposit(const ResourceDeposit& d) { resource_deposits_.push_back(d); }
    const std::vector<ResourceDeposit>& resource_deposits() const { return resource_deposits_; }

    // Camera shake events (consumed by renderer each frame)
    void add_camera_shake(const CameraShakeEvent& e) { camera_shake_events_.push_back(e); }
    const std::vector<CameraShakeEvent>& camera_shake_events() const { return camera_shake_events_; }
    void clear_camera_shake_events() { camera_shake_events_.clear(); }
    void add_camera_follow(const CameraFollowEvent& e) { camera_follow_events_.push_back(e); }
    const std::vector<CameraFollowEvent>& camera_follow_events() const {
        return camera_follow_events_;
    }

    // Death events (consumed by renderer for explosion VFX)
    struct DeathEvent {
        f32 x, y, z;    // world position
        f32 scale;       // explosion scale (from unit footprint)
        i32 army;        // army index (for army-colored flash)
    };
    void add_death_event(f32 x, f32 y, f32 z, f32 scale, i32 army) {
        death_events_.push_back({x, y, z, scale, army});
    }
    const std::vector<DeathEvent>& death_events() const { return death_events_; }
    void clear_death_events() { death_events_.clear(); }

    /// A one-shot world sound a script played this tick (entity, unit or
    /// weapon PlaySound): Moho's SAudioRequest. The audio side filters it
    /// against the player's view and plays it; the sim never learns whether
    /// it did.
    struct SoundRequest {
        InternedString bank, cue, lod_cutoff;
        Vector3 pos;
        bool underwater = false; ///< a sub's or seabed unit's
        EntityId entity_id{};
    };
    void request_sound(const SoundRequest& r) { sound_requests_.push_back(r); }
    const std::vector<SoundRequest>& sound_requests() const { return sound_requests_; }

    // Playable area bounds (set by SetPlayableRect Lua call)
    void set_playable_rect(f32 x0, f32 z0, f32 x1, f32 z1) {
        playable_x0_ = x0; playable_z0_ = z0;
        playable_x1_ = x1; playable_z1_ = z1;
        has_playable_rect_ = true;
        bump_target_world_epoch();
        bump_intel_world_epoch();
    }
    bool has_playable_rect() const { return has_playable_rect_; }
    f32 playable_x0() const { return playable_x0_; }
    f32 playable_z0() const { return playable_z0_; }
    f32 playable_x1() const { return playable_x1_; }
    f32 playable_z1() const { return playable_z1_; }

    /// A structure blueprint's placement rules, from `read` the first time
    /// they are asked for: blueprints don't change during a game (Moho
    /// places by its typed copies), and the AI asks for the same few with
    /// every candidate site it tries.
    template <typename Read>
    const PlacementRules& placement_rules(const std::string& bp_id, Read read) const {
        auto it = placement_rules_.find(bp_id);
        if (it == placement_rules_.end()) it = placement_rules_.emplace(bp_id, read()).first;
        return it->second;
    }

    /// Army `army`'s influence map (M207b), made on first use; null without a
    /// map (terrain) or army.
    InfluenceMap* influence_map(i32 army);
    /// The playable area in `map`'s cells, for an "on map" threat query.
    CellRect playable_cells(const InfluenceMap& map) const;
    /// Whether army `army` has ever had entity `id` in line of sight (Moho's
    /// RECON_LOSEver): kept while the entity lives.
    /// One army's recon of a unit, as its last recon tick leaves it:
    /// LOSNow (vision, which a cloak defeats), radar and sonar (which
    /// stealth defeats), omni (which defeats both).
    struct EntityVisSnapshot {
        bool vision = false;
        bool radar = false;
        bool sonar = false;
        bool omni = false;
        bool any() const { return vision || radar || sonar || omni; }
    };
    static constexpr u32 MAX_VIS_ARMIES = 16;
    /// Every army's recon of unit `id` as its last recon tick left it, or null
    /// (not a unit, or no grids).
    const std::array<EntityVisSnapshot, MAX_VIS_ARMIES>* entity_recon(EntityId id) const {
        const auto it = prev_entity_vis_.find(id);
        return it == prev_entity_vis_.end() ? nullptr : &it->second;
    }
    // Moho's ReconBlip::mReconDat[army].mReconFlags: set by the army's ReconTick only.
    EntityVisSnapshot recon_flags(EntityId id, u32 army) const {
        const auto it = prev_entity_vis_.find(id);
        if (it == prev_entity_vis_.end() || army >= MAX_VIS_ARMIES) {
            return {};
        }
        return it->second[army];
    }
    // Sim::AdvanceBeat: army tick % N runs ReconTick (FR sim/Sim.cpp:10565-10585).
    u32 recon_army() const {
        return armies_.empty() ? 0 : static_cast<u32>(tick_count_ % armies_.size());
    }

    const std::map<EntityId, ReconBlip>& recon_blips() const { return blips_; }
    const ReconBlip* find_blip(EntityId id) const;
    /// The blip army `army` holds of `unit` (Moho's ReconGetBlip), or null.
    const ReconBlip* blip_of(const Unit& unit, u32 army) const;
    /// CAiTarget::GetEntity for a real blip: its unit while the unit is in the sim, else `id`.
    EntityId blip_target(EntityId id) const;
    /// CAiTarget::GetEntity of a blip: its mCreator.
    const Unit* blip_unit(const ReconBlip& blip) const;
    /// ReconBlip::GetTargetPoint.
    Vector3 blip_target_point(const ReconBlip& blip, i32 target_point) const;
    /// Moho's HasActiveJamming.
    bool jams(const Unit& unit) const { return active_jammer_blips(unit) > 0; }
    /// CAiReconDBImpl::ReconGetJamingBlips.
    void jamming_blips(const Unit& unit, u32 army, std::vector<const ReconBlip*>& out) const;

    /// A fake blip an army holds, where it is now and what the army makes of
    /// it (Moho's CAiReconDBImpl::UpdateBlip for a fake).
    struct HeldFake {
        EntityId jammer{};          ///< the jamming unit
        EntityId blip{};
        const Unit* unit = nullptr; ///< it, until the sim moves on
        u32 viewer = 0;             ///< the army holding it (0-based)
        u32 index = 0;              ///< which of the jammer's fakes the army holds
        Vector3 position;
        bool sensed = false; ///< the army's sight, omni, radar or sonar reach it
        /// RECON_KnownFake: the army can tell it from real
        bool known_fake = false;
    };
    /// The fakes army `viewer` holds (every army's: -1), by jammer, army and
    /// index.
    std::vector<HeldFake> held_fakes(i32 viewer = -1) const;
    /// A fake of `jammer` at `pos` lies off the playable area inset by the
    /// jammer's larger footprint side (UpdateBlip's STIMap::IsWithin).
    bool fake_off_map(const Unit& jammer, const Vector3& pos, u32 army) const;
    /// Whether army `army`'s weapons may pick unit `u` (Moho's
    /// Unit::UpdateBlipsInRange keeps only what the army's recon database
    /// has a blip of): it senses it now, by any sense, its allies' included;
    /// or `u` is a structure it has seen. With
    /// the fog off every unit is known.
    bool weapons_know(const Unit& u, u32 army) const;
    /// RECON_LOSEver of army `army`'s blip of `u`: every unit's with the fog off.
    bool los_ever(const Unit& u, u32 army) const;
    /// Whether army `army`'s last recon tick had Omni detection on unit `u`.
    bool has_omni_intel(const Unit& u, u32 army) const;

    /// FlushIntelInRect(x0, z0, x1, z1): every army forgets its blips of
    /// units within the rect (edges in), as Moho's
    /// CAiReconDBImpl::ReconFlushBlipsInRect (faf-re) -- what it saw there,
    /// ever or now, lost with OnIntelChange for each sense, but for blips
    /// under the water (layer Sub or None), which stay. Units still sensed
    /// get new blips on the next recon pass. Retail's campaign clears what a
    /// scripted reveal showed with it (ScenarioFramework.ClearIntel).
    void flush_intel_in_rect(i32 x0, i32 z0, i32 x1, i32 z1);
    /// A flush raised this tick, for the renderer's memory of the world:
    /// the rect (which also takes the structures it remembers that are
    /// gone), and each unit whose blips were lost, with a bit per army that
    /// lost one, in id order.
    struct IntelFlushEvent {
        i32 x0 = 0, z0 = 0, x1 = 0, z1 = 0;
        std::vector<std::pair<EntityId, u32>> forgotten;
    };
    const std::vector<IntelFlushEvent>& intel_flush_events() const { return intel_flush_events_; }

    /// `pos` kept to where a unit of `army` may go: the playable area, or
    /// the whole map for an army that ignores it (M209,
    /// SetIgnorePlayableRect). No army (-1): the playable area.
    Vector3 clamp_to_playable(const Vector3& pos, i32 army) const;
    /// `target` kept as Moho's CUnitMotion::SetTarget keeps a motion's target: to the
    /// playable rect, else to the map.
    Vector3 keep_motion_target(const Vector3& target, i32 army) const;

    bool is_valid_teleport_destination(const Unit& unit,
                                       const Vector3& destination) const;

private:
    u32 take_sim_command_id();
    /// Whether an order's target lies where Moho's ProcessIssuedUnitCommand
    /// lets the unit's army send it: on the map (STIMap::IsWithin) and in its
    /// No Rush zone.
    bool target_allowed(const Unit& unit, const UnitCommand& command) const;
    UnitCommand with_formation(const std::vector<EntityId>& unit_ids, UnitCommand command) const;
    void lay_out(Formation& formation);
    std::array<f32, 2> formation_free_place(Formation& formation, const Unit& unit,
                                            const UnitCommand& cmd, std::array<f32, 2> at,
                                            bool under_way);
    /// Per-issue batch cache for repeats_only_order (stack-local to route_command
    /// and dispatch_due_commands so re-entrant script issues never alias).
    struct RepeatOrderBatch {
        std::vector<EntityId> ordered_ids;
        bool ids_ready = false;
        std::unordered_map<u32, std::pair<u64, bool>> cache;
    };
    /// Whether a cleared `order` to `unit_ids` repeats the unit's only order,
    /// which Moho's ProcessIssuedUnitCommand then drops.
    bool repeats_only_order(const Unit& unit, const UnitCommand& order,
                            const std::vector<EntityId>& unit_ids,
                            RepeatOrderBatch* batch = nullptr) const;
    /// Whether `unit` takes `order` as it is issued to `unit_ids` (Moho's
    /// UNIT_IssueCommand): a transport that can't carry it hears
    /// OnTransportReject, and past 500 orders a queued one is not taken.
    bool issue_takes(Unit& unit, const UnitCommand& order, bool clear_existing,
                     const std::vector<EntityId>& unit_ids, RepeatOrderBatch* batch = nullptr);
    /// Moho's RetargetReverseLoadUnits: the transport of `unit_ids` a reverse
    /// load goes to (`order`'s assigned_id), and its target.
    std::vector<EntityId> reverse_load_units(const std::vector<EntityId>& unit_ids,
                                             UnitCommand& order);
    /// ProcessIssuedUnitCommand's TransportReverseLoadUnits arm over the
    /// order's units.
    bool reverse_load_taken(Unit& unit, const UnitCommand& order,
                            const std::vector<EntityId>& unit_ids);
    Vector3 clamp_to_map(const Vector3& pos) const;
    /// `pos` kept to the playable area (clamp_to_playable(pos, army)'s
    /// case for an army that keeps to it).
    Vector3 clamp_to_playable(const Vector3& pos) const {
        if (!has_playable_rect_) return pos;
        Vector3 clamped = pos;
        if (clamped.x < playable_x0_) clamped.x = playable_x0_;
        if (clamped.x > playable_x1_) clamped.x = playable_x1_;
        if (clamped.z < playable_z0_) clamped.z = playable_z0_;
        if (clamped.z > playable_z1_) clamped.z = playable_z1_;
        return clamped;
    }

    /// Moho's CArmyImpl::OnTick up to its brain: the army's economy, its stats
    /// triggers and its unit-cap stats.
    void tick_army_economy(size_t index);
    void fire_stat_triggers(ArmyBrain& army);
    /// Moho's CArmyImpl::OnTick, each army in turn: its economy, with Moho
    /// pathing its navigators and steering, its units' weapons, its path
    /// searches.
    void tick_armies();
    void navigate_units(const std::vector<EntityId>& ids);
    void tick_army_weapons(std::span<Unit* const> units, SimContext& ctx);
    /// The enemies about each unit whose weapons looked for one (Unit::look_about). Nothing moves
    /// while weapons tick, so they are as they were at the look, on any number of threads.
    void gather_near_enemies(std::span<Unit* const> units);
    /// Moho's stage B: each unit's orders, in creation order.
    void tick_unit_orders();
    /// Moho's stage A (CTaskStage::UserFrame over Entity::TaskTick): each entity in the walk's
    /// order steps; an attached one waits for its parent and follows it.
    void update_entities();
    Entity* attach_parent(const Entity& e) const;
    void follow_parent(Entity& e, const Entity& parent);
    Entity::Walk step_entity(Entity& e, bool attached, SimContext& ctx,
                             const ProjectileSpeculativeStep* proj_spec = nullptr,
                             const LineColliderGrid* line_grid = nullptr,
                             bool proj_spec_delta_verified = false,
                             const UnitStepPrepass* unit_prepass = nullptr,
                             const SurfaceCollisionHits* col_hits = nullptr,
                             bool unit_spatial_valid = false, bool unit_platform_valid = false,
                             bool unit_prop_valid = false, bool unit_stationary_fast = false);
    /// What follows a unit separation or no-rush moved after the walk follows it again.
    void refollow_attached();
    struct Followed {
        EntityId id{};
        EntityId parent{};
        Entity* e_ptr = nullptr;
        const Entity* parent_ptr = nullptr;
        Vector3 at;
        Quaternion facing;
    };
    std::vector<Followed> followed_;
    u64 follow_destroy_epoch_ = 0;
    /// Ground units that overlap are pushed apart (M203b): an idle unit
    /// makes way for a moving one, otherwise the smaller gives more, and a
    /// held one (SetImmobile) doesn't move. Submerged units meet only each
    /// other. A push never takes a unit where its layer can't go.
    void separate_ground_units();
    void update_visibility();
    /// This tick's look at the decals (CDecalBuffer::CleanupTick): one army
    /// in turn may come to see those it didn't.
    void update_decal_sight();
    /// The decals whose sight may still change, in the order they were made
    /// (the rest are settled, and walking every effect a tick for them was
    /// a twentieth of a late game's sim).
    std::vector<u32> unsettled_decals_;
    /// Influence maps (M207b): the army whose turn it is (tick % army
    /// count) reports what its intel sees to its map, after the visibility
    /// pass, as Moho's recon tick does.
    void feed_influence_map();
    /// Each army's map updates every 30 ticks, army i when tick % 30 == i,
    /// at the start of the tick as Moho's army OnTick does.
    void update_influence_maps();
    void dispatch_due_commands();
    /// The beat's tick, Moho's AdvanceBeat from ++mCurTick to AdvanceCoords.
    void advance_tick();
    void end_beat(bool ticked);
    /// A Stop order given with clearing: the unit drops its orders, and the
    /// one under way (a factory's build, an enhancement), then stops.
    void stop_unit(Unit& unit);
    /// Moho's CArmyImpl::CleanUpPlatoons, each army's at the start of the
    /// tick: a platoon without a unique name that holds no unit, and a
    /// DisbandOnIdle one whose squads are idle (its units go back to the
    /// pool first), are destroyed. Its script's OnDestroy empties its
    /// trash, ending its AI thread.
    void clean_up_platoons();
    void update_victory();
    /// Dispose of a just-defeated army's units per the active share condition.
    void dispose_defeated_army(i32 army);
    /// Give a unit to `army` (a defeated army's share): true when it went.
    bool give_unit(Unit& unit, i32 army);
    /// Recipient army index for unit transfer on defeat, or -1 to destroy.
    i32 find_share_recipient(i32 defeated_army) const;
    /// Count alliance-connected components among the given (alive) army indices.
    i32 count_alliance_components(const std::vector<i32>& army_indices) const;
    void request_economy_events(size_t index);
    void sweep_ferry_beacons();
    void tick_economy_events();
    void fire_on_intel_change(const ReconBlip& blip, u32 army_idx, const char* recon_type,
                              bool val);
    void fire_on_detected_by(EntityId entity_id, u32 army_idx);
    Vector3 jam_offset(const Unit& u);
    /// Moho's GetActiveJammerBlipCount.
    u32 active_jammer_blips(const Unit& u) const;
    struct NewBlip {
        EntityId unit{};
        bool fake = false;
        u8 flags = 0;
        bool fresh = false;
        bool blip = true;
    };
    ReconBlip* blip_at(EntityId id);
    std::vector<EntityId> held_blips(const Unit& u, u32 army) const;
    ReconBlip& find_or_create_blip(Unit& u, u32 army, bool fake);
    void update_blip(ReconBlip& blip, const Unit* source, u32 army, u8 flags);
    void update_blips(Unit& u, u32 army, u8 flags, std::vector<NewBlip>& pending);
    void clear_blip(ReconBlip& blip, u32 army);
    void delete_blip(ReconBlip& blip, u32 army);
    void delete_blips(const Unit& u, u32 army);
    void destroy_if_unused(ReconBlip& blip);
    void check_intel_events(const ReconBlip& blip, u32 army, u8 was, u8 now);
    bool blip_place_seen(const ReconBlip& blip, u32 army) const;
    void confirm_orphans(u32 army);
    void drop_gone_sources(u32 army);
    void generate_new_blips(u32 army, const std::vector<NewBlip>& pending);
    void refresh_blips();
    void advance_blips();
    void purge_blips(const std::vector<EntityId>& ids);
    /// Every unit in id order: `rest(unit)` for those `settled(unit)` is false for. That is asked
    /// on the workers when there are enough units, so it may write only what is that unit's own.
    template <typename Settled, typename Rest>
    void for_each_unsettled_unit(const Settled& settled, const Rest& rest);
    /// The units alive, by army, then id: the order Moho's ReconTick walks them in (EntId).
    void fill_units_by_army(std::vector<std::pair<EntityId, Unit*>>& out) const;
    void recon_tick(u32 army);
    void forget_gone(u32 army);
    bool holds_blip(const Entity& e, u32 army) const;
    void sync_unit_recon_masks();

    /// The intel each entity paints, brought up to date (Moho's handles:
    /// enable, disable, radius, moving and stopping) before the recon pass.
    void sync_intel();
    /// Paint (+1) or rub out (-1) a handle of `army`'s intel.
    void paint_intel(i32 army, IntelSource source, const Vector3& pos, u32 radius, i8 delta);
    /// Move a painted handle of `army`'s intel from `from` to `to` via crescent delta raster.
    void paint_intel_move(i32 army, IntelSource source, const Vector3& from, const Vector3& to,
                          u32 radius);
    /// The armies' senses before counters, at `pos` (GetNewReconFor of the
    /// sharers).
    u8 recon_senses(const Vector3& pos, u32 sharers, bool below, bool sonar) const;
    /// Less what the viewer's counter grids and the unit's own cloak and
    /// stealth hide (ApplyReconCounters).
    u8 recon_counters(const Vector3& pos, u32 viewer, u8 senses, const Unit* unit) const;
    /// recon_of, the viewer's sharers given (the pass works them out once).
    u8 recon_detect(const Entity& e, const Vector3& pos, u32 viewer, u32 sharers) const;

    lua_State* L_;
    // Declared before entity_registry_ so it outlives the registry and its
    // entities during ~SimState() destruction.
    bool destroying_ = false;
    // Declared before entity_registry_ so it outlives the registry that holds a
    // SimRandom* into it (registry destruction must not see a dead RNG).
    SimRandom sim_random_;                    // deterministic, seeded per game
    u64 seed_ = SimRandom::kDefaultSeed;      // what set_seed was given
    EntityRegistry entity_registry_;
    BoundedProps bounded_props_;
    ThreadManager thread_manager_;
    blueprints::BlueprintStore* blueprint_store_;
    std::unordered_map<std::string, std::shared_ptr<const ProjectileBlueprintInfo>>
        projectile_info_;
    std::vector<EntityId> ferry_beacons_;
    bool checksum_trace_header_ = false;
    mutable ChecksumParts beat_checksum_;
    mutable u32 beat_checksum_beat_ = 0;
    mutable bool beat_checksum_valid_ = false;
    std::map<u32, i32> source_armies_; // see set_source_army
    bool command_sources_known_ = false;         // see begin_command_sources
    std::map<i32, std::set<u32>> army_sources_;  // army -> its command sources
    u32 current_command_source_ = kEngineSource; // see current_command_source
    bool cheats_enabled_ = false;
    std::map<u32, std::string> command_source_names_;
    inline static std::atomic<bool> report_cheats_{false};
    i32 sync_army_ = -1;
    bool xml_army_stats_requested_ = false; // see request_xml_army_stats
    /// See debug_selection: Moho's Sim::mSyncFilter.maskB, local to each peer,
    /// so outside the game's state: not checksummed, saved, recorded or
    /// replayed (no command carries it).
    std::vector<EntityId> debug_selection_;
    i32 paused_by_ = -1;               // see request_pause
    u32 pause_serial_ = 0;
    bool single_step_ = false;
    std::map<u32, i32> pause_timeouts_;
    bool pause_holds_ = true;
    std::unique_ptr<map::Terrain> terrain_;
    std::unique_ptr<map::PathfindingGrid> pathfinding_grid_;
    /// Footprints this sim has marked on the grid, by entity id (lookup only;
    /// never iterated, so the unordered order cannot leak into the sim).
    struct Footprint { f32 x, z, size_x, size_z; };
    std::unordered_map<EntityId, Footprint> occupied_footprints_;
    OccupancyGrid occupancy_;
    std::unordered_map<EntityId, GroundOccupant> ground_occupants_;
    /// One cluster map a footprint class over terrain_ and occupancy_
    /// (roadmap item 4c), made with the pathfinding grid.
    std::unique_ptr<PathTables> path_tables_;
    /// Shared transient prepare_move search cache across navigating units.
    PrepareMoveCache prepare_move_cache_;
    /// Transient cross-army path-queue speculator active during `tick_armies()`.
    path::CrossArmyPathSpeculator path_speculator_;
    SteerPrepassCounts steer_prepass_counts_;
    /// Transient latch: run full predicate scan for `effect_registry_.destroy_detached` on the
    /// first beat and immediately after `StateIO::load`, then O(destroyed) every beat thereafter.
    bool effect_detached_full_scan_ = true;
    UnitBlockers unit_blockers_{*this};
    DebugCanvas debug_canvas_;           // see debug_canvas
    std::vector<DebugLine> debug_lines_; // see debug_canvas
    bool moho_pathing_ = true;
    bool faf_exe_ = false; // see faf_exe
    bool run_opponent_ai_ = true;                 // see run_opponent_ai
    SimConVars con_vars_;                         // see con_vars
    std::optional<AiPersonality> ai_personality_; // see ai_personality
    f32 nav_personal_pos_max_distance_ = 50.0f;   // see navigator_personal_pos_max_distance
    /// Stored units whose carrier is gone, destroyed at a safe point of the
    /// tick (destroy_orphaned_stored_units).
    std::vector<EntityId> stored_to_destroy_;

    /// Registry unregister hook: run the script's OnDestroy and release what
    /// the entity holds in the sim (its footprint, weapons, storage).
    void on_entity_unregistered(Entity& entity);
    /// At the end of the beat, before an unregistered entity is freed: sever
    /// its Lua table (and handles made since) from the C++ object.
    void release_script_handle(Entity& entity);

    std::unique_ptr<map::Pathfinder> pathfinder_;
    std::unique_ptr<map::IntelGrids> intel_grids_;
    std::map<EntityId, PaintedIntel> painted_intel_; ///< by entity id
    u32 intel_pass_ = 0;
    audio::SoundManager* sound_manager_ = nullptr;
    std::function<void(const SimState&)> beat_observer_;
    std::vector<std::string> print_lines_;
    std::ostream* checksum_trace_ = nullptr;
    std::ostream* entity_trace_ = nullptr;
    std::ostream* steer_log_ = nullptr;
    std::ostream* rng_trace_ = nullptr;
    u32 rng_trace_from_ = 0;
    u32 rng_trace_to_ = 0;
    u64 rng_trace_draws_ = 0;
    static void trace_rng_draw(void* ctx, u64 value);
    u32 entity_trace_from_ = 0;
    u32 entity_trace_to_ = 0;
    void write_entity_trace() const;
    std::unique_ptr<BoneCache> bone_cache_;
    std::unique_ptr<AnimCache> anim_cache_;
    ArmorDefinition armor_def_;
    IEffectRegistry effect_registry_;
    EconomyEventRegistry economy_events_;
    std::vector<std::pair<EntityId, EconomyEvent*>> stepping_events_;
    std::vector<std::vector<Unit*>> tick_armies_scratch_; // persistent scratch for tick_armies()
    std::vector<u32> rally_held_scratch_; // persistent scratch for delete_unheld_commands()
    std::vector<std::unique_ptr<ArmyBrain>> armies_;
    u32 tick_count_ = 0;
    u32 beat_count_ = 0;
    u32 post_loads_run_ = 0; ///< the host's count (post_loads_run), not game state
    /// A save asked for in this tick (request_save): taken between ticks.
    std::optional<std::string> save_request_;
    u32 save_request_source_ = kEngineSource;
    std::atomic<bool> ticking_elsewhere_{false}; ///< the host's (set_ticking_elsewhere)
    f64 game_time_ = 0.0;
    CommandScheduler command_scheduler_;
    u32 command_delay_ = 0;
    LocalCommandSink local_command_sink_;   // set → networked multiplayer
    LocalCallbackSink local_callback_sink_; // set → networked multiplayer
    bool human_input_active_ = false;        // raised around local human input
    Replay recorded_replay_;
    bool recording_ = false;
    bool playback_ = false;
    u32 resume_beat_ = 0; // a loaded game's saved beat, until it is reached
    bool loaded_from_save_ = false;

    // Temporary vision areas (scrying, Eye of Rhianne)
    struct TempVision {
        u32 army;
        f32 x, z, radius;
        i32 remaining_ticks;
        bool painted; ///< in its army's vision grid
    };
    std::vector<TempVision> temp_visions_;
    std::map<EntityId, EntityIntel> entity_intel_; ///< by entity id: painted in id order
    IdPool sim_command_ids_;
    std::set<u32> sim_commands_; ///< the serials of the sim's orders still held
    std::set<u32> player_commands_; ///< the ids of the players' orders still held
    std::map<u32, Formation> formations_; ///< by command id
    std::vector<u32>
        pending_command_checks_;       ///< transient: command ids created/released since last GC
    std::vector<u32> prev_rally_held_; ///< transient: sorted rally command ids from last tick
    bool command_gc_full_scan_ = true; ///< transient: force full scan once after init/load
    u32 next_command_serial_ = 1;
    u32 issuing_source_ = 0;
    u32 player_commands_issued_ = 0;
    bool game_ended_ = false;
    bool game_over_ = false;
    bool script_victory_ = false;
    std::string victory_condition_ = "demoralization";
    VictoryMode victory_mode_ = VictoryMode::Demoralization;
    std::string share_condition_ = "shareuntildeath";
    ShareMode share_mode_ = ShareMode::ShareUntilDeath;
    FogMode fog_mode_ = FogMode::Explored;
    f32 no_rush_seconds_ = 0.0f;   // 0 = No Rush disabled
    f32 no_rush_radius_ = 75.0f;   // default confinement radius (game units)
    std::vector<CameraShakeEvent> camera_shake_events_;
    std::vector<CameraFollowEvent> camera_follow_events_;
    std::vector<ResourceDeposit> resource_deposits_;
    std::vector<DeathEvent> death_events_;
    std::vector<SoundRequest> sound_requests_;
    std::vector<IntelFlushEvent> intel_flush_events_;
    std::string build_ghost_bp_;
    f32 build_ghost_foot_x_ = 1.0f;
    f32 build_ghost_foot_z_ = 1.0f;
    f32 playable_x0_ = 0, playable_z0_ = 0;
    f32 playable_x1_ = 0, playable_z1_ = 0;
    bool has_playable_rect_ = false;
    mutable std::unordered_map<std::string, PlacementRules> placement_rules_; ///< lookup only

    static u32 s_sim_generation_;

    // Per-entity per-army previous visibility for OnIntelChange detection
    std::unordered_map<EntityId, std::array<EntityVisSnapshot, MAX_VIS_ARMIES>> prev_entity_vis_;

    // Per entity, a bit per army that has ever had it in line of sight
    // (see los_ever). Looked up, never walked.
    std::unordered_map<EntityId, u32> los_ever_;

    std::map<EntityId, ReconBlip> blips_;
    u64 next_blip_seq_ = 1;
    /// CAiReconDBImpl::mTempBlips.
    std::array<std::vector<EntityId>, MAX_VIS_ARMIES> orphans_;
    // Transient recon/blip tracking scratch (rebuilt on StateIO::load in build_intel_grids).
    std::vector<std::pair<EntityId, Unit*>> recon_units_scratch_;
    u32 gone_full_scan_mask_ = 0;

    // Precise world-mutation epochs for speculative parallel passes (S1, S2, S3, S4, S5).
    u64 alliance_epoch_ = 1;
    std::atomic<u64> target_world_epoch_{1};
    u64 proj_world_epoch_ = 1;
    u64 intel_world_epoch_ = 1;
    u64 order_work_epoch_ = 1;
    u64 repair_epoch_ = 1;
    u64 occupancy_epoch_ = 1;
    u64 unit_step_world_epoch_ = 1;
    u64 prop_world_epoch_ = 1;
    u64 platform_world_epoch_ = 1;
    u64 terrain_epoch_ = 1;

    mutable ShieldIndex shields_;
    mutable bool shields_dirty_ = true;

    // S2a: spatial bitset acceleration for raised-platform structures (32u cells).
    struct RaisedPlatformBox {
        f32 min_x = 0.0f;
        f32 min_z = 0.0f;
        f32 max_x = 0.0f;
        f32 max_z = 0.0f;
        const Unit* unit = nullptr;
    };
    void rebuild_raised_platform_grid(const std::vector<Unit*>& platforms) const;
    mutable std::vector<RaisedPlatformBox> raised_platform_boxes_;
    mutable std::vector<u64> raised_platform_cells_;
    mutable u32 raised_platform_grid_w_ = 0;
    mutable u32 raised_platform_grid_h_ = 0;
    mutable size_t raised_platform_cached_count_ = 0;
    mutable bool raised_platforms_grid_dirty_ = true;

    // S5: dirty-tracked unit list in (army, EntityId) order for recon_tick (caches Unit* to skip
    // find()).
    mutable bool units_by_army_dirty_ = true;
    mutable std::vector<std::pair<EntityId, Unit*>> units_by_army_cache_;

    // Speculative-vs-forced-serial parity switches (tests only; false by default).
    bool force_serial_weapons_ = false;
    bool force_serial_orders_ = false;
    bool force_serial_projectiles_ = false;
    bool force_serial_recon_ = false;
    bool force_serial_units_ = false;

public:
    // Build preview ghost (set by UI, consumed by renderer)
    void set_build_ghost(const std::string& bp_id, f32 foot_x, f32 foot_z) {
        build_ghost_bp_ = bp_id;
        build_ghost_foot_x_ = foot_x;
        build_ghost_foot_z_ = foot_z;
    }
    void clear_build_ghost() { build_ghost_bp_.clear(); }
    const std::string& build_ghost_bp() const { return build_ghost_bp_; }
    f32 build_ghost_foot_x() const { return build_ghost_foot_x_; }
    f32 build_ghost_foot_z() const { return build_ghost_foot_z_; }

    /// A blip's Lua object, made on first use as /lua/sim/Blip.lua's Blip.
    void push_blip(lua_State* L, EntityId id);
};

} // namespace osc::sim
