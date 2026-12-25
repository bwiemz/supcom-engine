#include "sim/unit_blocking.hpp"

#include "sim/collision.hpp"
#include "sim/collision_cells.hpp"
#include "sim/entity_registry.hpp"
#include "sim/sim_state.hpp"
#include "sim/steering.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace osc::sim {

namespace {

f32 dot(const Vector3& a, const Vector3& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

Vector3 cross(const Vector3& a, const Vector3& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

/// The box's projection onto `axis`: [centre - r, centre + r].
void project(const OrientedBox& b, const Vector3& axis, f32& lo, f32& hi) {
    const f32 c = dot(b.centre, axis);
    f32 r = 0.0f;
    for (int i = 0; i < 3; ++i) r += std::abs(dot(b.axis[i], axis)) * b.extent[i];
    lo = c - r;
    hi = c + r;
}

/// The transport its head order waits for, or 0 (Moho's
/// UNITSTATE_WaitingForTransport, and its focus).
EntityId awaited_transport(const Unit& u) {
    return u.awaited_transport();
}

bool ignores_structures(const Unit& u) {
    return (u.footprint().flags & blueprints::kFootprintIgnoreStructures) != 0;
}

/// Hoisted owner invariants for is_source_unit() and same_formation_layer() inside
/// candidate loops.
struct OwnerBlockCtx {
    const Unit* owner = nullptr;
    EntityId owner_id{};
    i32 army = -1;
    UnitLayer layer_enum = UnitLayer::Land;
    const std::string* layer = nullptr;
    u8 fp_size_x = 1;
    u8 fp_size_z = 1;
    bool naval = false;
    bool ignores_structures = false;
    bool upgrading = false;
    EntityId awaited{};
    u64 formation = 0; ///< 0 if attacking or not in a formation

    static OwnerBlockCtx make(const Unit& u) {
        static const CategoryName kNaval{"NAVAL"};
        const blueprints::Footprint& fp = u.footprint();
        return {
            &u,
            u.entity_id(),
            u.army(),
            u.layer_enum(),
            &u.layer(),
            fp.size_x,
            fp.size_z,
            u.has_category(kNaval),
            (fp.flags & blueprints::kFootprintIgnoreStructures) != 0,
            u.has_unit_state(UnitState::Upgrading),
            awaited_transport(u),
            u.has_unit_state(UnitState::Attacking) ? 0 : formation_layer(u),
        };
    }

    static OwnerBlockCtx from_prepared(const path::BlockerOwner& b) {
        return {
            static_cast<const Unit*>(b.owner),
            b.owner_id,
            b.army,
            static_cast<UnitLayer>(b.layer_enum),
            b.layer,
            b.fp_size_x,
            b.fp_size_z,
            b.naval,
            b.ignores_structures,
            b.upgrading,
            b.awaited,
            b.formation,
        };
    }
};

bool same_formation_fast(const OwnerBlockCtx& o, const Unit& c) {
    return o.formation != 0 && c.army() == o.army && !c.has_unit_state(UnitState::Attacking) &&
           formation_layer(c) == o.formation;
}

bool is_source_unit_fast(i32 mode, const OwnerBlockCtx& o, const Unit& c) {
    static const CategoryName kNaval{"NAVAL"};
    static const CategoryName kAir{"AIR"};
    if (&c == o.owner || c.destroyed() || c.is_dying() || !c.is_mobile()) return true;
    // Planning, a unit on the move will be gone by the time it gets there.
    if (mode == 1 && c.moved_last_tick()) return true;
    if (c.has_unit_state(UnitState::Attached)) return true;
    if (c.layer_enum() != o.layer_enum ||
        (o.layer_enum == UnitLayer::Custom && *o.layer != c.layer()))
        return true;
    if (o.naval && !c.has_category(kNaval)) return true;
    if (c.has_category(kAir) && (c.layer_enum() == UnitLayer::Air || c.transport_capacity() > 0))
        return true;
    if (o.ignores_structures && c.footprint().flags == 0) return true;
    if (o.awaited && o.awaited == awaited_transport(c)) {
        return true;
    }
    if (o.upgrading && c.creator_id() == o.owner_id) return true;
    if (mode == 2) return false;
    if (c.has_category(kAir) && c.army() == o.army) return true;
    if (!o.awaited && awaited_transport(c)) {
        return false;
    }
    return outranks(*o.owner, c);
}

/// Whether `pre_filter` + AABB touch + `post_filter` says yes to any live unit whose collision
/// box touches `[lo, hi]` (touching counts). Uses the 4x4 CollisionCells grid (64x finer cell
/// area than the 32x32 unit grid) when safely inside map bounds and all units are indexed, with
/// 1-cell boundary padding for exact 4u touching and graveyard (`in_registry()`) filtering; falls
/// back to `any_unit_collider` on off-map rects, uninitialized CollisionCells, or NaN/unindexed
/// units. Cheap `pre_filter` runs BEFORE `collision_bounds` and `post_filter`.
template <typename PreFilter, typename PostFilter>
bool any_unit_touching(const SimState& sim, const Vector3& lo, const Vector3& hi,
                       PreFilter&& pre_filter, PostFilter&& post_filter) {
    const auto check_bounds_and_post = [&](const Entity& e) -> bool {
        Vector3 bmin{};
        Vector3 bmax{};
        const auto misses = [&] {
            return lo.x > bmax.x || bmin.x > hi.x || lo.y > bmax.y || bmin.y > hi.y ||
                   lo.z > bmax.z || bmin.z > hi.z;
        };
        // Reject non-overlapping units via their cached world AABB BEFORE running pre_filter
        // (which calls is_source_unit_fast -> outranks -> atan2/sin/cos/sqrt on dense clumps).
        if (e.has_reliable_world_aabb_y() && e.cached_world_aabb(bmin, bmax) && misses())
            return false;
        const auto& u = static_cast<const Unit&>(e);
        if (!pre_filter(u)) return false;
        OrientedBox cand_box{};
        bool cand_is_box = false;
        if (!collision_bounds_and_box(e, bmin, bmax, cand_box, cand_is_box)) return false;
        if (misses()) return false;
        return post_filter(u, cand_box, cand_is_box);
    };

    // CollisionCells::for_each_in_rect is const and read-only (thread-local dedup).
    const CollisionCells& cells = sim.entity_registry().collision_cells();
    const f32 world_w = static_cast<f32>(cells.width() << 2);
    const f32 world_h = static_cast<f32>(cells.height() << 2);
    if (cells.initialized() && !cells.has_unindexed_units() && std::isfinite(lo.x) &&
        std::isfinite(lo.z) && std::isfinite(hi.x) && std::isfinite(hi.z) && lo.x > 0.0f &&
        lo.z > 0.0f && hi.x < world_w && hi.z < world_h) {
        // Pad by 1 cell around exact 4u boundaries so touching boxes (bmax == 4k, lo == 4k)
        // are never missed, clamped cleanly to [0, width) x [0, height) to prevent wrapping.
        const i32 min_cx = std::max(0, (static_cast<i32>(std::floor(lo.x)) - 1) >> 2);
        const i32 min_cz = std::max(0, (static_cast<i32>(std::floor(lo.z)) - 1) >> 2);
        const i32 max_cx = std::min(cells.width(), (static_cast<i32>(std::ceil(hi.x)) + 4) >> 2);
        const i32 max_cz = std::min(cells.height(), (static_cast<i32>(std::ceil(hi.z)) + 4) >> 2);
        if (max_cx <= min_cx || max_cz <= min_cz) return false;
        const CollisionCells::Rect rect{
            static_cast<u16>(min_cx),
            static_cast<u16>(min_cz),
            static_cast<u16>(max_cx - min_cx),
            static_cast<u16>(max_cz - min_cz),
        };
        return cells.for_each_in_rect(rect, true, false, false, [&](Entity& e) -> bool {
            // Graveyard guard: unregistered units stay in CollisionCells until collect_garbage().
            if (e.destroyed() || !e.in_registry() ||
                e.collision_shape().type == CollisionShapeType::NONE) {
                return false;
            }
            // Match any_unit_collider's COLLIDER_REACH envelope (relevant for non-unit
            // quaternions).
            const f32 max_r = e.shape_reach() > EntityRegistry::COLLIDER_REACH
                                  ? e.shape_reach()
                                  : EntityRegistry::COLLIDER_REACH;
            const Vector3& p = e.position();
            if (p.x < lo.x - max_r || p.x > hi.x + max_r || p.z < lo.z - max_r ||
                p.z > hi.z + max_r) {
                return false;
            }
            return check_bounds_and_post(e);
        });
    }

    return sim.entity_registry().any_unit_collider(lo.x, lo.z, hi.x, hi.z, check_bounds_and_post);
}

const Unit* find_unit(const SimState& sim, EntityId id) {
    const Entity* e = sim.entity_registry().find(id);
    return e && e->is_unit() && !e->destroyed() ? static_cast<const Unit*>(e) : nullptr;
}

/// Whether any of `v`'s bits are set (Wm3's exact compare against zero).
bool moving_bits(const Vector3& v) {
    for (const f32 c : {v.x, v.y, v.z}) {
        u32 bits = 0;
        std::memcpy(&bits, &c, sizeof bits);
        if (bits != 0) {
            return true;
        }
    }
    return false;
}

/// A unit Moho gives an AiTransport (RULEUCC_Transport, or a pod platform).
bool has_transport(const Unit& u) {
    static const CategoryName kPodStaging{"PODSTAGINGPLATFORM"};
    return u.has_command_cap(CommandCap::Transport) || u.has_category(kPodStaging);
}

/// COORDS_CanMoveAt, `passes` the units its caller ignores besides
template <typename Passes>
bool clear_of_units(const SimState& sim, const Unit& unit, i32 x, i32 z, Passes&& passes) {
    static const CategoryName kFerryBeacon{"FERRYBEACON"};
    static const CategoryName kPodStaging{"PODSTAGINGPLATFORM"};
    const blueprints::Footprint& fp = unit.footprint();
    const f32 span = std::max(fp.size_x, fp.size_z);
    const Vector3 lo{static_cast<f32>(x), -1000.0f, static_cast<f32>(z)};
    const Vector3 hi{lo.x + span, 1000.0f, lo.z + span};
    const bool carrier = has_transport(unit);
    const bool transport_loading = carrier && unit.has_unit_state(UnitState::TransportLoading);
    const bool owner_sub = unit.layer_enum() == UnitLayer::Sub;
    return !any_unit_touching(
        sim, lo, hi,
        [&](const Unit& c) {
            if (&c == &unit || c.destroyed() || c.is_dying() || c.is_being_built()) {
                return false;
            }
            if (c.layer_enum() == UnitLayer::Air ||
                (owner_sub && c.layer_enum() != UnitLayer::Sub)) {
                return false;
            }
            if (c.has_category(kFerryBeacon) && c.creator_id() == unit.entity_id()) {
                return false;
            }
            // A transport looking for a place minds no other unit moving, nor any
            // while it loads; another transport always counts.
            const bool transport = has_transport(c) && !c.has_category(kPodStaging);
            if (carrier && !transport) {
                if (moving_bits(c.velocity()) || transport_loading) {
                    return false;
                }
            }
            return !passes(c, transport) && !c.has_unit_state(UnitState::Attached);
        },
        [](const Unit&, const OrientedBox&, bool) { return true; });
}

} // namespace

bool can_move_at(const SimState& sim, const Unit& unit, i32 x, i32 z) {
    return clear_of_units(sim, unit, x, z, [](const Unit&, bool) { return false; });
}

bool can_form_at(const SimState& sim, const Unit& unit, i32 x, i32 z, u32 formation) {
    return clear_of_units(sim, unit, x, z, [&](const Unit& c, bool transport) {
        if (!transport && moving_bits(c.velocity())) {
            return true;
        }
        if (formation == 0 || c.command_queue().empty()) {
            return false;
        }
        const UnitCommand& head = c.command_queue().front();
        return head.formed && head.begun && head.command_id == formation;
    });
}

bool boxes_overlap(const OrientedBox& a, const OrientedBox& b) {
    // The fifteen axes; a zero cross product projects both to [0, 0] and
    // passes, as Moho's does.
    const auto separated = [&](const Vector3& axis) {
        f32 alo = 0, ahi = 0, blo = 0, bhi = 0;
        project(a, axis, alo, ahi);
        project(b, axis, blo, bhi);
        return alo > bhi || blo > ahi;
    };
    for (const Vector3& axis : a.axis)
        if (separated(axis)) return false;
    for (const Vector3& axis : b.axis)
        if (separated(axis)) return false;
    for (const Vector3& u : a.axis)
        for (const Vector3& v : b.axis)
            if (separated(cross(u, v))) return false;
    return true;
}

bool box_sphere_overlap(const OrientedBox& box, const Vector3& centre, f32 radius) {
    const Vector3 d{centre.x - box.centre.x, centre.y - box.centre.y, centre.z - box.centre.z};
    f32 outside = 0.0f;
    for (int i = 0; i < 3; ++i) {
        const f32 along = std::abs(dot(d, box.axis[i]));
        if (along > box.extent[i]) outside += (along - box.extent[i]) * (along - box.extent[i]);
    }
    return outside <= radius * radius;
}

bool shape_overlaps_box(const Entity& e, const OrientedBox& box) {
    const CollisionShape& s = e.collision_shape();
    switch (s.type) {
    case CollisionShapeType::BOX: return boxes_overlap(*collision_box(e), box);
    case CollisionShapeType::SPHERE: return box_sphere_overlap(box, collision_centre(e), s.sx);
    default: return false;
    }
}

bool is_source_unit(i32 mode, const Unit& owner, const Unit& c) {
    return is_source_unit_fast(mode, OwnerBlockCtx::make(owner), c);
}

namespace {

bool unit_blocked_with_ctx(const SimState& sim, const OwnerBlockCtx& ctx, path::Cell cell,
                           i32 mode) {
    const f32 span = std::max(ctx.fp_size_x, ctx.fp_size_z);
    const Vector3 lo{static_cast<f32>(cell.x), -1000.0f, static_cast<f32>(cell.z)};
    const Vector3 hi{lo.x + span, 1000.0f, lo.z + span};
    // The footprint's box, at the middle of the span's square.
    OrientedBox box;
    box.centre = {(lo.x + hi.x) * 0.5f, 0.0f, (lo.z + hi.z) * 0.5f};
    box.axis[0] = {1, 0, 0};
    box.axis[1] = {0, 1, 0};
    box.axis[2] = {0, 0, 1};
    box.extent[0] = static_cast<f32>(ctx.fp_size_x) * 0.5f;
    box.extent[1] = 1000.0f;
    box.extent[2] = static_cast<f32>(ctx.fp_size_z) * 0.5f;
    return any_unit_touching(
        sim, lo, hi,
        [&](const Unit& c) {
            const UnitLayer layer = c.layer_enum();
            if (layer == UnitLayer::Land) {
                if (ctx.ignores_structures && !ignores_structures(c)) return false;
            } else if (layer == UnitLayer::Air || layer == UnitLayer::Sub) {
                return false;
            }
            // Units in one formation don't block each other.
            return !same_formation_fast(ctx, c) && !is_source_unit_fast(mode, ctx, c);
        },
        [&](const Unit& c, const OrientedBox& cand_box, bool cand_is_box) {
            if (!c.is_mobile()) return true;
            if (std::max(c.footprint().size_x, c.footprint().size_z) <= 1) return true;
            if (cand_is_box) return boxes_overlap(cand_box, box);
            return box_sphere_overlap(box, cand_box.centre, cand_box.extent[0]);
        });
}

} // namespace

bool UnitBlockers::prepare_owner(EntityId unit_id, path::BlockerOwner& out) const {
    const Unit* unit = find_unit(sim_, unit_id);
    if (!unit) {
        out = {};
        return false;
    }
    const OwnerBlockCtx ctx = OwnerBlockCtx::make(*unit);
    out.owner = ctx.owner;
    out.owner_id = ctx.owner_id;
    out.army = ctx.army;
    out.layer_enum = static_cast<u8>(ctx.layer_enum);
    out.layer = ctx.layer;
    out.fp_size_x = ctx.fp_size_x;
    out.fp_size_z = ctx.fp_size_z;
    out.size_x = unit->size_x();
    out.naval = ctx.naval;
    out.ignores_structures = ctx.ignores_structures;
    out.upgrading = ctx.upgrading;
    out.awaited = ctx.awaited;
    out.formation = ctx.formation;
    return true;
}

bool UnitBlockers::unit_blocked_prepared(const path::BlockerOwner& owner, path::Cell cell,
                                         i32 mode) const {
    if (!owner.owner) return false;
    return unit_blocked_with_ctx(sim_, OwnerBlockCtx::from_prepared(owner), cell, mode);
}

bool UnitBlockers::unit_blocked(EntityId unit_id, path::Cell cell, i32 mode) const {
    const Unit* unit = find_unit(sim_, unit_id);
    if (!unit) return false;
    return unit_blocked_with_ctx(sim_, OwnerBlockCtx::make(*unit), cell, mode);
}

bool UnitBlockers::unit_blocked_at(EntityId unit_id, f32 x, f32 z, i32 mode) const {
    const Unit* unit = find_unit(sim_, unit_id);
    if (!unit) return false;
    // SFootprint::ToCellPos: the corner, rounded half to even.
    const blueprints::Footprint& fp = unit->footprint();
    const path::Cell cell{static_cast<i16>(std::lrint(x - static_cast<f32>(fp.size_x) * 0.5f)),
                          static_cast<i16>(std::lrint(z - static_cast<f32>(fp.size_z) * 0.5f))};
    return unit_blocked_with_ctx(sim_, OwnerBlockCtx::make(*unit), cell, mode);
}

bool UnitBlockers::unit_blocked_at_prepared(const path::BlockerOwner& owner, f32 x, f32 z,
                                            i32 mode) const {
    if (!owner.owner) return false;
    const path::Cell cell{
        static_cast<i16>(std::lrint(x - static_cast<f32>(owner.fp_size_x) * 0.5f)),
        static_cast<i16>(std::lrint(z - static_cast<f32>(owner.fp_size_z) * 0.5f))};
    return unit_blocked_with_ctx(sim_, OwnerBlockCtx::from_prepared(owner), cell, mode);
}

namespace {

bool swept_blocked_with_ctx(const SimState& sim, const OwnerBlockCtx& ctx, f32 size_x,
                            const path::WorldPoint& from, const path::WorldPoint& to, i32 mode) {
    if (from.x == to.x && from.y == to.y && from.z == to.z) return false;
    // A box from centre to centre, 1.11 of the blueprint's SizeX wide.
    Vector3 dir{to.x - from.x, 0.0f, to.z - from.z};
    const f32 flat = std::sqrt(dir.x * dir.x + dir.z * dir.z);
    if (flat > 0.0f) dir = {dir.x / flat, 0.0f, dir.z / flat};
    else dir = {0.0f, 0.0f, 0.0f};
    OrientedBox box;
    box.centre = {(from.x + to.x) * 0.5f, (from.y + to.y) * 0.5f, (from.z + to.z) * 0.5f};
    box.axis[0] = {dir.z, 0.0f, -dir.x}; // a quarter turn about Y
    box.axis[1] = {0, 1, 0};
    box.axis[2] = dir;
    box.extent[0] = size_x * 0.55555558f;
    box.extent[1] = 1000.0f;
    box.extent[2] = flat * 0.5f;
    // The box's world bounds, each axis spanning its turned half-extents.
    const auto reach = [&](f32 Vector3::* m) {
        f32 r = 0.0f;
        for (int i = 0; i < 3; ++i) r += std::abs(box.axis[i].*m) * box.extent[i];
        return r;
    };
    const Vector3 lo{box.centre.x - reach(&Vector3::x), box.centre.y - reach(&Vector3::y),
                     box.centre.z - reach(&Vector3::z)};
    const Vector3 hi{box.centre.x + reach(&Vector3::x), box.centre.y + reach(&Vector3::y),
                     box.centre.z + reach(&Vector3::z)};
    return any_unit_touching(
        sim, lo, hi,
        [&](const Unit& c) {
            const UnitLayer layer = c.layer_enum();
            if (layer == UnitLayer::Air || layer == UnitLayer::Sub) return false;
            return !same_formation_fast(ctx, c) && !is_source_unit_fast(mode, ctx, c);
        },
        [&](const Unit&, const OrientedBox& cand_box, bool cand_is_box) {
            if (cand_is_box) return boxes_overlap(cand_box, box);
            return box_sphere_overlap(box, cand_box.centre, cand_box.extent[0]);
        });
}

} // namespace

bool UnitBlockers::swept_blocked_prepared(const path::BlockerOwner& owner,
                                          const path::WorldPoint& from, const path::WorldPoint& to,
                                          i32 mode) const {
    if (!owner.owner) return false;
    return swept_blocked_with_ctx(sim_, OwnerBlockCtx::from_prepared(owner), owner.size_x, from, to,
                                  mode);
}

bool UnitBlockers::swept_blocked(EntityId unit_id, const path::WorldPoint& from,
                                 const path::WorldPoint& to, i32 mode) const {
    const Unit* unit = find_unit(sim_, unit_id);
    if (!unit) return false;
    return swept_blocked_with_ctx(sim_, OwnerBlockCtx::make(*unit), unit->size_x(), from, to, mode);
}

u64 UnitBlockers::owner_fingerprint(EntityId unit_id) const {
    const Unit* unit = find_unit(sim_, unit_id);
    if (!unit) return 0;
    const OwnerBlockCtx ctx = OwnerBlockCtx::make(*unit);
    Fnv f;
    f.mix(ctx.owner_id.key());
    f.mix(static_cast<u32>(ctx.army));
    f.mix(static_cast<u64>(static_cast<u8>(ctx.layer_enum)) |
          (static_cast<u64>(ctx.fp_size_x) << 8) | (static_cast<u64>(ctx.fp_size_z) << 16) |
          (static_cast<u64>(ctx.naval ? 1 : 0) << 24) |
          (static_cast<u64>(ctx.ignores_structures ? 1 : 0) << 25) |
          (static_cast<u64>(ctx.upgrading ? 1 : 0) << 26) |
          (static_cast<u64>(unit->immobile() ? 1 : 0) << 27) |
          (static_cast<u64>(unit->runs_move_task() ? 1 : 0) << 28) |
          (static_cast<u64>(unit->is_air_unit() ? 1 : 0) << 29) |
          (static_cast<u64>(static_cast<u8>(unit->motion_type_enum())) << 32));
    if (ctx.layer_enum == UnitLayer::Custom && ctx.layer) {
        for (const char ch : *ctx.layer) f.mix(static_cast<u8>(ch));
    }
    f.mix(ctx.awaited.key());
    f.mix(ctx.formation);
    f.mix(unit->guarded_unit_id().key());
    f.mix_f32(unit->footprint_size_x());
    f.mix_f32(unit->footprint_size_z());
    f.mix_f32(unit->position().x);
    f.mix_f32(unit->position().z);
    f.mix_f32(unit->orientation().x);
    f.mix_f32(unit->orientation().y);
    f.mix_f32(unit->orientation().z);
    f.mix_f32(unit->orientation().w);
    f.mix_f32(unit->velocity().x);
    f.mix_f32(unit->velocity().z);
    return f.h;
}

} // namespace osc::sim
