#pragma once

#include "core/open_table.hpp"
#include "core/types.hpp"
#include "core/prefetch.hpp"
#include "sim/collision_cells.hpp"
#include "sim/entity_id.hpp"
#include "sim/fnv.hpp"
#include "sim/id_pool.hpp"
#include "sim/line_collider_grid.hpp"
#include "sim/sim_random.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace osc::map {
class Terrain;
}

namespace osc::sim {

class Entity;
class Projectile;
class Prop;
class Unit;
enum class CommandType : u8;
struct Fnv;
struct StaticPropTable;

/// Pointer-stable chunked slab arena for Projectile objects, owned by EntityRegistry.
/// Slots never move across slab growth and raw Projectile* pointers are never bit-tagged.
class ProjectilePool {
public:
    static constexpr size_t kSlabSlots = 512;

    ProjectilePool();
    ~ProjectilePool();
    ProjectilePool(const ProjectilePool&) = delete;
    ProjectilePool& operator=(const ProjectilePool&) = delete;

    /// Construct a fresh Projectile in a pool slot (reusing a freed slot if available).
    Projectile* acquire();
    /// Destroy `p` and return its slot to the free list (called strictly after
    /// EntityRegistry::collect_garbage invokes release_script_handle).
    void release(Projectile* p) noexcept;

    size_t slab_count() const noexcept { return slabs_.size(); }
    size_t live_count() const noexcept { return live_count_; }
    size_t free_count() const noexcept { return free_list_.size(); }

private:
    struct Slab;
    std::vector<std::unique_ptr<Slab>> slabs_;
    std::vector<void*> free_list_;
    size_t live_count_ = 0;
};

/// Custom deleter for EntityRegistry-owned pointers: returns pooled Projectiles to
/// their owning ProjectilePool and deletes heap-allocated entities normally.
struct EntityDeleter {
    ProjectilePool* pool = nullptr;
    void operator()(Entity* e) const noexcept;
    void operator()(Projectile* p) const noexcept;
};

using EntityPtr = std::unique_ptr<Entity, EntityDeleter>;
using ProjectilePtr = std::unique_ptr<Projectile, EntityDeleter>;

class EntityRegistry {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    static constexpr u32 CELL_SIZE = 32;
    /// Props have their own, finer grid: a forest puts hundreds in a CELL_SIZE cell.
    static constexpr u32 PROP_CELL_SIZE = 4;
    /// Per-army weapon targeting grid (16u cells, inline coords for cache locality).
    static constexpr u32 TARGET_CELL_SIZE = 16;
    static constexpr size_t kTargetArmySlots = 32;
    static constexpr size_t kTargetOverflowSlot = kTargetArmySlots;
    static constexpr size_t kTargetTotalSlots = kTargetArmySlots + 1;

    EntityRegistry();
    ~EntityRegistry();

    /// Allocate a fresh Projectile from this registry's pointer-stable ProjectilePool.
    /// Register it via register_entity(std::move(p)); dropping it before registration
    /// safely returns its slot to the pool.
    ProjectilePtr create_projectile();
    const ProjectilePool& projectile_pool() const { return projectile_pool_; }

    /// Register an entity (pool-backed or heap-backed) and assign it a unique ID. Returns the ID.
    ///
    /// Its Moho id is EntityDB::DoReserveId's: a family and source in the
    /// high bits (a unit its army << 20; a projectile (army | 0x100) << 20; a prop
    /// 0x2FF << 20; a shield (army | 0x400) << 20; any other (army | 0x500) << 20; no
    /// army is 255), and the pool's serial: its least released one free again, else
    /// its next.
    EntityId register_entity(EntityPtr entity);
    EntityId register_entity(std::unique_ptr<Entity> entity);
    /// Moho's id of the entity keyed `id`.
    static u32 moho_id(EntityId id) { return id.moho(); }
    /// The live entity Moho numbers `moho`; none if there is none.
    EntityId live_id(u32 moho) const;
    /// Of the unit's army's blip pool, (army | 0x300) << 20 (ReconBlip's ctor).
    EntityId reserve_blip_id(i32 army);
    void release_blip_id(EntityId id);
    void queue_blip_deletion(EntityId id) { deletion_queue_.push_back(id); }

    /// Remove an entity by ID: Moho's EntityDB::Purge. The deletion queue
    /// (destroy, purge_destroyed) comes here, so the unregister hook sees each
    /// entity exactly once, while still valid.
    void unregister_entity(EntityId id);

    /// Moho's Entity::Destroy: the entity is marked (BeenDestroyed) and queued, once, and stays
    /// registered, found and in the grids until the queue is run at the end of the beat.
    void destroy(Entity& entity);
    /// The next entity of the deletion queue, first in first out; none when it is empty.
    EntityId take_destroyed();
    /// Unregister everything the deletion queue holds, in its order (a sim runs OnDestroy first).
    void purge_destroyed();
    /// Moho's IdPool::Update on every pool, the tail of EntityDB::Purge: a serial released
    /// kIdHeldBeats updates ago is free again.
    void update_id_pools();
    static constexpr size_t kIdHeldBeats = IdPool::kHeldUpdates;

    /// Moho's stage A list (CTaskStage): the order the entities step in, kept from walk to walk.
    std::vector<EntityId>& walk() { return walk_; }
    const std::vector<EntityId>& walk() const { return walk_; }
    void wake(Entity& entity);

    /// Moho's stage B, the units' order threads: the order units run their orders in. A unit
    /// joins at the end when made, and again when an event wakes its staged thread.
    const std::vector<EntityId>& orders() const { return orders_; }
    Unit* orders_unit(size_t at) const;
    void wake_orders(Unit& unit);
    /// Ask for what the orders stage reads of the units after the one at `at`, before it is run.
    void prefetch_orders(size_t at) const noexcept;
    void set_orders_running(const Unit* unit) { orders_running_ = unit; }
    void compact_orders();

    /// Into the sync checksum: the registry's own state that decides what
    /// comes next though no entity shows it.
    /// - The collision cells' link count. Each entity's link is mixed with
    ///   the entity, and the links' order is the order a rect query (and
    ///   crowd steering) finds entities in.
    /// - The walk's order, as a snapshot keeps it, and the units' order list.
    /// - The deletion queue.
    /// - Each id pool: its next serial, the serials free again, those held
    ///   by beat, and each serial's generation, which decide the next ids.
    void fingerprint(Fnv& f) const;

    /// Called for each entity just before it is removed. SimState uses it to
    /// release what the entity owns outside the registry (its Lua table's
    /// pointer back to C++, a structure's pathfinding footprint).
    using UnregisterHook = std::function<void(Entity&)>;
    void set_unregister_hook(UnregisterHook hook) { unregister_hook_ = std::move(hook); }

