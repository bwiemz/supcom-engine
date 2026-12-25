#include "sim/collision_cells.hpp"

#include "sim/collision.hpp"
#include "sim/entity.hpp"
#include "sim/pose.hpp"
#include "sim/unit.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>

namespace osc::sim {

namespace {

constexpr i32 kCellShift = 2; // cells are 4 units square
constexpr i32 kMaxCell = 0xFFFF;

/// A coordinate fit for converting to an int: within +-2^24 (far off any
/// map), and 0 for NaN. Converting a float out of int's range has no defined
/// result, and peers on other CPUs must agree on what a script's wild rect
/// or a broken box covers.
f32 tame(f32 v) {
    constexpr f32 kLimit = 16777216.0f;
    return std::isnan(v) ? 0.0f : std::clamp(v, -kLimit, kLimit);
}

u16 clamp_start(i32 v) {
    return static_cast<u16>(std::clamp(v, 0, kMaxCell));
}

/// An extent from a clamped start (ClampCollisionCellExtentToU16).
u16 clamp_extent(i32 v, u16 start) {
    return static_cast<u16>(std::clamp(v, 0, kMaxCell - static_cast<i32>(start)));
}

/// A box's bounds along one axis as Moho's AxisAlignedBoundsFromBox rounds them: from its
/// centre and its three turned half-extents there, by way of its corners.
void corner_bounds(f32 centre, f32 a, f32 b, f32 c, f32& lo, f32& hi) {
    const f32 least = ((centre - std::abs(a)) - std::abs(b)) - std::abs(c);
    const f32 greatest = ((centre + std::abs(a)) + std::abs(b)) + std::abs(c);
    const f32 middle = 0.5f * (least + greatest);
    const f32 half = 0.5f * (greatest - least);
    lo = middle - half;
    hi = middle + half;
}

/// Whether `e` is filed by its skirt; a unit no blueprint was read for has none.
bool files_by_skirt(const Entity& e) {
    if (!e.is_unit() || e.collision_shape().type != CollisionShapeType::BOX ||
        e.cell_link().by_shape) {
        return false;
    }
    const auto& u = static_cast<const Unit&>(e);
    return u.skirt_size_x() > 0.0f && u.skirt_size_z() > 0.0f;
}

/// Moho's Unit::UpdateCollision: the bounds of `u`'s box, as wide and deep as its skirt (or
/// its blueprint's size) in place of its own extents.
void skirt_bounds_xz(const Unit& u, f32& min_x, f32& min_z, f32& max_x, f32& max_z) {
    const CollisionShape& s = u.collision_shape();
    const Vector3& p = u.position();
    const Quaternion& q = u.orientation();
    const f32 half_x = 0.5f * std::max(u.size_x(), std::abs(u.skirt_offset_x()) + u.skirt_size_x());
    const f32 half_z = 0.5f * std::max(u.size_z(), std::abs(u.skirt_offset_z()) + u.skirt_size_z());
    const Vector3 centre = mult_quad_vec(q, {s.cx, s.cy, s.cz});
    const Vector3 ax = mult_quad_vec(q, {half_x, 0.0f, 0.0f});
    const Vector3 ay = mult_quad_vec(q, {0.0f, s.sy, 0.0f});
    const Vector3 az = mult_quad_vec(q, {0.0f, 0.0f, half_z});
    corner_bounds(p.x + centre.x, ax.x, ay.x, az.x, min_x, max_x);
    corner_bounds(p.z + centre.z, ax.z, ay.z, az.z, min_z, max_z);
}

bool same(const CellLink& l, const CollisionCells::Rect& r) {
    return l.x == r.x && l.z == r.z && l.w == r.w && l.h == r.h;
}

size_t hash_ptr(const Entity* p) {
    auto v = static_cast<u64>(reinterpret_cast<uintptr_t>(p));
    v >>= 4; // entities are >= 16-byte aligned
    v ^= v >> 30;
    v *= 0xbf58476d1ce4e5b9ULL;
    v ^= v >> 27;
    v *= 0x94d049bb133111ebULL;
    return static_cast<size_t>(v ^ (v >> 31));
}

/// Thread-local generation-stamped pointer set for zero-alloc, read-only dedup across
/// large rect queries (small queries up to 16 distinct entities stay on the stack).
struct ThreadDedup {
    struct Slot {
        const Entity* key = nullptr;
        u32 gen = 0;
    };
    std::vector<Slot> slots;
    u32 mask = 0;
    u32 gen = 1;
    u32 count = 0;
    bool in_use = false;

    void reset() {
        count = 0;
        if (slots.empty()) {
            slots.resize(64);
            mask = 63;
            gen = 1;
            return;
        }
        if (++gen == 0) {
            for (Slot& s : slots) s.gen = 0;
            gen = 1;
        }
    }

