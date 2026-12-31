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
/// AdvanceCoords), and only if its cells changed. A unit's box is then
/// widened to its skirt (Unit::UpdateCollision); set, a shape links as it
/// is. One without a shape is in no cell. An entity leaves when it is freed: Moho deletes a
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
    /// Units whose collision bounds were non-finite or zero-extent (outside cells).
    const std::vector<const Entity*>& unindexed_units() const { return units_.unindexed; }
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
    /// `shape_set`: its shape was just set, so a unit's skirt doesn't count.
    void link(Entity& e, bool shape_set = false);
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
    /// CellLink's seq and by_shape, its cells taken from where it is), then go on
    /// counting from `count`.
    void restore(std::vector<Entity*> entities, u64 count);

    static constexpr u32 kNil = 0xFFFFFFFFu;
    static constexpr u32 kSingleCellBit = 0x80000000u;

    struct Node {
        Entity* entity = nullptr;
        u32 cell = 0;        ///< cell index in `head` (MSB = kSingleCellBit when l.w==1 && l.h==1)
        u32 prev = kNil;     ///< previous node in cell's LIFO list
        u32 next = kNil;     ///< next node in cell's LIFO list (or free list)
        u32 ent_next = kNil; ///< next node belonging to the same Entity
    };

    /// Read-only direct view of the unit cell pool for hot read-only spatial caches (e.g.
    /// steering).
    struct UnitCellView {
        i32 width = 0;
        i32 height = 0;
        i32 shift = 0;
        u32 last_index = 0;
        bool no_wrap = false;
        const u32* head = nullptr;
        const Node* nodes = nullptr;
        size_t cell_count = 0;
        const u64* non_empty_bits = nullptr;
        size_t non_empty_word_count = 0;
        u64 units_epoch = 0;
    };
    u64 units_epoch() const noexcept { return units_epoch_; }
    UnitCellView unit_cell_view() const {
        const bool nw = initialized() && (static_cast<u32>(width_) == (1u << shift_)) &&
                        (static_cast<u32>(width_) * static_cast<u32>(height_) - 1u == last_index_);
        return {width_,
                height_,
                shift_,
                last_index_,
                nw,
                units_.head.data(),
                units_.nodes.data(),
                units_.head.size(),
                units_.non_empty_bits.data(),
                units_.non_empty_bits.size(),
                units_epoch_};
    }

private:
    struct BucketPool {
        std::vector<u32> head;
        std::vector<u64> non_empty_bits;
        std::vector<Node> nodes;
        u32 free_head = kNil;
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
    u64 units_epoch_ = 0;

    /// The cells `e`'s collision box covers now (a unit's widened to its skirt, unless its
    /// link is by_shape), none without a shape. Sets `finite` to
    /// whether all four world-space XZ bounds were finite.
    std::optional<Rect> cells_of(const Entity& e, bool& finite) const;
    BucketPool& pool_for(const Entity& e);
    void add(Entity& e, bool finite);
    void remove(Entity& e);
    bool for_each_in_rect_impl(const Rect& r, bool units, bool props, bool others,
                               bool (*visit)(Entity&, void*), void* ctx) const;
};

} // namespace osc::sim