    /// Look up an entity by ID. Returns nullptr if not found.
    Entity* find(EntityId id) const;

    /// Whether `e` is a registered entity, asked without reading it: a Lua
    /// handle's pointer may be a platoon's, a brain's, or a freed entity's.
    bool holds(const void* e) const { return live_.contains(e); }
    /// Whether `e` is an entity unregistered since the last collect_garbage
    /// (its memory, and a script's handle to it, live to the beat's end).
    bool departed(const void* e) const {
        for (const auto& dead : graveyard_)
            if (dead.get() == e) return true;
        return false;
    }

    /// Number of active entities.
    size_t count() const { return live_count_; }
    /// The registered entities of each of Moho's id families (an id's top
    /// four bits: 0 unit, 1 projectile, 2 prop, 3 blip, 4 shield, 5 other),
    /// as Moho's EntityDB counts them for its engine statistics. Reads the
    /// ids alone.
    std::array<u32, 16> family_counts() const;

    /// Monotonic counter incremented on every unregister_entity() / clear(), allowing
    /// loops that hold Entity* across callbacks to skip redundant find(id) checks.
    u64 destroy_epoch() const noexcept { return destroy_epoch_; }

    /// Monotonic counter incremented whenever a projectile's `shooters` list changes.
    u64 proj_shooter_epoch() const noexcept { return proj_shooter_epoch_; }
    void bump_proj_shooter_epoch() noexcept { ++proj_shooter_epoch_; }

    /// Entity IDs marked destroyed since the last clear_destroyed_this_tick() call
    /// (for O(destroyed) effect detachment in SimState::tick).
    std::span<const EntityId> destroyed_this_tick() const noexcept { return destroyed_this_tick_; }
    void clear_destroyed_this_tick() noexcept { destroyed_this_tick_.clear(); }

    /// Collect live non-destroyed projectiles within `radius` of (x, z) into `out` (cleared first),
    /// sorted in ascending EntityId order (matching collect_in_radius).
    void projectiles_in_radius_into(f32 x, f32 z, f32 radius, std::vector<Projectile*>& out) const;

    /// Live armed (!weapons().empty()) units belonging to `army` (0 <= army < kIndexedArmies),
    /// in canonical registration (creation) order.
    const std::vector<Unit*>& armed_army_units(i32 army) const;
    const std::vector<Unit*>& armed_overflow_army_units() const;
    void note_unit_armed(Unit& unit) const;

    /// Live units that have an allocated `UnitEconomy` sidecar, globally and per-army, in
    /// canonical registration order (skips combat units without economy in
    /// econ_zero/update_economy).
    const std::vector<Unit*>& econ_units() const;
    const std::vector<Unit*>& econ_army_units(i32 army) const;
    void note_unit_has_economy(Unit& unit) const;

    /// Cached Moho GetArmyUnitCostTotal for `army` (exact f32 sum in registration order,
    /// recomputed only when a unit of `army` registers/dies/destroys/transfers/changes cap_cost).
    f32 army_unit_cost_total(i32 army) const;
    void note_army_unit_cost_dirty(i32 army) const noexcept;

    /// Free the entities unregistered since the last call. An unregistered
    /// entity leaves every lookup immediately but its memory lives until
    /// here: scripts routinely destroy a unit from inside one of its own
    /// callbacks (a structure finishing its upgrade replaces itself), and the
    /// C++ frame that ran the callback is still inside that unit's update.
    /// SimState calls this at the end of each tick, with `release` to cut
    /// each one's Lua handle first (as Moho's deletion queue, drained at the
    /// end of the beat, frees a destroyed entity). `release` may run scripts;
    /// what they unregister is freed the next time.
    void collect_garbage(const std::function<void(Entity&)>& release = {});

    /// Initialize spatial hash grid. Must be called after map dimensions are known.
    /// If not called, collect_in_radius/collect_in_rect fall back to O(N) scan.
    void init_spatial_grid(u32 map_width, u32 map_height);

    /// Called by Entity::advance_coords when its committed transform changes.
    void notify_moved(Entity& entity, bool moved);
    /// Called by Entity::set_army when an entity changes army while registered.
    void notify_army_changed(Entity& entity, i32 old_army, i32 new_army);

    /// Moho's collision cells, for its rect queries (GetUnitsInRect,
    /// GetReclaimablesInRect). init_spatial_grid sizes them.
    CollisionCells& collision_cells() { return cells_; }
    const CollisionCells& collision_cells() const { return cells_; }
    /// Prop-free 16u spatial grid for projectile and collision-beam line queries.
    const LineColliderGrid& line_colliders() const { return line_colliders_; }
    LineColliderGrid& line_colliders_mut() { return line_colliders_; }
    /// Commit every entity's move in the order of Moho's coordinate list, Sim::mCoordEntities.
    void advance_coords();
    /// Record an entity whose pending/last transform or velocity needs advance_coords().
    void mark_coord_dirty(Entity& entity);
    /// Moho's ListLinkBefore(&mCoordEntities): `e` goes to the list's tail.
    void coords_to_tail(Entity& e);
    /// The same for one not in the list (Moho's ListIsSingleton test before it).
    void coords_join(Entity& e);
    /// CArmyImpl::SetAlliance: every entity of `army` goes to the tail, in id order.
    void coords_army_to_tail(i32 army);
    /// Sim::Sync's Entity::Sync: a unit stays in the list, a prop until it stands still,
    /// any other entity leaves.
    void coords_end_beat() { ++coord_beat_; }
    bool coords_listed(const Entity& e) const;

    /// Collect entity IDs within radius of a point (2D distance, ignoring Y),
    /// in ascending id order.
    std::vector<EntityId> collect_in_radius(f32 x, f32 z, f32 radius) const;

    /// The live units within radius of a point (2D, ignoring Y), in ascending
    /// id order: collect_in_radius's units, from a grid of units alone (a
    /// map's props aren't walked), as the units themselves. The pointers
    /// stay valid until collect_garbage() (the end of the beat), which frees
    /// what was unregistered meanwhile.
    std::vector<Entity*> units_in_radius(f32 x, f32 z, f32 radius) const;

    /// Same units as units_in_radius, written into caller-owned `out` (cleared
    /// first) to reuse its buffer across calls.
    void units_in_radius_into(f32 x, f32 z, f32 radius, std::vector<Entity*>& out) const;

