#pragma once

#include "core/types.hpp"

#include <cstdint>
#include <optional>
#include <type_traits>
#include <vector>

namespace osc::sim {

class Entity;

/// Moho's collision-cell database (EntityOccupationManager). The map is cut
/// into cells 4 units square, and each cell lists the units, the props and
/// the other entities whose collision box (its world bounds) touches it,
/// the last linked first. GetUnitsInRect and GetReclaimablesInRect gather
/// from it: they take whatever touches the rectangle's cells, not what
/// stands in it, and give it in the cells' order.
///
/// An entity links when it is made and when its collision shape changes.
/// One that moved or turned relinks as its move is committed (Moho's
/// AdvanceCoords), and only if its cells changed. One without a
/// shape is in no cell. An entity leaves when it is freed: Moho deletes a
/// destroyed one at the end of the beat, so until then a gather finds it.
class CollisionCells {
public:
    /// A block of cells (Moho's CollisionDBRect).
    struct Rect {
        u16 x = 0, z = 0, w = 0, h = 0;
    };

    /// Size the cells for a map `width` by `height` units and empty them.
    /// Moho sizes them by its heightfield, less one vertex: the map's size.
    void init(u32 width, u32 height);
    bool initialized() const { return width_ > 0 && height_ > 0; }
    i32 width() const { return width_; }
    i32 height() const { return height_; }
    /// True if any unit is linked with non-finite collision bounds or zero cell extent
    /// (w == 0 || h == 0), so spatial callers that expect every live unit in its cells
    /// can fall back cleanly.
    bool has_unindexed_units() const { return !units_.unindexed.empty(); }
    /// Empty every cell, keeping their size (a snapshot's load refills them).
    void clear();

    /// The cells a query rectangle covers (func_Rect2fToInt16): its corners
    /// truncated to whole units, the far ones rounded up to a cell, at least
    /// one cell each way.
    static Rect query_rect(f32 x0, f32 z0, f32 x1, f32 z1);
    /// The cells a world box covers (func_AABoxToRect): its corners floored
    /// and ceiled to whole units, the far ones rounded up to a cell.
    static Rect box_rect(f32 min_x, f32 min_z, f32 max_x, f32 max_z);

    /// Link `e` where its collision box is now, relinking it if its cells
    /// changed, or unlink it if it has no shape (Moho's UpdateRect).
    void link(Entity& e);
    /// Take `e` out (Moho's CollisionShapeBase::Remove).
    void unlink(Entity& e);

    /// Visit each entity in the cells `r` covers, once, in Moho's exact LIFO order:
    /// cell by cell along each row, row after row, and in each cell its units, then
    /// props, then others, the last linked first. Uses thread-local dedup with zero
    /// mutation to CollisionCells or Entity (thread-safe). If `fn(Entity&)` returns
    /// bool, returning true stops early and returns true.
    template <typename F>
    bool for_each_in_rect(const Rect& r, bool units, bool props, bool others, F&& fn) const {
        using Fn = std::remove_reference_t<F>;
        return for_each_in_rect_impl(
            r, units, props, others,
            [](Entity& e, void* ctx) -> bool {
                if constexpr (std::is_same_v<std::invoke_result_t<Fn&, Entity&>, bool>) {
                    return (*static_cast<Fn*>(ctx))(e);
                } else {
                    (*static_cast<Fn*>(ctx))(e);
                    return false;
                }
            },
            const_cast<void*>(static_cast<const void*>(&fn)));
    }

    /// Gather into caller-owned `out` (cleared first), reusing its buffer across calls.
    void gather_into(const Rect& r, bool units, bool props, bool others,
                     std::vector<Entity*>& out) const;

    /// Each entity in the cells `r` covers, once, in Moho's order: cell by
    /// cell along each row, row after row, and in each cell its units (with
    /// `units`), then its props (with `props`), then the rest (with `others`),
    /// the last linked first.
    std::vector<Entity*> gather(const Rect& r, bool units, bool props, bool others = false) const;

    /// How many links have been made: a snapshot keeps it, so that links
    /// after a load go on in the same order.
    u64 link_count() const { return seq_; }
    /// After a load: link each of `entities` with its saved order (its
    /// CellLink's seq, its cells taken from where it is), then go on
    /// counting from `count`.
    void restore(std::vector<Entity*> entities, u64 count);

private:
    static constexpr u32 kNil = 0xFFFFFFFFu;

    struct Node {
        Entity* entity = nullptr;
        u32 cell = 0;        ///< cell index in `head`
        u32 prev = kNil;     ///< previous node in cell's LIFO list
        u32 next = kNil;     ///< next node in cell's LIFO list (or free list)
        u32 ent_next = kNil; ///< next node belonging to the same Entity
    };

    /// Open-addressed Entity* -> head of entity's node chain for O(1) unlink/relink even
    /// when hundreds of units stack in one 4x4 cell. Never iterated during queries.
    struct EntityIndex {
        struct Slot {
            const Entity* key = nullptr;
            u32 first_node = kNil;
        };
        static const Entity* tombstone() {
            alignas(16) static constexpr unsigned char kSentinel = 0;
            return reinterpret_cast<const Entity*>(&kSentinel);
        }

        std::vector<Slot> slots;
        u32 count = 0;
        u32 used = 0;

        void clear() {
            slots.clear();
            count = 0;
            used = 0;
        }
        void set(const Entity* key, u32 first_node);
        u32 take(const Entity* key);
        void rehash(size_t new_cap);
    };

    struct BucketPool {
        std::vector<u32> head;
        std::vector<Node> nodes;
        u32 free_head = kNil;
        EntityIndex by_entity;
        std::vector<const Entity*> unindexed;

        void init(size_t cells);
        void clear();
    };

    i32 width_ = 0;      ///< cells across (Moho's mWidth)
    i32 height_ = 0;     ///< cells down
    i32 shift_ = 0;      ///< log2 of width_, rounded down (Moho's mGridWidthShift)
    u32 last_index_ = 0; ///< the cell index mask (Moho's mLastIndex)
    BucketPool units_;
    BucketPool props_;
    BucketPool others_;
    u64 seq_ = 0;

    /// The cells `e`'s collision box covers now, none without a shape. Sets `finite` to
    /// whether all four world-space XZ bounds were finite.
    std::optional<Rect> cells_of(const Entity& e, bool& finite) const;
    BucketPool& pool_for(const Entity& e);
    void add(Entity& e, bool finite);
    void remove(Entity& e);
    bool for_each_in_rect_impl(const Rect& r, bool units, bool props, bool others,
                               bool (*visit)(Entity&, void*), void* ctx) const;
};

} // namespace osc::sim