    void grow() {
        const size_t new_cap = slots.empty() ? 64 : slots.size() * 2;
        std::vector<Slot> old = std::move(slots);
        const u32 old_gen = gen;
        slots.assign(new_cap, Slot{});
        mask = static_cast<u32>(new_cap - 1);
        gen = 1;
        count = 0;
        for (const Slot& s : old) {
            if (s.gen == old_gen) insert(s.key);
        }
    }

    /// Returns true if `key` was newly inserted, false if already seen this query.
    bool insert(const Entity* key) {
        if ((count + 1) * 2 > slots.size()) grow();
        u32 idx = static_cast<u32>(hash_ptr(key)) & mask;
        for (;; idx = (idx + 1) & mask) {
            Slot& s = slots[idx];
            if (s.gen != gen) {
                s.gen = gen;
                s.key = key;
                ++count;
                return true;
            }
            if (s.key == key) return false;
        }
    }
};

struct DedupGuard {
    ThreadDedup* ptr = nullptr;
    ~DedupGuard() {
        if (ptr) ptr->in_use = false;
    }
};

} // namespace

void CollisionCells::BucketPool::init(size_t cells) {
    head.assign(cells, kNil);
    non_empty_bits.assign((cells + 63u) >> 6, 0ull);
    nodes.clear();
    free_head = kNil;
    unindexed.clear();
}

void CollisionCells::BucketPool::clear() {
    std::fill(head.begin(), head.end(), kNil);
    std::fill(non_empty_bits.begin(), non_empty_bits.end(), 0ull);
    nodes.clear();
    free_head = kNil;
    unindexed.clear();
}

void CollisionCells::init(u32 width, u32 height) {
    width_ = static_cast<i32>(width >> kCellShift);
    height_ = static_cast<i32>(height >> kCellShift);
    shift_ = width_ > 0 ? static_cast<i32>(std::bit_width(static_cast<u32>(width_))) - 1 : 0;
    last_index_ = initialized() ? static_cast<u32>(width_ * height_) - 1u : 0u;
    const size_t cells = initialized() ? static_cast<size_t>(width_) * height_ : 0;
    units_.init(cells);
    props_.init(cells);
    others_.init(cells);
    ++units_epoch_;
}

void CollisionCells::clear() {
    units_.clear();
    props_.clear();
    others_.clear();
    ++units_epoch_;
}

CollisionCells::Rect CollisionCells::query_rect(f32 x0, f32 z0, f32 x1, f32 z1) {
    // Truncated toward zero, then shifted (an arithmetic shift, as Moho's).
    const i32 start_x = static_cast<i32>(tame(x0)) >> kCellShift;
    const i32 start_z = static_cast<i32>(tame(z0)) >> kCellShift;
    const i32 end_x = (static_cast<i32>(tame(x1)) + 3) >> kCellShift;
    const i32 end_z = (static_cast<i32>(tame(z1)) + 3) >> kCellShift;
    Rect r;
    r.x = clamp_start(start_x);
    r.z = clamp_start(start_z);
    r.w = static_cast<u16>(std::max(std::min(end_x - r.x, kMaxCell - r.x), 1));
    r.h = static_cast<u16>(std::max(std::min(end_z - r.z, kMaxCell - r.z), 1));
    return r;
}

CollisionCells::Rect CollisionCells::box_rect(f32 min_x, f32 min_z, f32 max_x, f32 max_z) {
    const i32 start_x = static_cast<i32>(std::floor(tame(min_x))) >> kCellShift;
    const i32 start_z = static_cast<i32>(std::floor(tame(min_z))) >> kCellShift;
    const i32 end_x = (static_cast<i32>(std::ceil(tame(max_x))) + 3) >> kCellShift;
    const i32 end_z = (static_cast<i32>(std::ceil(tame(max_z))) + 3) >> kCellShift;
    Rect r;
    r.x = clamp_start(start_x);
    r.z = clamp_start(start_z);
    r.w = clamp_extent(end_x - r.x, r.x);
    r.h = clamp_extent(end_z - r.z, r.z);
    return r;
}

std::optional<CollisionCells::Rect> CollisionCells::cells_of(const Entity& e, bool& finite) const {
    f32 min_x = 0.0f;
    f32 min_z = 0.0f;
    f32 max_x = 0.0f;
    f32 max_z = 0.0f;
    Vector3 lo;
    Vector3 hi;
    if (files_by_skirt(e)) {
        skirt_bounds_xz(static_cast<const Unit&>(e), min_x, min_z, max_x, max_z);
    } else if (e.has_reliable_world_aabb_y() && e.cached_world_aabb(lo, hi)) {
        // The cached offsets give collision_bounds_xz()'s very values (same products, same
        // order; the half-extents' zero signs vanish under abs) for a shape and orientation
        // that are all finite, which a reliable cache is.
        min_x = lo.x;
        min_z = lo.z;
        max_x = hi.x;
        max_z = hi.z;
    } else if (!collision_bounds_xz(e, min_x, min_z, max_x, max_z)) {
        finite = true;
        return std::nullopt;
    }
    finite = std::isfinite(min_x) && std::isfinite(min_z) && std::isfinite(max_x) &&
             std::isfinite(max_z);
    Rect r = box_rect(min_x, min_z, max_x, max_z);
    // No wider or deeper than the map: a box that big covers every cell
    // anyway. Only a broken shape or orientation makes one, and Moho would
    // fill its full span, up to 65535 cells square.
    r.w = static_cast<u16>(std::min<i32>(r.w, width_));
    r.h = static_cast<u16>(std::min<i32>(r.h, height_));
    return r;
}

CollisionCells::BucketPool& CollisionCells::pool_for(const Entity& e) {
    if (e.is_unit()) {
        return units_;
    }
    if (e.is_prop()) {
        return props_;
    }
    return others_;
}

void CollisionCells::add(Entity& e, bool finite) {
    BucketPool& pool = pool_for(e);
    const CellLink& l = e.cell_link();
    if (e.is_unit() && (!finite || l.w == 0 || l.h == 0)) {
        pool.unindexed.push_back(&e);
    }
    // Rows step by the width; a cell past the map's edge wraps through the
    // mask, as Moho's index does. Head-inserting into each cell's doubly-linked
    // list maintains exact Moho TDatList LIFO order (last linked first).
    const u32 single_bit = (l.w == 1 && l.h == 1) ? kSingleCellBit : 0u;
    u32 ent_head = kNil;
    u32 row = static_cast<u32>(l.x) + (static_cast<u32>(l.z) << shift_);
    for (u32 j = 0; j < l.h; ++j, row += static_cast<u32>(width_)) {
        for (u32 i = 0; i < l.w; ++i) {
            const u32 cell = (row + i) & last_index_;
            u32 idx = kNil;
            if (pool.free_head != kNil) {
                idx = pool.free_head;
                pool.free_head = pool.nodes[idx].next;
            } else {
                idx = static_cast<u32>(pool.nodes.size());
                pool.nodes.emplace_back();
            }
            const u32 old_head = pool.head[cell];
            Node& n = pool.nodes[idx];
            n.entity = &e;
            n.cell = cell | single_bit;
            n.prev = kNil;
            n.next = old_head;
            n.ent_next = ent_head;
            if (old_head != kNil) pool.nodes[old_head].prev = idx;
            else pool.non_empty_bits[cell >> 6u] |= (1ull << (cell & 63u));
            pool.head[cell] = idx;
            ent_head = idx;
        }
    }
    e.cell_link().mark = ent_head;
    if (e.is_unit()) ++units_epoch_;
}

void CollisionCells::remove(Entity& e) {
    BucketPool& pool = pool_for(e);
    const CellLink& l = e.cell_link();
    if (l.seq == 0) {
        return;
    }
    if (!pool.unindexed.empty()) {
        for (size_t i = 0; i < pool.unindexed.size(); ++i) {
            if (pool.unindexed[i] == &e) {
                pool.unindexed[i] = pool.unindexed.back();
                pool.unindexed.pop_back();
                break;
            }
        }
    }
    u32 idx = e.cell_link().mark;
    e.cell_link().mark = kNil;
    while (idx != kNil) {
        Node& n = pool.nodes[idx];
        const u32 next_ent = n.ent_next;
        const u32 c_idx = n.cell & ~kSingleCellBit;
        if (n.prev != kNil) pool.nodes[n.prev].next = n.next;
        else {
            pool.head[c_idx] = n.next;
            if (n.next == kNil) pool.non_empty_bits[c_idx >> 6u] &= ~(1ull << (c_idx & 63u));
        }
        if (n.next != kNil) pool.nodes[n.next].prev = n.prev;
        n.entity = nullptr;
        n.prev = kNil;
        n.ent_next = kNil;
        n.next = pool.free_head;
        pool.free_head = idx;
        idx = next_ent;
    }
    if (e.is_unit()) ++units_epoch_;
}

void CollisionCells::link(Entity& e, bool shape_set) {
    if (!initialized()) {
        return;
    }
    CellLink& l = e.cell_link();
    l.by_shape = shape_set;
    bool finite = true;
    const auto cells = cells_of(e, finite);
    if (!cells) {
        unlink(e);
        return;
    }
    const Rect& r = *cells;
    if (l.seq != 0 && same(l, r)) {
        // RelinkTo: only relink when cells change (preserving exact l.seq). Keep unindexed
        // tracking consistent if a unit transitions between finite and non-finite bounds.
        if (e.is_unit()) {
            ++units_epoch_;
            const bool needs_unindexed = !finite || r.w == 0 || r.h == 0;
            auto& u = units_.unindexed;
            const auto it = std::find(u.begin(), u.end(), &e);
            if (needs_unindexed && it == u.end()) {
                u.push_back(&e);
            } else if (!needs_unindexed && it != u.end()) {
                *it = u.back();
                u.pop_back();
            }
        }
        return;
    }
    remove(e);
    l.x = r.x;
    l.z = r.z;
    l.w = r.w;
    l.h = r.h;
    l.seq = ++seq_;
    add(e, finite);
}

void CollisionCells::unlink(Entity& e) {
    remove(e);
    e.cell_link() = CellLink{};
}

bool CollisionCells::for_each_in_rect_impl(const Rect& r, bool units, bool props, bool others,
                                           bool (*visit)(Entity&, void*), void* ctx) const {
    if (!initialized()) return false;
    const i32 x_count = std::min(static_cast<i32>(r.w), width_ - static_cast<i32>(r.x));
    const i32 z_count = std::min(height_ - static_cast<i32>(r.z), static_cast<i32>(r.h));
    if (x_count <= 0 || z_count <= 0) return false;

    // Two-tier read-only dedup: inline stack array for <= 16 distinct entities, spilling to
    // a thread-local generation-stamped hash set (or a local fallback if re-entered).
    constexpr u32 kSmallCap = 16;
    std::array<const Entity*, kSmallCap> small_seen{};
    u32 small_count = 0;
    ThreadDedup* table = nullptr;
    ThreadDedup local_fallback;
    DedupGuard tls_guard;

    const auto mark_new = [&](const Entity* e) -> bool {
        if (!table) {
            for (u32 k = 0; k < small_count; ++k) {
                if (small_seen[k] == e) return false;
            }
            if (small_count < kSmallCap) {
                small_seen[small_count++] = e;
                return true;
            }
            thread_local ThreadDedup tls_dedup;
            if (!tls_dedup.in_use) {
                tls_dedup.in_use = true;
                tls_guard.ptr = &tls_dedup;
                table = &tls_dedup;
            } else {
                table = &local_fallback;
            }
            table->reset();
            for (u32 k = 0; k < small_count; ++k) table->insert(small_seen[k]);
        }
        return table->insert(e);
    };

    const bool no_wrap = (static_cast<u32>(width_) == (1u << shift_)) &&
                         (static_cast<u32>(width_) * static_cast<u32>(height_) - 1u == last_index_);

    const auto walk_pool = [&](const BucketPool& pool, u32 index) -> bool {
        for (u32 idx = pool.head[index]; idx != kNil;) {
            const Node& n = pool.nodes[idx];
            idx = n.next;
            if ((!no_wrap || (n.cell & kSingleCellBit) == 0) && !mark_new(n.entity)) continue;
            if (visit(*n.entity, ctx)) return true;
        }
        return false;
    };

    u32 row = static_cast<u32>(r.x) + (static_cast<u32>(r.z) << shift_);
    for (i32 j = 0; j < z_count; ++j, row += static_cast<u32>(width_)) {
        for (i32 i = 0; i < x_count; ++i) {
            const u32 index = (row + static_cast<u32>(i)) & last_index_;
            if (units && walk_pool(units_, index)) return true;
            if (props && walk_pool(props_, index)) return true;
            if (others && walk_pool(others_, index)) return true;
        }
    }
    return false;
}

void CollisionCells::gather_into(const Rect& r, bool units, bool props, bool others,
                                 std::vector<Entity*>& out) const {
    out.clear();
    for_each_in_rect(r, units, props, others, [&](Entity& e) { out.push_back(&e); });
}

std::vector<Entity*> CollisionCells::gather(const Rect& r, bool units, bool props,
                                            bool others) const {
    std::vector<Entity*> out;
    gather_into(r, units, props, others, out);
    return out;
}

void CollisionCells::restore(std::vector<Entity*> entities, u64 count) {
    std::sort(entities.begin(), entities.end(), [](const Entity* a, const Entity* b) {
        return a->cell_link().seq < b->cell_link().seq;
    });
    for (Entity* e : entities) {
        CellLink& l = e->cell_link();
        const u64 seq = l.seq;
        const bool by_shape = l.by_shape;
        l = CellLink{};
        if (seq == 0 || !initialized()) {
            continue;
        }
        l.by_shape = by_shape;
        bool finite = true;
        const auto cells = cells_of(*e, finite);
        if (!cells) continue;
        l.x = cells->x;
        l.z = cells->z;
        l.w = cells->w;
        l.h = cells->h;
        l.seq = seq;
        add(*e, finite);
    }
    seq_ = count;
}

} // namespace osc::sim