    /// Same units as units_in_radius_if, written into caller-owned `out`
    /// (cleared first) to reuse its buffer across calls.
    template <typename F>
    void units_in_radius_into(f32 x, f32 z, f32 radius, std::vector<Entity*>& out, F&& keep) const {
        using Keep = std::remove_reference_t<F>;
        units_in_radius_impl(
            x, z, radius, out,
            [](const Entity& e, void* ctx) { return (*static_cast<Keep*>(ctx))(e); },
            const_cast<void*>(static_cast<const void*>(&keep)));
    }

    /// Live units belonging to armies in `army_mask` (bits 0..31; plus armies < 0 or >= 32 when
    /// `include_overflow` is true) within `radius` of (x, z) that satisfy `keep`, written into
    /// `out` in ascending id order. Uses the 16u per-army targeting grid with inline coordinates.
    template <typename F>
    void units_in_radius_for_armies_into(f32 x, f32 z, f32 radius, u32 army_mask,
                                         bool include_overflow, std::vector<Entity*>& out,
                                         F&& keep) const {
        using Keep = std::remove_reference_t<F>;
        units_in_radius_for_armies_impl(
            x, z, radius, army_mask, include_overflow, out,
            [](const Entity& e, void* ctx) { return (*static_cast<Keep*>(ctx))(e); },
            const_cast<void*>(static_cast<const void*>(&keep)));
    }

    /// Visit live units belonging to armies in `army_mask` (plus armies < 0 or >= 32 when
    /// `include_overflow` is true) within `radius` of (x, z), in arbitrary order with no
    /// allocation or sort. `visit(const Unit&)` returns true to continue or false to stop early.
    template <typename F>
    void for_each_unit_in_radius_for_armies(f32 x, f32 z, f32 radius, u32 army_mask,
                                            bool include_overflow, F&& visit) const {
        using Visit = std::remove_reference_t<F>;
        for_each_unit_in_radius_for_armies_impl(
            x, z, radius, army_mask, include_overflow,
            [](const Unit& u, void* ctx) { return (*static_cast<Visit*>(ctx))(u); },
            const_cast<void*>(static_cast<const void*>(&visit)));
    }

    /// units_in_radius's units that `keep` keeps, in the same ascending id
    /// order. `keep` must be a test of one unit alone, with no effect on
    /// anything: it is asked before the sort, so only the kept are sorted.
    template <typename F>
    std::vector<Entity*> units_in_radius_if(f32 x, f32 z, f32 radius, F&& keep) const {
        std::vector<Entity*> result;
        units_in_radius_into(x, z, radius, result, std::forward<F>(keep));
        return result;
    }

    /// Collect entity IDs within an axis-aligned rectangle (2D, ignoring Y),
    /// in ascending id order.
    std::vector<EntityId> collect_in_rect(f32 x0, f32 z0, f32 x1, f32 z1) const;

    /// The live units within an axis-aligned rectangle, in ascending id
    /// order: collect_in_rect's units, from the grid of units alone (as
    /// units_in_radius, whose pointers' lifetime they share).
    std::vector<Entity*> units_in_rect(f32 x0, f32 z0, f32 x1, f32 z1) const;

    /// Every live entity within an axis-aligned rectangle (collect_in_rect's
    /// entities), each once but in no fixed order, with no list made: for a
    /// question whose answer doesn't depend on the order (a nearest one with
    /// ties broken by id). `units_only` visits the grid of units alone.
    template <typename F>
    void for_each_in_rect(f32 x0, f32 z0, f32 x1, f32 z1, bool units_only, F&& fn) const {
        if (x0 > x1) std::swap(x0, x1);
        if (z0 > z1) std::swap(z0, z1);
        const auto within = [&](const Entity& e) { return live_within(e, x0, z0, x1, z1); };
        if (!grid_initialized_) {
            const auto visit = [&](Entity& e) {
                if (within(e)) fn(e);
            };
            if (units_only) for_each_unit(visit);
            else for_each(visit);
            return;
        }
        i32 cx_min, cz_min, cx_max, cz_max;
        world_to_cell(x0, z0, cx_min, cz_min);
        world_to_cell(x1, z1, cx_max, cz_max);
        for (i32 cz = cz_min; cz <= cz_max; ++cz) {
            for (i32 cx = cx_min; cx <= cx_max; ++cx) {
                const size_t cell = cell_index(cx, cz);
                if (units_only) {
                    for (const UnitRef& unit : unit_cells_[cell])
                        if (within(*unit.entity)) fn(*unit.entity);
                } else {
                    for (const EntityId id : grid_cells_[cell])
                        if (Entity* e = find(id); e && within(*e)) fn(*e);
                }
            }
        }
    }

    /// Shapes reaching this far from their entity are found by the grid;
    /// larger ones (shields, experimentals) are kept on their own list.
    static constexpr f32 COLLIDER_REACH = 8.0f;

    /// Into `out`, in ascending id order: every entity with a collision
    /// shape that could meet the segment from (x0, z0) to (x1, z1).
    void collect_colliders(f32 x0, f32 z0, f32 x1, f32 z1, std::vector<EntityId>& out) const;

    /// collect_colliders without the props: what a shot's or a beam's line
    /// meets. Moho keeps props in collision buckets of their own (AddColShapeAt,
    /// Steam's exe 0x503A20), and its line gather (GetEntityCollisionsInLine,
    /// marching at 0x503DB9) walks only the units' and the entities'.
    void collect_line_colliders(f32 x0, f32 z0, f32 x1, f32 z1, std::vector<EntityId>& out) const;

    /// Whether `visit` says yes to a live unit with a collision shape that
    /// could reach the rectangle [x0, x1] x [z0, z1] (its position within
    /// the shape's reach of it, as collision_reach bounds the shape's box
    /// turned any way), stopping at the first yes. A unit farther away is
    /// never offered: `visit` must say no to a shape that can't reach the
    /// rectangle. The units come in no fixed order and may come twice:
    /// only for a question whose answer depends on neither (is any unit in
    /// the way?).
    template <typename F> bool any_unit_collider(f32 x0, f32 z0, f32 x1, f32 z1, F&& visit) const {
        using Visit = std::remove_reference_t<F>;
        return any_unit_collider_impl(
            x0, z0, x1, z1,
            [](const Entity& e, void* ctx) { return (*static_cast<Visit*>(ctx))(e); },
            const_cast<void*>(static_cast<const void*>(&visit)));
    }

    /// Into `out`, in ascending id order: every prop with a collision shape
    /// that could reach the rectangle [x0, x1] x [z0, z1], one destroyed this
    /// tick too (it is removed at the tick's end).
    void props_touching(f32 x0, f32 z0, f32 x1, f32 z1, std::vector<Entity*>& out) const;

    /// Called by Entity::set_collision_shape, and as an entity is made: Moho places a unit
    /// once it has its shape, so its collision cells are those of a move.
    void notify_collision_shape_changed(Entity& entity, bool made = false);

