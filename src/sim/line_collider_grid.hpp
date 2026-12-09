#pragma once

#include "core/types.hpp"
#include "sim/entity_id.hpp"

#include <cstddef>
#include <utility>
#include <vector>

namespace osc::sim {

class Entity;

/// Prop-free 16u spatial grid for projectile and collision-beam line queries.
///
/// Moho keeps props in separate collision buckets from units/entities so line
/// sweeps (GetEntityCollisionsInLine) never inspect dense forests. This grid
/// indexes only non-prop entities with a non-NONE collision shape, storing
/// compact inline entries ({entity, id, x, z}) per 16u cell and keeping shapes
/// whose reach exceeds MAX_INLINE_REACH (8.0u, matching EntityRegistry's
/// COLLIDER_REACH) in a disjoint `large_colliders_` list so every query returns
/// each matching entity at most once with zero registry hash lookups.
///
/// Queries traverse the +-MAX_INLINE_REACH fattened corridor around the segment
/// (handling out-of-bounds clamped edge cells and boundary-grazing colliders in
/// adjacent 16u cells) rather than a thin center-cell ray, guaranteeing zero
/// missed intersections for any collider whose shape touches the segment.
class LineColliderGrid {
public:
    static constexpr u32 CELL_SIZE = 16;
    static constexpr f32 MAX_INLINE_REACH = 8.0f;

    LineColliderGrid() = default;

    /// Initialize (or re-initialize) the grid for a map of `map_width` x `map_height`
    /// world units. Clears any previously indexed entries.
    void init(u32 map_width, u32 map_height);

    /// Remove all indexed entries and mark the grid uninitialized.
    void clear();

    bool initialized() const { return initialized_; }
    u32 grid_width() const { return grid_width_; }
    u32 grid_height() const { return grid_height_; }
    size_t size() const { return slot_map_.live; }
    size_t large_count() const { return large_colliders_.size(); }
    bool empty() const { return slot_map_.live == 0; }

    /// Insert `entity` or update its bucket, cached position, and reach.
    /// Removes `entity` if it is a prop, destroyed, or has CollisionShapeType::NONE.
    void add_or_update(Entity& entity);

    /// Fast-path position update for a moving non-prop entity. Updates inline
    /// coordinates in-place when staying in the same 16u cell (or large list),
    /// and swaps between cells in O(1) when crossing a cell boundary.
    void update_position(Entity& entity);

    /// Remove an entity by ID in O(1) via swap-and-pop.
    void remove(EntityId id);
    void remove(const Entity& entity);

    /// Append live non-prop colliders touching the fattened segment from
    /// `(x0, z0)` to `(x1, z1)` into `out` (cleared first), with zero duplicates
    /// and zero heap allocations when `out` has sufficient capacity. Unsorted.
    void collect_along_segment(f32 x0, f32 z0, f32 x1, f32 z1, std::vector<Entity*>& out) const;

    /// Same as `collect_along_segment`, additionally rejecting inline colliders
    /// whose rotation-invariant vertical envelope `[y - reach, y + reach]` cannot
    /// touch the segment's `[min(y0, y1), max(y0, y1)]` slab before dereferencing `Entity*`.
    void collect_along_segment_y(f32 x0, f32 y0, f32 z0, f32 x1, f32 y1, f32 z1,
                                 std::vector<Entity*>& out) const;

    /// Same candidates as `collect_along_segment`, returned as EntityIds.
    /// When `sort` is true, sorts `out` in ascending EntityId order (matching
    /// EntityRegistry::collect_line_colliders's canonical ordering).
    void collect_along_segment_ids(f32 x0, f32 z0, f32 x1, f32 z1, std::vector<EntityId>& out,
                                   bool sort = false) const;

    /// W7-S4 exact delta recording for speculative projectile collision sweeps.
    /// Enabled only during the projectile walk in `SimState::update_entities()`; zero overhead
    /// otherwise. Records up to `kMaxDeltaEntries` removed IDs and added/moved/changed AABBs
    /// before flagging overflow so unaffected projectiles keep their speculative sweep.
    static constexpr size_t kMaxDeltaEntries = 64;
    struct DeltaBox {
        EntityId id{};
        f32 min_x = 0.0f;
        f32 min_y = 0.0f;
        f32 min_z = 0.0f;
        f32 max_x = 0.0f;
        f32 max_y = 0.0f;
        f32 max_z = 0.0f;
    };

