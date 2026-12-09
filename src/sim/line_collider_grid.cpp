#include "sim/line_collider_grid.hpp"

#include "sim/entity.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <utility>

namespace osc::sim {

namespace {

constexpr f32 kInvCellSize = 1.0f / static_cast<f32>(LineColliderGrid::CELL_SIZE);
// Small padding on cell corridor bounds so float rounding at an exact cell or
// reach boundary never drops a grazing collider.
constexpr f32 kCorridorEps = 1e-3f;
constexpr f32 kSlabEps = 1e-4f;

i32 world_to_cell_coord(f32 w, u32 limit) {
    if (!std::isfinite(w) || w <= 0.0f) return 0;
    const f32 scaled = std::floor(w * kInvCellSize);
    const f32 max_c = static_cast<f32>(limit - 1);
    if (scaled >= max_c) return static_cast<i32>(limit - 1);
    return static_cast<i32>(scaled);
}

struct SegmentQuery {
    f32 x0 = 0.0f;
    f32 z0 = 0.0f;
    f32 dx = 0.0f;
    f32 dz = 0.0f;
    f32 min_x = 0.0f;
    f32 max_x = 0.0f;
    f32 min_z = 0.0f;
    f32 max_z = 0.0f;
    f32 inv_dx = 0.0f;
    f32 inv_dz = 0.0f;
    bool diagonal = false;
};

SegmentQuery make_segment_query(f32 x0, f32 z0, f32 x1, f32 z1) {
    SegmentQuery q;
    q.x0 = x0;
    q.z0 = z0;
    q.dx = x1 - x0;
    q.dz = z1 - z0;
    q.min_x = std::min(x0, x1);
    q.max_x = std::max(x0, x1);
    q.min_z = std::min(z0, z1);
    q.max_z = std::max(z0, z1);
    if (std::abs(q.dx) >= 1e-6f && std::abs(q.dz) >= 1e-6f) {
        q.inv_dx = 1.0f / q.dx;
        q.inv_dz = 1.0f / q.dz;
        q.diagonal = true;
    }
    return q;
}

/// Whether the 2D segment in `q` intersects the square `[px - r, px + r] x [pz - r, pz + r]`.
/// Written in positive-comparison form so NaN in `px`, `pz`, or `r` always rejects.
bool segment_hits_square(const SegmentQuery& q, f32 px, f32 pz, f32 r) {
    if (!(px >= q.min_x - r && px <= q.max_x + r && pz >= q.min_z - r && pz <= q.max_z + r)) {
        return false;
    }
    if (!q.diagonal) return true;
    const f32 r_pad = r + kSlabEps;
    f32 tx0 = (px - r_pad - q.x0) * q.inv_dx;
    f32 tx1 = (px + r_pad - q.x0) * q.inv_dx;
    if (tx0 > tx1) std::swap(tx0, tx1);
    f32 tz0 = (pz - r_pad - q.z0) * q.inv_dz;
    f32 tz1 = (pz + r_pad - q.z0) * q.inv_dz;
    if (tz0 > tz1) std::swap(tz0, tz1);
    const f32 t_enter = std::max(0.0f, std::max(tx0, tz0));
    const f32 t_exit = std::min(1.0f, std::min(tx1, tz1));
    return t_enter <= t_exit;
}

bool is_indexable(const Entity& entity) {
    return !entity.is_prop() && !entity.destroyed() &&
           entity.collision_shape().type != CollisionShapeType::NONE &&
           static_cast<bool>(entity.entity_id());
}

} // namespace

// --- SlotMap ---

LineColliderGrid::SlotMap::Slot* LineColliderGrid::SlotMap::find(u64 key) {
    if (slots.empty() || key == kEmpty || key == kTombstone) return nullptr;
    for (size_t i = home(key);; i = (i + 1) & mask) {
        Slot& s = slots[i];
        if (s.key == key) return &s;
        if (s.key == kEmpty) return nullptr;
    }
}

const LineColliderGrid::SlotMap::Slot* LineColliderGrid::SlotMap::find(u64 key) const {
    if (slots.empty() || key == kEmpty || key == kTombstone) return nullptr;
    for (size_t i = home(key);; i = (i + 1) & mask) {
        const Slot& s = slots[i];
        if (s.key == key) return &s;
        if (s.key == kEmpty) return nullptr;
    }
}

void LineColliderGrid::SlotMap::rebuild(size_t capacity) {
    capacity = std::max(kMinCapacity, std::bit_ceil(capacity));
    std::vector<Slot> old = std::move(slots);
    slots.assign(capacity, Slot{});
    mask = capacity - 1;
    shift = 64u - static_cast<u32>(std::countr_zero(capacity));
    used = 0;
    live = 0;
    for (const Slot& s : old) {
        if (s.key == kEmpty || s.key == kTombstone) continue;
        for (size_t i = home(s.key);; i = (i + 1) & mask) {
            if (slots[i].key == kEmpty) {
                slots[i] = s;
                ++used;
                ++live;
                break;
            }
        }
    }
}

void LineColliderGrid::SlotMap::insert_or_assign(u64 key, Entity* entity, i32 bucket, u32 index) {
    if (slots.empty()) {
        rebuild(kMinCapacity);
    } else if ((used + 1) * 2 > slots.size()) {
        // Grow only if live entries need more capacity; otherwise compact tombstones in place.
        const size_t target = (live + 1) * 4 > slots.size() ? slots.size() * 2 : slots.size();
        rebuild(target);
    }
    Slot* first_tombstone = nullptr;
    for (size_t i = home(key);; i = (i + 1) & mask) {
        Slot& s = slots[i];
        if (s.key == key) {
            s.entity = entity;
            s.bucket = bucket;
            s.index = index;
            return;
        }
        if (s.key == kTombstone) {
            if (!first_tombstone) first_tombstone = &s;
        } else if (s.key == kEmpty) {
            Slot& dst = first_tombstone ? *first_tombstone : s;
            if (!first_tombstone) ++used;
            dst.key = key;
            dst.entity = entity;
            dst.bucket = bucket;
            dst.index = index;
            ++live;
            return;
        }
    }
}

bool LineColliderGrid::SlotMap::erase(u64 key, Entity*& out_entity, i32& out_bucket,
                                      u32& out_index) {
    Slot* s = find(key);
    if (!s) return false;
    out_entity = s->entity;
    out_bucket = s->bucket;
    out_index = s->index;
    s->key = kTombstone;
    s->entity = nullptr;
    s->bucket = -1;
    s->index = 0;
    --live;
    return true;
}

void LineColliderGrid::SlotMap::clear() {
    slots.clear();
    mask = 0;
    shift = 64;
    used = 0;
    live = 0;
}

// --- LineColliderGrid ---

void LineColliderGrid::init(u32 map_width, u32 map_height) {
    note_delta_overflow();
    slot_map_.clear();
    large_colliders_.clear();
    cells_.clear();
    if (++gen_ == 0) gen_ = 1;

    grid_width_ = std::max(1u, (map_width + CELL_SIZE - 1) / CELL_SIZE);
    grid_height_ = std::max(1u, (map_height + CELL_SIZE - 1) / CELL_SIZE);
    cells_.resize(static_cast<size_t>(grid_width_) * grid_height_);
    initialized_ = true;
}

void LineColliderGrid::clear() {
    note_delta_overflow();
    slot_map_.clear();
    large_colliders_.clear();
    cells_.clear();
    if (++gen_ == 0) gen_ = 1;
    grid_width_ = 0;
    grid_height_ = 0;
    initialized_ = false;
}

void LineColliderGrid::begin_delta_recording() {
    delta_removed_.clear();
    delta_added_or_moved_.clear();
    delta_overflowed_ = false;
    record_deltas_ = true;
}

void LineColliderGrid::record_removed(EntityId id) {
    if (!record_deltas_ || delta_overflowed_ || !id) return;
    if (delta_removed_.size() >= kMaxDeltaEntries) {
        delta_overflowed_ = true;
        return;
    }
    delta_removed_.push_back(id);
}

void LineColliderGrid::record_collider_changed(const Entity& entity) {
    if (!record_deltas_ || delta_overflowed_) return;
    const EntityId id = entity.entity_id();
    if (!id || entity.is_prop()) return;
    if (delta_added_or_moved_.size() >= kMaxDeltaEntries) {
        delta_overflowed_ = true;
        return;
    }
    DeltaBox box{};
    box.id = id;
    Vector3 bmin{}, bmax{};
    if (entity.has_reliable_world_aabb_y() && entity.cached_world_aabb(bmin, bmax) &&
        std::isfinite(bmin.x) && std::isfinite(bmin.y) && std::isfinite(bmin.z) &&
        std::isfinite(bmax.x) && std::isfinite(bmax.y) && std::isfinite(bmax.z)) {
        const f32 pad_x = 1e-3f * (1.0f + (bmax.x - bmin.x)) + kCorridorEps;
        const f32 pad_y = 1e-3f * (1.0f + (bmax.y - bmin.y)) + kCorridorEps;
        const f32 pad_z = 1e-3f * (1.0f + (bmax.z - bmin.z)) + kCorridorEps;
        box.min_x = bmin.x - pad_x;
        box.min_y = bmin.y - pad_y;
        box.min_z = bmin.z - pad_z;
        box.max_x = bmax.x + pad_x;
        box.max_y = bmax.y + pad_y;
        box.max_z = bmax.z + pad_z;
    } else {
        const Vector3& pos = entity.position();
        const f32 reach = entity.shape_reach();
        if (!std::isfinite(pos.x) || !std::isfinite(pos.z) || !std::isfinite(reach)) {
            delta_overflowed_ = true;
            return;
        }
        const f32 r = std::max(reach, 0.0f) + kCorridorEps;
        box.min_x = pos.x - r;
        box.max_x = pos.x + r;
        box.min_y = -std::numeric_limits<f32>::infinity();
        box.max_y = std::numeric_limits<f32>::infinity();
        box.min_z = pos.z - r;
        box.max_z = pos.z + r;
    }
    delta_added_or_moved_.push_back(box);
}

bool LineColliderGrid::delta_affects_segment(f32 min_x, f32 max_x, f32 min_y, f32 max_y, f32 min_z,
                                             f32 max_z, const std::pair<f32, EntityId>* hits,
                                             u8 hit_count, EntityId launcher_id, EntityId target_id,
                                             bool check_entity_collisions) const noexcept {
    if (delta_overflowed_) return true;
    for (EntityId rid : delta_removed_) {
        if (rid == launcher_id || rid == target_id) return true;
        for (u8 i = 0; i < hit_count; ++i) {
            if (hits[i].second == rid) return true;
        }
    }
    for (const DeltaBox& d : delta_added_or_moved_) {
        if (d.id == launcher_id || d.id == target_id) return true;
        for (u8 i = 0; i < hit_count; ++i) {
            if (hits[i].second == d.id) return true;
        }
        if (check_entity_collisions && !(d.max_x < min_x || d.min_x > max_x || d.max_y < min_y ||
                                         d.min_y > max_y || d.max_z < min_z || d.min_z > max_z)) {
            return true;
        }
    }
    return false;
}

i32 LineColliderGrid::world_to_cell_x(f32 wx) const {
    return world_to_cell_coord(wx, grid_width_);
}

i32 LineColliderGrid::world_to_cell_z(f32 wz) const {
    return world_to_cell_coord(wz, grid_height_);
}

void LineColliderGrid::remove_from_bucket(i32 bucket, u32 index) {
    if (bucket == kLargeBucket) {
        if (index + 1 < large_colliders_.size()) {
            large_colliders_[index] = large_colliders_.back();
            Entity* moved = large_colliders_[index].entity;
            if (moved && moved->line_grid_owner() == this && moved->line_grid_gen() == gen_) {
                moved->set_line_grid_slot(index);
            } else if (SlotMap::Slot* s = slot_map_.find(large_colliders_[index].id.key())) {
                s->index = index;
            }
        }
        large_colliders_.pop_back();
        return;
    }
    auto& cell = cells_[static_cast<size_t>(bucket)];
    if (index + 1 < cell.size()) {
        cell[index] = cell.back();
        Entity* moved = cell[index].entity;
        if (moved && moved->line_grid_owner() == this && moved->line_grid_gen() == gen_) {
            moved->set_line_grid_slot(index);
        } else if (SlotMap::Slot* s = slot_map_.find(cell[index].id.key())) {
            s->index = index;
        }
    }
    cell.pop_back();
}

u32 LineColliderGrid::push_to_cell(i32 bucket, Entity& entity, f32 px, f32 py, f32 pz,
                                   f32 y_reach) {
    auto& cell = cells_[static_cast<size_t>(bucket)];
    const auto idx = static_cast<u32>(cell.size());
    cell.push_back({&entity, entity.entity_id(), px, py, pz, y_reach});
    return idx;
}

u32 LineColliderGrid::push_to_large(Entity& entity, f32 px, f32 py, f32 pz, f32 reach,
                                    f32 y_reach) {
    const auto idx = static_cast<u32>(large_colliders_.size());
    large_colliders_.push_back({&entity, entity.entity_id(), px, py, pz, reach, y_reach});
    return idx;
}

void LineColliderGrid::add_or_update(Entity& entity) {
    if (!initialized_) return;
    if (!is_indexable(entity)) {
        remove(entity);
        return;
    }
    if (record_deltas_) record_collider_changed(entity);
    const Vector3& pos = entity.position();
    const f32 reach = entity.shape_reach();
    const f32 y_reach = (entity.has_reliable_world_aabb_y() && std::isfinite(reach))
                            ? reach
                            : std::numeric_limits<f32>::infinity();
    // Negated <= so NaN or +Inf shape_reach routes to large_colliders_ rather than cells_.
    const bool is_large = !(reach <= MAX_INLINE_REACH);
    const i32 target_bucket =
        is_large ? kLargeBucket : cell_index(world_to_cell_x(pos.x), world_to_cell_z(pos.z));

    // Inline O(1) fast path for entities owned by this grid.
    if (entity.line_grid_owner() == this && entity.line_grid_gen() == gen_) {
        const i32 old_bucket = entity.line_grid_bucket();
        const u32 old_index = entity.line_grid_slot();
        if (old_bucket == target_bucket) {
            if (target_bucket == kLargeBucket) {
                LargeEntry& e = large_colliders_[old_index];
                e.entity = &entity;
                e.x = pos.x;
                e.y = pos.y;
                e.z = pos.z;
                e.reach = reach;
                e.y_reach = y_reach;
            } else {
                CellEntry& e = cells_[static_cast<size_t>(target_bucket)][old_index];
                e.entity = &entity;
                e.x = pos.x;
                e.y = pos.y;
                e.z = pos.z;
                e.y_reach = y_reach;
            }
            return;
        }
        const u32 new_index =
            is_large ? push_to_large(entity, pos.x, pos.y, pos.z, reach, y_reach)
                     : push_to_cell(target_bucket, entity, pos.x, pos.y, pos.z, y_reach);
        entity.set_line_grid_handle(this, gen_, target_bucket, new_index);
        remove_from_bucket(old_bucket, old_index);
        return;
    }

    const u64 key = entity.entity_id().key();
    if (SlotMap::Slot* existing = slot_map_.find(key)) {
        if (existing->bucket == target_bucket) {
            if (target_bucket == kLargeBucket) {
                LargeEntry& e = large_colliders_[existing->index];
                e.entity = &entity;
                e.x = pos.x;
                e.y = pos.y;
                e.z = pos.z;
                e.reach = reach;
                e.y_reach = y_reach;
            } else {
                CellEntry& e = cells_[static_cast<size_t>(target_bucket)][existing->index];
                e.entity = &entity;
                e.x = pos.x;
                e.y = pos.y;
                e.z = pos.z;
                e.y_reach = y_reach;
            }
            return;
        }
        const i32 old_bucket = existing->bucket;
        const u32 old_index = existing->index;
        const u32 new_index =
            is_large ? push_to_large(entity, pos.x, pos.y, pos.z, reach, y_reach)
                     : push_to_cell(target_bucket, entity, pos.x, pos.y, pos.z, y_reach);
        existing->bucket = target_bucket;
        existing->index = new_index;
        remove_from_bucket(old_bucket, old_index);
        return;
    }

    const u32 new_index = is_large
                              ? push_to_large(entity, pos.x, pos.y, pos.z, reach, y_reach)
                              : push_to_cell(target_bucket, entity, pos.x, pos.y, pos.z, y_reach);
    if (entity.line_grid_owner() == nullptr || entity.line_grid_owner() == this) {
        entity.set_line_grid_handle(this, gen_, target_bucket, new_index);
        slot_map_.insert_or_assign(key, &entity, kInlineBucket, 0);
    } else {
        slot_map_.insert_or_assign(key, &entity, target_bucket, new_index);
    }
}

void LineColliderGrid::update_position(Entity& entity) {
    if (!initialized_ || !is_indexable(entity)) return;
    if (record_deltas_) record_collider_changed(entity);
    const Vector3& pos = entity.position();

    // Hot O(1) inline path: zero SlotMap lookup on both in-cell updates and cell hops.
    if (entity.line_grid_owner() == this && entity.line_grid_gen() == gen_) {
        const i32 old_bucket = entity.line_grid_bucket();
        const u32 old_index = entity.line_grid_slot();
        if (old_bucket == kLargeBucket) {
            LargeEntry& e = large_colliders_[old_index];
            e.x = pos.x;
            e.y = pos.y;
            e.z = pos.z;
            return;
        }
        const i32 new_bucket = cell_index(world_to_cell_x(pos.x), world_to_cell_z(pos.z));
        if (new_bucket == old_bucket) {
            CellEntry& e = cells_[static_cast<size_t>(new_bucket)][old_index];
            e.x = pos.x;
            e.y = pos.y;
            e.z = pos.z;
            return;
        }
        const f32 y_reach = cells_[static_cast<size_t>(old_bucket)][old_index].y_reach;
        const u32 new_index = push_to_cell(new_bucket, entity, pos.x, pos.y, pos.z, y_reach);
        entity.set_line_grid_handle(this, gen_, new_bucket, new_index);
        remove_from_bucket(old_bucket, old_index);
        return;
    }

    const u64 key = entity.entity_id().key();
    SlotMap::Slot* existing = slot_map_.find(key);
    if (!existing) {
        add_or_update(entity);
        return;
    }
    if (existing->bucket == kLargeBucket) {
        LargeEntry& e = large_colliders_[existing->index];
        e.x = pos.x;
        e.y = pos.y;
        e.z = pos.z;
        return;
    }
    const i32 new_bucket = cell_index(world_to_cell_x(pos.x), world_to_cell_z(pos.z));
    if (new_bucket == existing->bucket) {
        CellEntry& e = cells_[static_cast<size_t>(new_bucket)][existing->index];
        e.x = pos.x;
        e.y = pos.y;
        e.z = pos.z;
        return;
    }
    const i32 old_bucket = existing->bucket;
    const u32 old_index = existing->index;
    const f32 y_reach = cells_[static_cast<size_t>(old_bucket)][old_index].y_reach;
    const u32 new_index = push_to_cell(new_bucket, entity, pos.x, pos.y, pos.z, y_reach);
    existing->bucket = new_bucket;
    existing->index = new_index;
    remove_from_bucket(old_bucket, old_index);
}

void LineColliderGrid::remove(EntityId id) {
    if (!id) return;
    Entity* entity = nullptr;
    i32 bucket = -1;
    u32 index = 0;
    if (!slot_map_.erase(id.key(), entity, bucket, index)) return;
    if (record_deltas_) record_removed(id);
    if (bucket == kInlineBucket) {
        if (!entity || entity->line_grid_owner() != this || entity->line_grid_gen() != gen_) {
            return;
        }
        bucket = entity->line_grid_bucket();
        index = entity->line_grid_slot();
        entity->clear_line_grid_handle();
    }
    remove_from_bucket(bucket, index);
}

void LineColliderGrid::remove(const Entity& entity) {
    remove(entity.entity_id());
}

template <bool FilterY, typename Emit>
void LineColliderGrid::visit_along_segment(f32 x0, f32 y0, f32 z0, f32 x1, f32 y1, f32 z1,
                                           Emit&& emit) const {
    if (!initialized_) return;
    if (!std::isfinite(x0) || !std::isfinite(z0) || !std::isfinite(x1) || !std::isfinite(z1)) {
        return;
    }
    const bool filter_y = FilterY && std::isfinite(y0) && std::isfinite(y1);
    const f32 seg_y_min = filter_y ? (std::min(y0, y1) - kSlabEps) : 0.0f;
    const f32 seg_y_max = filter_y ? (std::max(y0, y1) + kSlabEps) : 0.0f;

    const SegmentQuery q = make_segment_query(x0, z0, x1, z1);
    const f32 pad = MAX_INLINE_REACH + kCorridorEps;
    const i32 cz_min = world_to_cell_z(q.min_z - pad);
    const i32 cz_max = world_to_cell_z(q.max_z + pad);

    // Fast path when the fattened bounding box is at most 2 cells tall or wide:
    // the AABB corridor equals the exact cell set without per-row slab division.
    const i32 full_cx_min = world_to_cell_x(q.min_x - pad);
    const i32 full_cx_max = world_to_cell_x(q.max_x + pad);
    const bool use_slab_clip =
        q.diagonal && (cz_max - cz_min > 1) && (full_cx_max - full_cx_min > 1);

    for (i32 cz = cz_min; cz <= cz_max; ++cz) {
        i32 cx_lo = full_cx_min;
        i32 cx_hi = full_cx_max;
        if (use_slab_clip) {
            f32 t0 = 0.0f;
            f32 t1 = 1.0f;
            // Edge rows (cz == 0 and cz == grid_height_ - 1) hold out-of-bounds
            // clamped entities, so their exterior bound is unbounded.
            if (cz > 0) {
                const f32 z_lo = static_cast<f32>(cz * static_cast<i32>(CELL_SIZE)) - pad;
                const f32 t = (z_lo - q.z0) * q.inv_dz;
                if (q.dz > 0.0f) t0 = std::max(t0, t);
                else t1 = std::min(t1, t);
            }
            if (cz < static_cast<i32>(grid_height_) - 1) {
                const f32 z_hi = static_cast<f32>((cz + 1) * static_cast<i32>(CELL_SIZE)) + pad;
                const f32 t = (z_hi - q.z0) * q.inv_dz;
                if (q.dz > 0.0f) t1 = std::min(t1, t);
                else t0 = std::max(t0, t);
            }
            if (t0 > t1) continue;
            const f32 xa = q.x0 + t0 * q.dx;
            const f32 xb = q.x0 + t1 * q.dx;
            cx_lo = std::max(full_cx_min, world_to_cell_x(std::min(xa, xb) - pad));
            cx_hi = std::min(full_cx_max, world_to_cell_x(std::max(xa, xb) + pad));
        }

        const size_t row_base = static_cast<size_t>(cz) * grid_width_;
        for (i32 cx = cx_lo; cx <= cx_hi; ++cx) {
            const auto& cell = cells_[row_base + static_cast<size_t>(cx)];
            for (const CellEntry& entry : cell) {
                if constexpr (FilterY) {
                    if (filter_y && (entry.y + entry.y_reach < seg_y_min ||
                                     entry.y - entry.y_reach > seg_y_max)) {
                        continue;
                    }
                }
                if (segment_hits_square(q, entry.x, entry.z, MAX_INLINE_REACH) &&
                    !entry.entity->destroyed()) {
                    emit(entry.entity, entry.id);
                }
            }
        }
    }

    for (const LargeEntry& entry : large_colliders_) {
        if constexpr (FilterY) {
            if (filter_y &&
                (entry.y + entry.y_reach < seg_y_min || entry.y - entry.y_reach > seg_y_max)) {
                continue;
            }
        }
        if (segment_hits_square(q, entry.x, entry.z, entry.reach) && !entry.entity->destroyed()) {
            emit(entry.entity, entry.id);
        }
    }
}

void LineColliderGrid::collect_along_segment(f32 x0, f32 z0, f32 x1, f32 z1,
                                             std::vector<Entity*>& out) const {
    out.clear();
    visit_along_segment<false>(x0, 0.0f, z0, x1, 0.0f, z1,
                               [&](Entity* e, EntityId) { out.push_back(e); });
}

void LineColliderGrid::collect_along_segment_y(f32 x0, f32 y0, f32 z0, f32 x1, f32 y1, f32 z1,
                                               std::vector<Entity*>& out) const {
    out.clear();
    visit_along_segment<true>(x0, y0, z0, x1, y1, z1,
                              [&](Entity* e, EntityId) { out.push_back(e); });
}

void LineColliderGrid::collect_along_segment_ids(f32 x0, f32 z0, f32 x1, f32 z1,
                                                 std::vector<EntityId>& out, bool sort) const {
    out.clear();
    visit_along_segment<false>(x0, 0.0f, z0, x1, 0.0f, z1,
                               [&](Entity*, EntityId id) { out.push_back(id); });
    if (sort && out.size() > 1) {
        std::sort(out.begin(), out.end());
    }
}

} // namespace osc::sim