    static void prefetch_unit_state(const Entity* unit) noexcept;

    /// Iterate all entities in id order: the same order on every platform,
    /// as lockstep needs (a hash map's order is the standard library's).
    /// Entities created during one are visited by the next;
    /// entities removed during it are skipped.
    template <typename F>
    void for_each(F&& fn) const {
        const Walking guard(walking_);
        const size_t n = order_.size();
        for (size_t i = 0; i < n; ++i)
            if (Entity* e = order_[i].entity) fn(*e);
    }

    /// Thread-safe read-only walk over live entities in id order (does not touch
    /// `walking_`). Safe to call concurrently from worker threads during read-only
    /// phases such as `SimState::checksum_parts()`.
    template <typename F> void for_each_readonly(F&& fn) const {
        const size_t n = order_.size();
        for (size_t i = 0; i < n; ++i)
            if (const Entity* e = order_[i].entity) fn(*e);
    }

    /// Thread-safe read-only walk over live units in id order.
    template <typename F> void for_each_unit_readonly(F&& fn) const {
        const size_t n = unit_order_.size();
        for (size_t i = 0; i < n; ++i)
            if (const Entity* e = unit_order_[i].entity) fn(*e);
    }

    /// Thread-safe read-only walk over live non-prop entities in id order.
    template <typename F> void for_each_non_prop_readonly(F&& fn) const {
        const size_t n = non_prop_order_.size();
        for (size_t i = 0; i < n; ++i)
            if (const Entity* e = non_prop_order_[i].entity) fn(*e);
    }

    /// Iterate the units alone, in id order, with for_each's guarantees. Most
    /// of a map's entities are props, which every per-tick unit walk (economy,
    /// intel, the AI's queries) would otherwise step over.
    template <typename F> void for_each_unit(F&& fn) const {
        const Walking guard(walking_);
        const size_t n = unit_order_.size();
        for (size_t i = 0; i < n; ++i) {
            if (i + kPassAhead < n) prefetch_unit_state(unit_order_[i + kPassAhead].entity);
            if (Entity* e = unit_order_[i].entity) fn(*e);
        }
    }

    /// for_each_unit's places, and one's unit (none once it is gone): for a pass that shares its
    /// walk between threads. Only while nothing is created or destroyed.
    size_t unit_places() const noexcept { return unit_order_.size(); }
    Entity* unit_in_place(size_t place) const noexcept { return unit_order_[place].entity; }

    /// So many entities ahead a pass asks for the next (osc::prefetch): short steps, so several.
    static constexpr size_t kPassAhead = 8;
    /// Ask for what finds an entity by its id, ahead of finding it.
    void prefetch_find(EntityId id) const noexcept { entities_.prefetch(id); }

    /// Iterate non-prop entities alone (units, projectiles, shields, beams, script entities),
    /// skipping stationary map props during per-tick snapshot capture.
    template <typename F> void for_each_non_prop(F&& fn) const {
        const Walking guard(walking_);
        const size_t n = non_prop_order_.size();
        for (size_t i = 0; i < n; ++i)
            if (Entity* e = non_prop_order_[i].entity) fn(*e);
    }

    /// Iterate props alone, in creation order.
    template <typename F> void for_each_prop(F&& fn) const {
        const Walking guard(walking_);
        const size_t n = prop_order_.size();
        for (size_t i = 0; i < n; ++i)
            if (Entity* e = prop_order_[i].entity) fn(*e);
    }

    /// Monotonic process-unique generation bumped on full StaticPropTable rebuilds
    /// (initial build, compaction, StateIO load, or explicit invalidation).
    u64 static_prop_gen() const { return static_prop_gen_; }
    void bump_static_prop_gen() const;
    void note_prop_mutated(const Prop& prop) const;
    void note_prop_removed(const Prop& prop) const;
    std::shared_ptr<const StaticPropTable> cached_static_props() const;
    const std::vector<EntityId>& static_prop_tombstones() const { return static_prop_tombstones_; }
    void set_cached_static_props(std::shared_ptr<const StaticPropTable> table,
                                 std::vector<EntityId> dynamic_prop_ids) const;
    /// Append live dynamic/overlay props to `out`, pruning destroyed ones in place.
    /// Returns how many of the appended props are currently stationary (`!is_dynamic_fn(p)`).
    size_t collect_live_dynamic_props(std::vector<const Entity*>& out,
                                      bool (*is_dynamic_fn)(const Prop&)) const;

    u32 grid_width() const { return grid_width_; }
    u32 grid_height() const { return grid_height_; }
    bool grid_initialized() const { return grid_initialized_; }

    /// Deterministic sim RNG used by sim code (e.g. weapon firing randomness).
    /// SimState points this at its own SimRandom so every client shares one
    /// seeded stream; a bare registry (unit tests) falls back to its own.
    void set_sim_random(SimRandom* r) { sim_random_ = r ? r : &default_random_; }
    SimRandom& sim_random() { return *sim_random_; }

    /// SimState::faf_exe, which SimState hands on: FAF's patched exe's rules
    /// the entities apply themselves.
    void set_faf_exe(bool on) { faf_exe_ = on; }
    bool faf_exe() const { return faf_exe_; }

    void set_tick_source(const u32* tick) { tick_ = tick; }
    u32 tick() const { return tick_ ? *tick_ : 0; }

    /// Transient per-command_id holder index (live, non-destroyed units' command_queue_ only;
    /// rally_orders_ are excluded). Used by repeats_only_order, FAVORSWATER, and order_assist_move.
    struct CommandHolderSet {
        struct Entry {
            Unit* unit;
            u32 count;
        };
        static constexpr size_t kLinearLimit = 8;
        std::vector<Entry> entries;
        std::unordered_map<Unit*, size_t>
            index;                 // populated lazily when entries.size() > kLinearLimit
        u32 assist_transports = 0; // AssistMove cmds on live TRANSPORTATION units
        u32 assist_land = 0; // AssistMove cmds on live !TRANSPORTATION && MOBILE && LAND units
        u64 version = 0;     // monotonic across registry lifetime

        // Memoized FAVORSWATER group check for this command_id.
        mutable u64 cached_version = 0;
        mutable u64 cached_fw_epoch = 0;
        mutable const map::Terrain* cached_terrain = nullptr;
        mutable size_t cached_flattenings = 0;
        mutable u32 cached_flattening_resets = 0;
        mutable bool cached_has_water = false;
        mutable f32 cached_water_elev = 0.0f;
        mutable bool cached_all_water = false;
    };

