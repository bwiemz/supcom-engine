#include "sim/path_finder.hpp"

#include "map/terrain.hpp"
#include "sim/path_clusters.hpp" // octile_distance
#include "sim/path_tables.hpp"   // TerrainCapsCache

#include <algorithm>
#include <cmath>

namespace osc::sim::path {

namespace {

bool strict(const OccupancyRect& r) {
    return r.x0 < r.x1 && r.z0 < r.z1;
}

bool contains(const OccupancyRect& r, Cell c) {
    return r.x0 <= c.x && c.x < r.x1 && r.z0 <= c.z && c.z < r.z1;
}

bool overlap(const OccupancyRect& a, const OccupancyRect& b) {
    return a.x0 < b.x1 && b.x0 < a.x1 && a.z0 < b.z1 && b.z0 < a.z1;
}

/// The binary's test of a rect against the windows it remembers
/// (ShouldSearchRect, 0x005B1356): edges that touch count, where faf-re's
/// text has the strict overlap. A cluster just past a window's edge is
/// searched cell by cell too.
bool touches(const OccupancyRect& a, const OccupancyRect& b) {
    return a.x0 <= b.x1 && b.x0 <= a.x1 && a.z0 <= b.z1 && b.z0 <= a.z1;
}

bool inside(const OccupancyRect& inner, const OccupancyRect& outer) {
    return outer.x0 <= inner.x0 && inner.x1 <= outer.x1 && outer.z0 <= inner.z0 &&
           inner.z1 <= outer.z1;
}

} // namespace

void PathFinder::set_unit(const blueprints::Footprint& fp, i32 footprint_class, bool on_water) {
    footprint_ = fp;
    class_ = footprint_class;
    on_water_ = on_water;
    max_span_ = std::max<i32>(std::max(fp.size_x, fp.size_z), 1);
}

void PathFinder::set_goal(const NavGoal& goal) {
    goal_ = goal;
    if (!world_.terrain || !world_.grid) {
        goal_fits_ = true;
        return;
    }
    goal_fits_ = false;
    const OccupancyRect& r = goal.outer;
    // Its edge as Moho's SetGoal walks it: x0 to x1 and z0 to z1 both
    // inclusive, so the far line is the one just past the rect (whose
    // x1 and z1 are exclusive everywhere else). Kept as Moho has it.
    for (i32 x = r.x0; x <= r.x1; ++x) {
        for (i32 z = r.z0; z <= r.z1; ++z) {
            if (x != r.x0 && x != r.x1 && z != r.z0 && z != r.z1) {
                continue;
            }
            u8 caps = mobile_caps(footprint_, *world_.terrain, x, z,
                                  world_.caps_cache
                                      ? world_.caps_cache->lookup(footprint_, *world_.terrain, x, z)
                                      : map_caps(footprint_, *world_.terrain, x, z));
            if (on_water_) {
                caps = static_cast<u8>(caps & ~blueprints::occupancy::kSub);
            }
            if (footprint_fits(footprint_, *world_.terrain, *world_.grid, x, z, caps) != 0) {
                goal_fits_ = true;
                return;
            }
        }
    }
}

i32 PathFinder::pathcap() const {
    return goal_fits_ ? world_.pathcap : kUnreachableSearchSteps;
}

void PathFinder::prepare(const PathWorld& world, SearchType type, Cell anchor, f32 x, f32 z) {
    world_ = world;
    type_ = type;
    anchor_ = anchor;
    has_result_ = false;
    // Moho's UpdatePlayableRectGate: is the unit inside, by its span?
    const auto span = static_cast<f32>(max_span_);
    const OccupancyRect& p = world.playable;
    inside_playable_ = static_cast<f32>(p.x0) <= x - span && static_cast<f32>(p.z0) <= z - span &&
                       x + span <= static_cast<f32>(p.x1) && z + span <= static_cast<f32>(p.z1);
    const OccupancyRect at = footprint_rect(footprint_, x, z);
    if (world.terrain && world.grid) {
        const u8 caps = world.caps_cache
                            ? world.caps_cache->lookup(footprint_, *world.terrain, at.x0, at.z0)
                            : map_caps(footprint_, *world.terrain, at.x0, at.z0);
        has_occupancy_mask_ =
            footprint_fits(footprint_, *world.terrain, *world.grid, at.x0, at.z0, caps) != 0;
    } else {
        has_occupancy_mask_ = false;
    }
    if (type == SearchType::None) {
        history_.clear();
        return;
    }
    // Moho's window round the unit's cell, [x - 8, x + 8) each way, its far
    // side clipped to the map's last cell (QueueSearch's heightfield
    // width - 2). Kept as Moho has it: 16 wide, and short of the last
    // cell at the map's edge.
    const i32 last_x = world.terrain ? static_cast<i32>(world.terrain->map_width()) - 1 : 0;
    const i32 last_z = world.terrain ? static_cast<i32>(world.terrain->map_height()) - 1 : 0;
    const OccupancyRect window{std::max(0, at.x0 - 8), std::max(0, at.z0 - 8),
                               std::min(last_x, at.x0 + 8), std::min(last_z, at.z0 + 8)};
    if (!strict(window)) return;
    while (history_.size() > 2) history_.pop_back();
    history_.push_front(window);
}

void PathFinder::prepare_probe(const PathWorld& world, Cell anchor, f32 x, f32 z) {
    footprint_.flags |= blueprints::kFootprintIgnoreStructures;
    prepare(world, SearchType::None, anchor, x, z);
    has_occupancy_mask_ = true;
}

f32 PathFinder::heuristic(Cell c) const {
    const OccupancyRect& o = goal_.outer;
    const i32 dx = std::max({0, o.x0 - c.x, c.x - o.x1 + 1});
    const i32 dz = std::max({0, o.z0 - c.z, c.z - o.z1 + 1});
    return octile_distance(dx, dz) * 1.01f;
}

bool PathFinder::is_goal(Cell c) const {
    if (!contains(goal_.outer, c)) return false;
    const OccupancyRect& in = goal_.inner;
    return c.x < in.x0 || in.x1 <= c.x || c.z < in.z0 || in.z1 <= c.z;
}

bool PathFinder::should_search_rect(const OccupancyRect& r) const {
    if (!strict(r)) return false;
    // A first search looks closely round its start; a repath round the
    // windows it remembers. Either way, round the goal too.
    if (type_ == SearchType::None) {
        if (contains(r, anchor_)) return true;
    } else if (std::any_of(history_.begin(), history_.end(),
                           [&r](const OccupancyRect& h) { return strict(h) && touches(r, h); })) {
        return true;
    }
    if (!overlap(r, goal_.outer) || !strict(goal_.outer)) return false;
    return !inside(r, goal_.inner);
}

void PathFinder::prepare_traverse_cache(const PathTables& tables, TraverseCache& out) const {
    const bool track = out.track_query_bounds;
    out = {};
    out.track_query_bounds = track;
    if (has_occupancy_mask_ && world_.terrain) {
        out.caps_entry = tables.caps_cache().find_entry(footprint_, *world_.terrain);
    }
    if (type_ != SearchType::None && world_.blockers) {
        out.has_blocker_owner = world_.blockers->prepare_owner(world_.owner, out.blocker_owner);
    }
}

bool PathFinder::can_traverse_fast(Cell c, const TraverseCache& cache) const {
    const u32 key = pack_cell(c);
    const u32 slot_idx = ((key * 2654435761u) >> 24) & TraverseCache::kMemoMask;
    const auto& slot = cache.memo[slot_idx];
    if (slot.state != 0 && slot.key == key) {
        return slot.state == 2;
    }
    bool ok = true;
    if (has_occupancy_mask_ && world_.terrain && world_.grid) {
        u8 caps = cache.caps_entry
                      ? static_cast<const TerrainCapsCache::Entry*>(cache.caps_entry)->get(c.x, c.z)
                      : (world_.caps_cache
                             ? world_.caps_cache->lookup(footprint_, *world_.terrain, c.x, c.z)
                             : map_caps(footprint_, *world_.terrain, c.x, c.z));
        caps = mobile_caps(footprint_, *world_.terrain, c.x, c.z, caps);
        if (on_water_) caps = static_cast<u8>(caps & ~blueprints::occupancy::kSub);
        if (footprint_fits(footprint_, *world_.terrain, *world_.grid, c.x, c.z, caps) == 0)
            ok = false;
    }
    // A first search never minds mobile units; a leader's minds them all.
    if (ok && type_ != SearchType::None && world_.blockers) {
        cache.note_blocker_cell(c.x, c.z, max_span_);
        const i32 mode = type_ == SearchType::Leader ? 2 : 1;
        ok = cache.has_blocker_owner
                 ? !world_.blockers->unit_blocked_prepared(cache.blocker_owner, c, mode)
                 : !world_.blockers->unit_blocked(world_.owner, c, mode);
    }
    cache.memo[slot_idx] = {key, ok ? u8{2} : u8{1}};
    return ok;
}

bool PathFinder::can_traverse(Cell c) const {
    if (has_occupancy_mask_ && world_.terrain && world_.grid) {
        u8 caps = mobile_caps(footprint_, *world_.terrain, c.x, c.z,
                              world_.caps_cache
                                  ? world_.caps_cache->lookup(footprint_, *world_.terrain, c.x, c.z)
                                  : map_caps(footprint_, *world_.terrain, c.x, c.z));
        if (on_water_) caps = static_cast<u8>(caps & ~blueprints::occupancy::kSub);
        if (footprint_fits(footprint_, *world_.terrain, *world_.grid, c.x, c.z, caps) == 0)
            return false;
    }
    // A first search never minds mobile units; a leader's minds them all.
    if (type_ == SearchType::None || !world_.blockers) return true;
    return !world_.blockers->unit_blocked(world_.owner, c, type_ == SearchType::Leader ? 2 : 1);
}

bool PathFinder::in_bounds(Cell /*from*/, Cell to, f32& /*cost*/) const {
    if (world_.use_whole_map || !inside_playable_) return true;
    // By where it lands, the footprint's span inside the playable area; the
    // cell read as 16 bits unsigned, as Moho reads it.
    const auto margin = static_cast<f32>(max_span_);
    const auto x = static_cast<f32>(static_cast<u16>(to.x));
    const auto z = static_cast<f32>(static_cast<u16>(to.z));
    const OccupancyRect& p = world_.playable;
    return static_cast<f32>(p.x0) <= x - margin && static_cast<f32>(p.z0) <= z - margin &&
           x + margin <= static_cast<f32>(p.x1) && z + margin <= static_cast<f32>(p.z1);
}

void PathFinder::on_path(bool reached, std::vector<Cell> cells) {
    has_result_ = true;
    reached_ = reached;
    path_ = std::move(cells);
    if (PathListener* l = listener_) {
        listener_ = nullptr;
        l->on_path_event(reached, path_);
    }
}

void mix_footprint(Fnv& f, const blueprints::Footprint& fp) {
    f.mix(static_cast<u64>(fp.size_x) | static_cast<u64>(fp.size_z) << 8 |
          static_cast<u64>(fp.caps) << 16 | static_cast<u64>(fp.flags) << 24);
    f.mix_f32(fp.max_slope);
    f.mix_f32(fp.min_water_depth);
    f.mix_f32(fp.max_water_depth);
}

u64 PathFinder::spec_fingerprint() const {
    Fnv f;
    mix_rect(f, world_.playable);
    f.mix(static_cast<u64>(static_cast<u32>(world_.pathcap)) << 1 | (world_.use_whole_map ? 1 : 0));
    f.mix(reinterpret_cast<uintptr_t>(world_.terrain));
    f.mix(reinterpret_cast<uintptr_t>(world_.grid));
    mix_footprint(f, footprint_);
    f.mix(static_cast<u32>(class_));
    f.mix(static_cast<u64>(static_cast<u32>(max_span_)) << 1 | (on_water_ ? 1 : 0));
    mix_rect(f, goal_.outer);
    mix_rect(f, goal_.inner);
    f.mix(static_cast<u64>(type_) | (static_cast<u64>(inside_playable_ ? 1 : 0) << 8) |
          (static_cast<u64>(has_occupancy_mask_ ? 1 : 0) << 9) |
          (static_cast<u64>(goal_fits_ ? 1 : 0) << 10));
    f.mix(pack_cell(anchor_));
    f.mix(history_.size());
    for (const OccupancyRect& r : history_) mix_rect(f, r);
    if (uses_blockers()) {
        f.mix(reinterpret_cast<uintptr_t>(world_.blockers));
        f.mix(world_.owner.key());
        f.mix(world_.blockers->owner_fingerprint(world_.owner));
    }
    return f.h;
}

void PathFinder::fingerprint(Fnv& f) const {
    // world_ but its owner (the unit's id, hashed beside it): the playable
    // rect and cap the next search uses
    mix_rect(f, world_.playable);
    f.mix(static_cast<u64>(static_cast<u32>(world_.pathcap)) << 1 | (world_.use_whole_map ? 1 : 0));
    mix_footprint(f, footprint_);
    f.mix(static_cast<u32>(class_));
    f.mix(static_cast<u64>(static_cast<u32>(max_span_)) << 1 | (on_water_ ? 1 : 0));
    mix_rect(f, goal_.outer);
    mix_rect(f, goal_.inner);
    f.mix(static_cast<u64>(type_) | static_cast<u64>(goal_fits_ ? 1 : 0) << 8 |
          static_cast<u64>(inside_playable_ ? 1 : 0) << 9 |
          static_cast<u64>(has_occupancy_mask_ ? 1 : 0) << 10 |
          static_cast<u64>(has_result_ ? 1 : 0) << 11 | static_cast<u64>(reached_ ? 1 : 0) << 12 |
          static_cast<u64>(listener_ ? 1 : 0) << 13);
    f.mix(pack_cell(anchor_));
    f.mix(history_.size());
    for (const OccupancyRect& r : history_) mix_rect(f, r);
    f.mix(path_.size());
    for (const Cell c : path_) f.mix(pack_cell(c));
}

} // namespace osc::sim::path