    void begin_delta_recording();
    void end_delta_recording() noexcept { record_deltas_ = false; }
    bool recording_deltas() const noexcept { return record_deltas_; }
    bool delta_overflowed() const noexcept { return delta_overflowed_; }
    void note_delta_overflow() noexcept {
        if (record_deltas_) delta_overflowed_ = true;
    }
    void record_removed(EntityId id);
    void record_collider_changed(const Entity& entity);
    bool delta_affects_segment(f32 min_x, f32 max_x, f32 min_y, f32 max_y, f32 min_z, f32 max_z,
                               const std::pair<f32, EntityId>* hits, u8 hit_count,
                               EntityId launcher_id, EntityId target_id,
                               bool check_entity_collisions) const noexcept;

private:
    static constexpr i32 kLargeBucket = -2;
    static constexpr i32 kInlineBucket = -3;

    struct CellEntry {
        Entity* entity = nullptr;
        EntityId id{};
        f32 x = 0.0f;
        f32 y = 0.0f;
        f32 z = 0.0f;
        f32 y_reach = 0.0f;
    };

    struct LargeEntry {
        Entity* entity = nullptr;
        EntityId id{};
        f32 x = 0.0f;
        f32 y = 0.0f;
        f32 z = 0.0f;
        f32 reach = 0.0f;
        f32 y_reach = 0.0f;
    };

    /// Open-addressed Fibonacci-hashed table mapping EntityId::key() to either an
    /// inline handle (`bucket == kInlineBucket`, real bucket/index stored on `entity`)
    /// or fallback `(bucket, index)` when the same entity is simultaneously indexed
    /// in another LineColliderGrid. Hot `update_position()` never probes this map
    /// for inline-owned entities.
    struct SlotMap {
        static constexpr u64 kEmpty = 0;
        static constexpr u64 kTombstone = ~u64{0};
        static constexpr size_t kMinCapacity = 64;

        struct Slot {
            u64 key = kEmpty;
            Entity* entity = nullptr;
            i32 bucket = -1;
            u32 index = 0;
        };

        std::vector<Slot> slots;
        size_t mask = 0;
        u32 shift = 64;
        size_t used = 0;
        size_t live = 0;

        size_t home(u64 key) const {
            return static_cast<size_t>((key * 0x9E3779B97F4A7C15ull) >> shift);
        }

        Slot* find(u64 key);
        const Slot* find(u64 key) const;
        void insert_or_assign(u64 key, Entity* entity, i32 bucket, u32 index);
        bool erase(u64 key, Entity*& out_entity, i32& out_bucket, u32& out_index);
        void rebuild(size_t capacity);
        void clear();
    };

    i32 world_to_cell_x(f32 wx) const;
    i32 world_to_cell_z(f32 wz) const;
    i32 cell_index(i32 cx, i32 cz) const { return cz * static_cast<i32>(grid_width_) + cx; }

    void remove_from_bucket(i32 bucket, u32 index);
    u32 push_to_cell(i32 bucket, Entity& entity, f32 px, f32 py, f32 pz, f32 y_reach);
    u32 push_to_large(Entity& entity, f32 px, f32 py, f32 pz, f32 reach, f32 y_reach);

    template <bool FilterY, typename Emit>
    void visit_along_segment(f32 x0, f32 y0, f32 z0, f32 x1, f32 y1, f32 z1, Emit&& emit) const;

    bool initialized_ = false;
    u32 gen_ = 1;
    u32 grid_width_ = 0;
    u32 grid_height_ = 0;
    std::vector<std::vector<CellEntry>> cells_;
    std::vector<LargeEntry> large_colliders_;
    SlotMap slot_map_;

    // W7-S4 transient projectile delta log (active only during update_entities projectile walk).
    bool record_deltas_ = false;
    bool delta_overflowed_ = false;
    std::vector<EntityId> delta_removed_;
    std::vector<DeltaBox> delta_added_or_moved_;
};

} // namespace osc::sim