    /// Live (!destroyed()) units holding `command_id` in their command_queue_, or null if none.
    const CommandHolderSet* command_holders(u32 command_id) const;
    u64 favors_water_epoch() const { return favors_water_epoch_; }
    void note_favors_water_changed() const { ++favors_water_epoch_; }
    void note_command_added(Unit& unit, u32 command_id, CommandType type) const;
    void note_command_removed(Unit& unit, u32 command_id, CommandType type) const;
    void bump_command_version(u32 command_id) const;
    void invalidate_command_holders() const;

    /// Registered units whose capture_target_id() == target_id (caller checks
    /// live/dying/army/ENGINEER).
    const std::vector<Unit*>& captors_of(EntityId target_id) const;
    void note_capture_target_changed(Unit& unit, EntityId old_target, EntityId new_target) const;

    /// Registered units with AIRSTAGINGPLATFORM, in exact unit_order_ (registry_seq_) order.
    const std::vector<Unit*>& staging_platforms() const;
    void note_staging_platform(Unit& unit) const;

    /// Registered immobile structures with non-empty raised_platforms_, in exact registry_seq_
    /// order.
    const std::vector<Unit*>& raised_platform_structures() const;
    bool has_raised_platform_structures() const { return !raised_platform_structures().empty(); }
    void note_raised_platform_changed(Unit& unit) const;

    /// The live units with a Guard of `target` anywhere in their queue, in for_each_unit's order.
    std::vector<Unit*> guards_of(EntityId target) const;
    void note_guard_order(const Unit& unit, EntityId target) const;

    /// Upper bound on how far any skirted unit's skirt can reach from its position.
    f32 max_skirt_reach() const;
    void note_skirt_reach(f32 reach) const;

    /// Per-army registered units in exact unit_order_ (registry_seq_) order.
    static constexpr size_t kIndexedArmies = 32;
    const std::vector<Unit*>& army_units(i32 army) const;
    const std::vector<Unit*>& overflow_army_units() const;
    template <typename F> void for_each_army_unit(i32 army, F&& fn) const {
        if (army >= 0 && static_cast<size_t>(army) < kIndexedArmies) {
            const auto& list = army_units(army);
            for (Unit* u : list) fn(*u);
            return;
        }
        const auto& overflow = overflow_army_units();
        for (Unit* u : overflow) {
            if (unit_army(*u) == army) fn(*u);
        }
    }

    /// Whether any live (!destroyed() && !is_dying()) unit holds `command_id` in its
    /// command_queue_ (O(1) refcount lookup; excludes rally_orders_).
    bool has_live_queue_command(u32 command_id) const;
    bool live_queue_command_refs_dirty() const { return live_queue_command_refs_dirty_; }
    void take_released_command_ids(std::vector<u32>& out) const {
        if (released_command_ids_.empty()) return;
        out.insert(out.end(), released_command_ids_.begin(), released_command_ids_.end());
        released_command_ids_.clear();
    }
    void clear_released_command_ids() const { released_command_ids_.clear(); }
    /// Registered units eligible to hold rally orders (factories or any unit with rally orders).
    const std::vector<Unit*>& rally_units() const;
    void note_rally_unit_changed(Unit& unit) const;
    /// Called by Unit::begin_dying() to drop live queue command refs and schedule kill_cleanup.
    void note_unit_began_dying(Unit& unit) const;
    /// Called by Entity::mark_destroyed() to drop command holder/refcount entries immediately.
    void note_entity_marked_destroyed(Entity& entity) const;
    /// Drain entity IDs that need kill_cleanup (rebuilt lazily after StateIO::load).
    std::vector<EntityId> take_pending_kill_cleanup() const;

    /// Registered units holding non-zero storage, in exact registry_seq_ order.
    const std::vector<Unit*>& storage_units() const;
    void note_storage_unit_changed(Unit& unit, bool holds_nonzero_storage) const;

    /// Registered units with jammer_blips() > 0.
    const std::vector<Unit*>& jammer_units() const;
    void note_jammer_unit_changed(Unit& unit) const;

    /// Per-army gone recon entity queues for SimState::forget_gone(army).
    static constexpr size_t kReconVisArmies = 16;
    void set_active_recon_armies(u32 count) {
        active_recon_armies_ = std::min<u32>(count, static_cast<u32>(kReconVisArmies));
    }
    u32 active_recon_armies() const { return active_recon_armies_; }
    void note_recon_entity_gone(EntityId id) const;
    std::vector<EntityId> take_gone_recon_entities(u32 army) const;
    void clear_gone_recon_entities(u32 army) const;

    /// Incremental bucketed prop checksum (256 serials per bucket) so steady-state
    /// ticks only re-hash prop buckets touched since the last beat_checksum().
    template <typename MixFn> void mix_prop_checksums(Fnv& out, MixFn&& mix_entity_fn) const {
        bool any = false;
        for (size_t idx = 0; idx < prop_checksum_buckets_.size(); ++idx) {
            PropChecksumBucket& b = prop_checksum_buckets_[idx];
            if (b.props.empty()) continue;
            if (!any) {
                out.mix(0x50524f505343484bull); // "PROPSCHK"
                any = true;
            }
            if (b.dirty) {
                Fnv bf;
                for (const Entity* p : b.props) {
                    mix_entity_fn(bf, *p);
                }
                b.hash = bf.h;
                b.dirty = false;
                ++prop_checksum_rehashes_;
            }
            out.mix(static_cast<u64>(idx));
            out.mix(b.hash);
        }
    }
    u64 prop_checksum_rehashes() const { return prop_checksum_rehashes_; }

    /// Clear and mark dirty all derived unit indexes (e.g. after StateIO::load).
    void invalidate_unit_indexes() const;

private:
    /// Flat open-addressed table of live Entity* pointers for unread-safe holds().
    /// Keeps load <= 50% with tombstones; never dereferences keys.
    class LivePointerSet {
    public:
        bool contains(const void* p) const noexcept {
            if (!p || slots_.empty()) return false;
            const void* tomb = tombstone();
            const size_t mask = slots_.size() - 1;
            size_t slot = hash_slot(p);
            for (;;) {
                const void* v = slots_[slot];
                if (v == nullptr) return false;
                if (v == p && v != tomb) return true;
                slot = (slot + 1) & mask;
            }
        }
        size_t count(const void* p) const noexcept { return contains(p) ? 1 : 0; }
        size_t size() const noexcept { return count_; }

        void insert(const void* p) {
            if (!p) return;
            if (open_table_full(used_, slots_.size())) {
                rehash(open_table_slots(count_, 64));
            }
            const void* tomb = tombstone();
            const size_t mask = slots_.size() - 1;
            size_t slot = hash_slot(p);
            size_t first_tomb = slots_.size();
            for (;;) {
                const void* v = slots_[slot];
                if (v == tomb) {
                    if (first_tomb == slots_.size()) first_tomb = slot;
                } else if (v == p) {
                    return;
                } else if (v == nullptr) {
                    if (first_tomb != slots_.size()) {
                        slots_[first_tomb] = p;
                    } else {
                        slots_[slot] = p;
                        ++used_;
                    }
                    ++count_;
                    return;
                }
                slot = (slot + 1) & mask;
            }
        }

        void erase(const void* p) noexcept {
            if (!p || slots_.empty()) return;
            const void* tomb = tombstone();
            const size_t mask = slots_.size() - 1;
            size_t slot = hash_slot(p);
            for (;;) {
                const void* v = slots_[slot];
                if (v == nullptr) return;
                if (v == p && v != tomb) {
                    slots_[slot] = tomb;
                    --count_;
                    return;
                }
                slot = (slot + 1) & mask;
            }
        }

        void clear() noexcept {
            if (slots_.size() > 1024) {
                slots_.clear();
                slots_.shrink_to_fit();
                shift_ = 64;
            } else {
                std::fill(slots_.begin(), slots_.end(), nullptr);
            }
            count_ = 0;
            used_ = 0;
        }

    private:
        static constexpr u64 kFibMult = 11400714819323198485ull;
        static const void* tombstone() noexcept {
            static constexpr char kTombstoneTag = 0;
            return &kTombstoneTag;
        }

        size_t hash_slot(const void* p) const noexcept {
            const uintptr_t key = reinterpret_cast<uintptr_t>(p);
            return static_cast<size_t>((static_cast<u64>(key >> 3) * kFibMult) >> shift_);
        }

        void rehash(size_t cap) {
            std::vector<const void*> next(cap, nullptr);
            const void* tomb = tombstone();
            const u32 next_shift = static_cast<u32>(64 - std::countr_zero(cap));
            const size_t mask = cap - 1;
            size_t next_count = 0;
            for (const void* v : slots_) {
                if (v == nullptr || v == tomb) continue;
                const uintptr_t key = reinterpret_cast<uintptr_t>(v);
                size_t slot =
                    static_cast<size_t>((static_cast<u64>(key >> 3) * kFibMult) >> next_shift);
                while (next[slot] != nullptr) {
                    slot = (slot + 1) & mask;
                }
                next[slot] = v;
                ++next_count;
            }
            slots_ = std::move(next);
            shift_ = next_shift;
            count_ = next_count;
            used_ = next_count;
        }

        std::vector<const void*> slots_;
        u32 shift_ = 64;
        size_t count_ = 0;
        size_t used_ = 0;
    };

    /// Dense per-(family|source) table mapping Moho 32-bit ids to live EntityIds.
    /// High 12 bits (moho >> 20) select a bucket in O(1); low 20 bits index slots directly.
    class MohoIdTable {
    public:
        static constexpr u32 kNoSlot = ~u32{0};
        struct GridSlots {
            u32 grid = kNoSlot;
            u32 unit = kNoSlot;
        };

        EntityId find_id(u32 moho) const noexcept {
            if (prefix_to_bucket_.empty()) return EntityId{};
            const u16 bi = prefix_to_bucket_[moho >> 20];
            if (bi == kNoBucket) return EntityId{};
            const auto& slots = buckets_[bi].slots;
            const u32 idx = moho & 0xFFFFFu;
            return idx < slots.size() ? slots[idx] : EntityId{};
        }

        bool contains(u32 moho) const noexcept { return static_cast<bool>(find_id(moho)); }

        EntityId& operator[](u32 moho) {
            Bucket& bucket = ensure_bucket(moho >> 20);
            auto& slots = bucket.slots;
            const u32 idx = moho & 0xFFFFFu;
            if (idx >= slots.size()) {
                const size_t needed = static_cast<size_t>(idx) + 1;
                if (needed > slots.capacity()) {
                    slots.reserve(std::max(needed, std::max<size_t>(slots.capacity() * 2, 64)));
                }
                slots.resize(needed);
            }
            return slots[idx];
        }

        void set_grid_slots(u32 moho, u32 grid_slot, u32 unit_slot) {
            Bucket& bucket = ensure_bucket(moho >> 20);
            auto& gslots = bucket.grid_slots;
            const u32 idx = moho & 0xFFFFFu;
            if (idx >= gslots.size()) {
                const size_t needed = static_cast<size_t>(idx) + 1;
                if (needed > gslots.capacity()) {
                    gslots.reserve(std::max(needed, std::max<size_t>(gslots.capacity() * 2, 64)));
                }
                gslots.resize(needed);
            }
            gslots[idx] = {grid_slot, unit_slot};
        }

        GridSlots* find_grid_slots(u32 moho) noexcept {
            if (prefix_to_bucket_.empty()) return nullptr;
            const u16 bi = prefix_to_bucket_[moho >> 20];
            if (bi == kNoBucket) return nullptr;
            auto& gslots = buckets_[bi].grid_slots;
            const u32 idx = moho & 0xFFFFFu;
            return idx < gslots.size() ? &gslots[idx] : nullptr;
        }
        const GridSlots* find_grid_slots(u32 moho) const noexcept {
            if (prefix_to_bucket_.empty()) return nullptr;
            const u16 bi = prefix_to_bucket_[moho >> 20];
            if (bi == kNoBucket) return nullptr;
            const auto& gslots = buckets_[bi].grid_slots;
            const u32 idx = moho & 0xFFFFFu;
            return idx < gslots.size() ? &gslots[idx] : nullptr;
        }

        void clear_grid_slots() noexcept {
            for (auto& b : buckets_) {
                b.grid_slots.clear();
            }
        }

        void erase(u32 moho) noexcept {
            if (prefix_to_bucket_.empty()) return;
            const u16 bi = prefix_to_bucket_[moho >> 20];
            if (bi == kNoBucket) return;
            auto& slots = buckets_[bi].slots;
            const u32 idx = moho & 0xFFFFFu;
            if (idx < slots.size()) {
                slots[idx] = EntityId{};
            }
        }

        void clear() noexcept {
            for (const auto& b : buckets_) {
                prefix_to_bucket_[b.prefix] = kNoBucket;
            }
            buckets_.clear();
        }

    private:
        static constexpr size_t kPrefixCount = 4096;
        static constexpr u16 kNoBucket = 0xFFFFu;

        struct Bucket {
            u32 prefix = 0;
            std::vector<EntityId> slots;
            std::vector<GridSlots> grid_slots;
        };

        Bucket& ensure_bucket(u32 prefix) {
            if (prefix_to_bucket_.empty()) {
                prefix_to_bucket_.assign(kPrefixCount, kNoBucket);
            }
            u16 bi = prefix_to_bucket_[prefix];
            if (bi == kNoBucket) {
                bi = static_cast<u16>(buckets_.size());
                prefix_to_bucket_[prefix] = bi;
                buckets_.push_back({prefix, {}, {}});
            }
            return buckets_[bi];
        }

        std::vector<u16> prefix_to_bucket_;
        std::vector<Bucket> buckets_;
    };

    /// Open-addressed hash table of owned EntityPtrs (supporting pooled Projectiles).
    class PooledEntityTable {
    public:
        PooledEntityTable();
        ~PooledEntityTable();
        PooledEntityTable(const PooledEntityTable&) = delete;
        PooledEntityTable& operator=(const PooledEntityTable&) = delete;

        Entity* find(EntityId id) const {
            if (slots_.empty()) return nullptr;
            const u64 key = id.key();
            for (size_t i = home(key);; i = (i + 1) & mask_) {
                const Slot& slot = slots_[i];
                if (slot.key == key) return slot.entity.get();
                if (slot.key == kEmpty) return nullptr;
            }
        }
        bool contains(EntityId id) const { return find(id) != nullptr; }
        void prefetch(EntityId id) const noexcept {
            if (!slots_.empty()) osc::prefetch(&slots_[home(id.key())]);
        }
        void insert(EntityId id, EntityPtr entity);
        EntityPtr take(EntityId id);
        void clear();
        size_t size() const { return live_; }

    private:
        static constexpr u64 kEmpty = 0;
        static constexpr u64 kTombstone = ~u64{0};
        struct Slot {
            u64 key = kEmpty;
            EntityPtr entity;
        };
        size_t home(u64 key) const {
            return static_cast<size_t>((key * 0x9E3779B97F4A7C15ull) >> shift_);
        }
        void rebuild(size_t capacity);

        std::vector<Slot> slots_;
        size_t mask_ = 0;
        u32 shift_ = 64;
        size_t used_ = 0;
        size_t live_ = 0;
    };

    /// Declared BEFORE entities_ and graveyard_ so all pooled Projectiles are returned
    /// before slabs are freed on destruction.
    ProjectilePool projectile_pool_;
    /// Every live entity by its id: looked up, never walked (order_ is the order).
    PooledEntityTable entities_;
    MohoIdTable live_by_moho_;
    size_t live_count_ = 0;
    LivePointerSet live_; ///< the registered entities, for holds()
    /// Every live entity in the order it was made (a new one appends).
    /// A removed entity leaves a null slot until compact(), so a walk in
    /// progress keeps its place.
    struct Slot {
        Entity* entity = nullptr;
        /// Its entity's place in the making order (Entity::registry_seq),
        /// kept by the null slot it leaves: it rises along the list.
        u64 seq = 0;
    };
    std::vector<Slot> order_;
    std::vector<Slot> unit_order_;     ///< the units of order_, for for_each_unit
    std::vector<Slot> non_prop_order_; ///< order_ without props, for fast snapshot capture
    std::vector<Slot> prop_order_;     ///< the props of order_, for StaticPropTable rebuilds
    size_t removed_slots_ = 0;         ///< null slots in order_
    bool units_removed_ = false;
    bool non_props_removed_ = false;
    bool props_removed_ = false;
    /// The next entity's Slot::seq.
    u64 next_seq_ = 1;
    u64 next_coord_seq_ = 1;
    u64 coord_beat_ = 1;
    /// The slot of `slots` (order_ or unit_order_) whose seq is `seq`, by a
    /// binary search; null if none is. A compaction renumbers nothing.
    static Slot* find_slot(std::vector<Slot>& slots, u64 seq);
    /// Moho's id pools, by family and source bits.
    struct EntityIdPool : IdPool {
        /// Each serial's last generation, of the ids in this pool's range.
        std::vector<u32> generations;
    };
    std::map<u32, EntityIdPool> id_pools_;
    EntityId reserve_id(const Entity& e);
    EntityId reserve_id(u32 bits);
    /// Walks in progress (a walk's callback may start another).
    mutable u32 walking_ = 0;
    struct Walking {
        u32& depth;
        explicit Walking(u32& d) : depth(d) { ++depth; }
        ~Walking() { --depth; }
        Walking(const Walking&) = delete;
        Walking& operator=(const Walking&) = delete;
    };
    void compact();
    std::vector<EntityPtr> graveyard_; ///< see collect_garbage()
    std::deque<EntityId> deletion_queue_;
    std::vector<EntityId> walk_;
    std::vector<EntityId> orders_;
    const Unit* orders_running_ = nullptr;
    UnregisterHook unregister_hook_;
    u64 destroy_epoch_ = 0;
    mutable std::vector<EntityId> destroyed_this_tick_;

    SimRandom default_random_;
    SimRandom* sim_random_ = &default_random_;
    const u32* tick_ = nullptr;

    /// Not destroyed, and in [x0, x1] x [z0, z1] (for_each_in_rect).
    static bool live_within(const Entity& e, f32 x0, f32 z0, f32 x1, f32 z1);

    // Spatial hash grid
    bool grid_initialized_ = false;
    bool faf_exe_ = false; // see faf_exe
    u32 grid_width_ = 0;
    u32 grid_height_ = 0;
    std::vector<std::vector<EntityId>> grid_cells_;
    /// grid_cells_' units, with their entities.
    struct UnitRef {
        EntityId id{};
        Entity* entity;
    };
    std::vector<std::vector<UnitRef>> unit_cells_;
    std::vector<std::vector<UnitRef>> proj_cells_;
    u32 prop_grid_width_ = 0;
    u32 prop_grid_height_ = 0;
    std::vector<std::vector<UnitRef>> prop_cells_;
    struct TargetEntry {
        Unit* unit;
        EntityId id;
        f32 x;
        f32 z;
    };
    u32 target_grid_width_ = 0;
    u32 target_grid_height_ = 0;
    mutable std::array<std::vector<std::vector<TargetEntry>>, kTargetTotalSlots> target_cells_;
    mutable std::array<u32, kTargetTotalSlots> target_army_counts_{};
    mutable u32 active_target_armies_mask_ = 0;
    mutable bool target_grid_dirty_ = true;
    /// Entities whose shape reaches beyond COLLIDER_REACH, in id order.
    std::set<EntityId> large_colliders_;
    /// Units and props by the cells their collision boxes cover. An entity
    /// leaves as collect_garbage frees it, not as it is unregistered: Moho's
    /// gathers find a destroyed one until the end of the beat.
    CollisionCells cells_;
    /// Prop-free 16u spatial grid for projectile and collision-beam line queries.
    LineColliderGrid line_colliders_;

    // Derived/transient unit indexes (rebuilt lazily after StateIO::load).
    mutable std::unordered_map<u32, CommandHolderSet> command_holders_;
    mutable bool command_holders_dirty_ = false;
    mutable u64 next_command_holder_version_ = 1;
    mutable u64 favors_water_epoch_ = 1;
    u64 proj_shooter_epoch_ = 1;
    mutable std::unordered_map<EntityId, std::vector<Unit*>> captors_by_target_;
    mutable bool captors_dirty_ = false;
    // May also list units whose Guard of the key is gone: guards_of drops them.
    mutable std::unordered_map<EntityId, std::vector<EntityId>> guards_by_target_;
    mutable bool guards_dirty_ = false;
    mutable std::vector<Unit*> staging_platforms_;
    mutable bool staging_platforms_dirty_ = false;
    mutable std::vector<Unit*> raised_platform_structures_;
    mutable bool raised_platform_structures_dirty_ = false;
    mutable f32 max_skirt_reach_ = 0.0f;
    mutable bool max_skirt_reach_dirty_ = false;
    mutable std::array<std::vector<Unit*>, kIndexedArmies> army_units_;
    mutable std::vector<Unit*> overflow_army_units_;
    mutable std::array<std::vector<Unit*>, kIndexedArmies> armed_army_units_;
    mutable std::vector<Unit*> armed_overflow_army_units_;
    mutable std::vector<Unit*> econ_units_;
    mutable std::array<std::vector<Unit*>, kIndexedArmies> econ_army_units_;
    mutable std::vector<Unit*> econ_overflow_army_units_;
    mutable bool army_units_dirty_ = false;
    mutable std::array<f32, kIndexedArmies> army_unit_cost_total_{};
    mutable std::array<bool, kIndexedArmies> army_unit_cost_dirty_{
        true, true, true, true, true, true, true, true, true, true, true,
        true, true, true, true, true, true, true, true, true, true, true,
        true, true, true, true, true, true, true, true, true, true};
    mutable std::unordered_map<u32, u32> live_queue_command_refs_;
    mutable std::vector<u32> released_command_ids_;
    mutable bool live_queue_command_refs_dirty_ = false;
    mutable std::vector<Unit*> rally_units_;
    mutable bool rally_units_dirty_ = false;
    mutable std::vector<EntityId> pending_kill_cleanup_;
    mutable bool pending_kill_cleanup_dirty_ = false;
    mutable std::vector<Unit*> storage_units_;
    mutable bool storage_units_dirty_ = false;
    mutable std::vector<Unit*> jammer_units_;
    mutable bool jammer_units_dirty_ = false;
    mutable std::array<std::vector<EntityId>, kReconVisArmies> gone_recon_entities_;
    u32 active_recon_armies_ = static_cast<u32>(kReconVisArmies);
    struct PropChecksumBucket {
        std::vector<const Entity*> props;
        u64 hash = 0;
        bool dirty = true;
    };
    mutable std::vector<PropChecksumBucket> prop_checksum_buckets_;
    mutable u64 prop_checksum_rehashes_ = 0;
    void add_prop_checksum_entry(const Entity& e);
    void remove_prop_checksum_entry(const Entity& e);
    void mark_prop_checksum_dirty(const Entity& e) const;
    void mark_all_prop_checksums_dirty() const;
    struct DirtyCoordEntry {
        u64 seq = 0;
        Entity* entity = nullptr;
    };
    mutable std::vector<DirtyCoordEntry> dirty_coords_;
    mutable std::vector<DirtyCoordEntry> dirty_coords_batch_;
    mutable bool dirty_coords_all_ = false;
    mutable bool dirty_coords_has_dead_ = false;
    mutable u64 static_prop_gen_ = 0;
    mutable std::shared_ptr<const StaticPropTable> static_props_cache_;
    mutable std::vector<EntityId> dynamic_prop_ids_;
    mutable std::vector<EntityId> static_prop_tombstones_;

    void insert_static_prop_tombstone(EntityId id) const;

    void ensure_command_holders() const;
    void index_add_command(Unit& unit, u32 command_id, CommandType type) const;
    void index_remove_command(Unit& unit, u32 command_id, CommandType type) const;
    void ensure_captors() const;
    void ensure_guards() const;
    void index_add_captor(Unit& unit, EntityId target_id) const;
    void index_remove_captor(Unit& unit, EntityId target_id) const;
    void ensure_staging_platforms() const;
    void ensure_raised_platform_structures() const;
    void ensure_max_skirt_reach() const;
    void ensure_army_units() const;
    static i32 unit_army(const Unit& u);
    void ensure_live_queue_command_refs() const;
    void index_add_live_command_ref(u32 command_id) const;
    void index_remove_live_command_ref(u32 command_id) const;
    void ensure_rally_units() const;
    void ensure_storage_units() const;
    void ensure_jammer_units() const;

    bool any_unit_collider_impl(f32 x0, f32 z0, f32 x1, f32 z1, bool (*visit)(const Entity&, void*),
                                void* ctx) const;
    /// units_in_radius_into's gather; a null `keep` keeps every unit.
    void units_in_radius_impl(f32 x, f32 z, f32 radius, std::vector<Entity*>& out,
                              bool (*keep)(const Entity&, void*), void* ctx) const;
    void units_in_radius_for_armies_impl(f32 x, f32 z, f32 radius, u32 army_mask,
                                         bool include_overflow, std::vector<Entity*>& out,
                                         bool (*keep)(const Entity&, void*), void* ctx) const;
    void for_each_unit_in_radius_for_armies_impl(f32 x, f32 z, f32 radius, u32 army_mask,
                                                 bool include_overflow,
                                                 bool (*visit)(const Unit&, void*),
                                                 void* ctx) const;
    static u8 target_army_slot(i32 army);
    void target_world_to_cell(f32 wx, f32 wz, i32& cx, i32& cz) const;
    void ensure_target_grid() const;
    void target_grid_insert(const Unit& unit) const;
    void target_grid_remove(const Unit& unit) const;
    void target_grid_update_pos(const Unit& unit) const;
    void gather_colliders(f32 x0, f32 z0, f32 x1, f32 z1, bool props,
                          std::vector<EntityId>& out) const;
    void world_to_cell(f32 wx, f32 wz, i32& cx, i32& cz) const;
    size_t cell_index(i32 cx, i32 cz) const;
    void grid_insert(Entity& entity, i32 cx, i32 cz);
    void grid_remove(const Entity& entity, i32 cx, i32 cz);
    i32 prop_cell_index(f32 wx, f32 wz) const;
    void prop_cell_update(Entity& entity);
    void prop_cell_remove(Entity& entity);
};

} // namespace osc::sim
