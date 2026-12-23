#include "sim/prepare_move.hpp"

#include "map/terrain.hpp"
#include "sim/unit.hpp"
#include "sim/unit_blocking.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <limits>
#include <vector>

namespace osc::sim {

namespace oc = blueprints::occupancy;

blueprints::Footprint move_footprint(const Unit& unit, const map::Terrain& map,
                                     const Vector3& dest) {
    blueprints::Footprint fp = unit.footprint();
    if (!unit.can_fly()) return fp;
    fp.caps = static_cast<u8>((fp.caps & ~oc::kAir) | oc::kLand);
    const u8 side = std::max<u8>(std::max(fp.size_x, fp.size_z), 1);
    fp.size_x = side;
    fp.size_z = side;
    // Retail Moho tests TRANSPORTATION; FAF's patched one CANLANDONWATER
    // (FA-Binary-Patches #20), which its blueprints-units.lua gives air transports and gunships.
    const bool lands_on_water =
        unit.has_category("TRANSPORTATION") || unit.has_category("CANLANDONWATER");
    if (lands_on_water && map.has_water() &&
        map.water_elevation() > map.get_terrain_height(dest.x, dest.z)) {
        fp.caps = static_cast<u8>(fp.caps | oc::kWater);
    }
    return fp;
}

namespace {

/// The occupancy grids footprint_fits can read for `fp`: the ground grid for LAND or SEABED caps
/// that mind structures, the water grid for WATER. map_caps only takes caps away, so a search
/// reads no other.
u8 grids_read(const blueprints::Footprint& fp) {
    constexpr u8 kLandSeabed = oc::kLand | oc::kSeabed;
    u8 grids = 0;
    if ((fp.flags & blueprints::kFootprintIgnoreStructures) == 0 && (fp.caps & kLandSeabed) != 0)
        grids |= OccupancyGrid::kGroundGrid;
    if ((fp.caps & oc::kWater) != 0) grids |= OccupancyGrid::kWaterGrid;
    return grids;
}

/// The nearest of `found` to the unit (the first on a tie), into `dest`.
void take_nearest(const Unit& unit, const std::vector<Vector3>& found, Vector3& dest) {
    const Vector3 at = unit.position();
    f32 best = std::numeric_limits<f32>::infinity();
    for (const Vector3& p : found) {
        const f32 dx = p.x - at.x;
        const f32 dy = p.y - at.y;
        const f32 dz = p.z - at.z;
        if (const f32 d = dx * dx + dy * dy + dz * dz; d < best) {
            best = d;
            dest = p;
        }
    }
}

/// Round `n` up to a power of two (at least 1).
size_t next_pow2(size_t n) {
    if (n <= 1) return 1;
    --n;
    for (size_t shift = 1; shift < sizeof(size_t) * 8; shift <<= 1) n |= n >> shift;
    return n + 1;
}

u32 float_bits(f32 v) {
    return std::bit_cast<u32>(v == 0.0f ? 0.0f : v);
}

u64 mix64(u64 x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

u64 hash_key(const PrepareMoveCache::Key& k) {
    u64 h = 0xcbf29ce484222325ULL;
    auto feed = [&](u64 v) { h = mix64(h ^ v); };
    feed((static_cast<u64>(float_bits(k.dest_x)) << 32) | float_bits(k.dest_z));
    feed((static_cast<u64>(k.fp.size_x) << 24) | (static_cast<u64>(k.fp.size_z) << 16) |
         (static_cast<u64>(k.fp.caps) << 8) | k.fp.flags);
    feed((static_cast<u64>(float_bits(k.fp.max_slope)) << 32) | float_bits(k.fp.min_water_depth));
    feed((static_cast<u64>(float_bits(k.fp.max_water_depth)) << 32) | (k.on_water ? 1ULL : 0ULL));
    feed((static_cast<u64>(static_cast<u32>(k.bounds.x0)) << 32) | static_cast<u32>(k.bounds.z0));
    feed((static_cast<u64>(static_cast<u32>(k.bounds.x1)) << 32) | static_cast<u32>(k.bounds.z1));
    feed(static_cast<u64>(static_cast<u32>(k.step)));
    return h == 0 ? 1ULL : h;
}

/// Core ring search shared by the uncached, PrepareMoveMemo, and PrepareMoveCache paths.
/// When `track_read` is non-null, records the bounding box of all cells/grid-points inspected.
/// When `out_fits` is non-null, writes whether the destination fit directly.
/// Writes the first non-empty ring's passing places into `found` (cleared before populating).
bool search_prepare_move(const Unit& unit, const map::Terrain& map, const OccupancyGrid& grid,
                         const OccupancyRect& bounds, const blueprints::Footprint& fp,
                         bool on_water, Vector3& dest, i32 step, const MoveExclusion* exclude,
                         const MoveTests& tests, OccupancyRect* track_read, bool* out_fits,
                         std::vector<Vector3>& found) {
    const i32 side = std::max<i32>(std::max(fp.size_x, fp.size_z), 1);
    const f32 hx = static_cast<f32>(fp.size_x) * 0.5f;
    const f32 hz = static_cast<f32>(fp.size_z) * 0.5f;
    // The cells the search reads, for the memo/cache: each place's footprint, its grid points to
    // the far corner (map_caps) and its cells (footprint_fits), a cell's margin about them.
    i32 read_x0 = std::numeric_limits<i32>::max();
    i32 read_z0 = std::numeric_limits<i32>::max();
    i32 read_x1 = std::numeric_limits<i32>::min();
    i32 read_z1 = std::numeric_limits<i32>::min();
    const auto note_read = [&](i32 x, i32 z) {
        if (!track_read) return;
        read_x0 = std::min(read_x0, x - 1);
        read_z0 = std::min(read_z0, z - 1);
        read_x1 = std::max(read_x1, x + side + 2);
        read_z1 = std::max(read_z1, z + side + 2);
        *track_read = {read_x0, read_z0, read_x1, read_z1};
    };
    // Moho's IsPrepareMoveCandidateValid: clear of the skirt rect (its one
    // cell, touching counting: ShouldTestPrepareMoveCellAgainstSkirt); inside
    // the bounds by its side; its footprint fits (on the Water layer, SUB
    // aside); no other unit has reserved it, nor stands on it.
    const auto valid = [&](i32 x, i32 z, f32 wx, f32 wz) {
        note_read(x, z);
        if (exclude && exclude->x1 > exclude->x0 && exclude->z1 > exclude->z0) {
            const auto cx = static_cast<f32>(x);
            const auto cz = static_cast<f32>(z);
            const bool clear = exclude->x0 > cx + 1.0f || cx > exclude->x1 ||
                               exclude->z0 > cz + 1.0f || cz > exclude->z1;
            if (!clear) return false;
        }
        const auto border = static_cast<f32>(side);
        if (wx - border < static_cast<f32>(bounds.x0) ||
            wz - border < static_cast<f32>(bounds.z0) ||
            wx + border > static_cast<f32>(bounds.x1) || wz + border > static_cast<f32>(bounds.z1))
            return false;
        u8 caps = map_caps(fp, map, x, z);
        if (on_water) caps = static_cast<u8>(caps & ~oc::kSub);
        if (footprint_fits(fp, map, grid, x, z, caps) == 0) return false;
        if (tests.reservations &&
            grid.reserved_any({x, z, x + fp.size_x, z + fp.size_z}, unit.reserved_ground())) {
            return false;
        }
        return !tests.units || can_move_at(*tests.units, unit, x, z);
    };
    // The cell the goal will be (ToCellPos, rounded). Moho truncates here,
    // the same cell for its destinations, which are cell centres; the
    // engine's order handlers also give cell edges, where only the rounded
    // one is the goal's.
    const OccupancyRect start = footprint_rect(fp, dest.x, dest.z);
    const i32 sx = start.x0;
    const i32 sz = start.z0;
    found.clear();
    if (out_fits) *out_fits = false;
    if (valid(sx, sz, dest.x, dest.z)) {
        if (out_fits) *out_fits = true;
        return true;
    }
    if (step <= 0) step = side * 2;
    int looked = 0;
    for (i32 ring = 1;; ++ring) {
        for (i32 rx = -ring; rx <= ring; ++rx) {
            const i32 rz_step = rx == -ring || rx == ring ? 1 : 2 * ring;
            for (i32 rz = -ring; rz <= ring; rz += rz_step) {
                ++looked;
                const i32 x = static_cast<i16>(sx + rx * step);
                const i32 z = static_cast<i16>(sz + rz * step);
                const f32 wx = static_cast<f32>(x) + hx;
                const f32 wz = static_cast<f32>(z) + hz;
                if (valid(x, z, wx, wz)) {
                    found.push_back({wx, 0.0f, wz});
                }
            }
        }
        if (!found.empty()) break;
        if (looked >= 900) return false;
    }
    take_nearest(unit, found, dest);
    return true;
}

} // namespace

PrepareMoveCache::PrepareMoveCache(size_t num_sets) : num_sets_(next_pow2(num_sets)) {}

void PrepareMoveCache::clear() {
    hashes_.clear();
    entries_.clear();
    clock_ = 0;
    occupied_ = 0;
    hits_ = 0;
    misses_ = 0;
}

void PrepareMoveCache::ensure_allocated() {
    if (hashes_.empty()) {
        hashes_.assign(num_sets_ * kWays, 0);
        entries_.resize(num_sets_ * kWays);
    }
}

bool prepare_move(const Unit& unit, const map::Terrain& map, const OccupancyGrid& grid,
                  const OccupancyRect& bounds, Vector3& dest, i32 step,
                  const MoveExclusion* exclude, const MoveTests& tests, PrepareMoveMemo* memo) {
    const blueprints::Footprint fp = move_footprint(unit, map, dest);
    const bool on_water = unit.layer() == "Water";
    if (exclude || tests.reservations || tests.units) memo = nullptr;
    if (memo && memo->set && memo->dest_x == dest.x && memo->dest_z == dest.z && memo->fp == fp &&
        memo->on_water == on_water && memo->bounds == bounds && memo->step == step &&
        memo->terrain_stamp <= map.stamp() && memo->grid_stamp <= grid.stamp() &&
        map.unchanged_since(memo->terrain_stamp, memo->read.x0, memo->read.z0, memo->read.x1,
                            memo->read.z1) &&
        grid.unchanged_since(memo->grid_stamp, memo->read, grids_read(fp))) {
        // What it read is as it was: the same search, so the same places. Brought forward, so
        // the next look need only see the changes after these.
        memo->terrain_stamp = map.stamp();
        memo->grid_stamp = grid.stamp();
        if (memo->fits) return true;
        if (memo->found.empty()) return false;
        take_nearest(unit, memo->found, dest);
        return true;
    }
    if (memo) {
        memo->set = true;
        memo->dest_x = dest.x;
        memo->dest_z = dest.z;
        memo->fp = fp;
        memo->on_water = on_water;
        memo->bounds = bounds;
        memo->step = step;
        memo->terrain_stamp = map.stamp();
        memo->grid_stamp = grid.stamp();
        memo->fits = false;
        memo->found.clear();
        return search_prepare_move(unit, map, grid, bounds, fp, on_water, dest, step, exclude,
                                   tests, &memo->read, &memo->fits, memo->found);
    }
    std::vector<Vector3> local;
    return search_prepare_move(unit, map, grid, bounds, fp, on_water, dest, step, exclude, tests,
                               nullptr, nullptr, local);
}

std::optional<bool> PrepareMoveCache::answer(const Unit& unit, const map::Terrain& map,
                                             const OccupancyGrid& grid, const OccupancyRect& bounds,
                                             Vector3& dest) {
    if (hashes_.empty() || std::isnan(dest.x) || std::isnan(dest.z)) return std::nullopt;
    const blueprints::Footprint fp = move_footprint(unit, map, dest);
    const i32 side = std::max<i32>(std::max(fp.size_x, fp.size_z), 1);
    const Key key{dest.x, dest.z, fp, unit.layer() == "Water", bounds, side * 2};
    const u64 h = hash_key(key);
    const size_t base = (static_cast<size_t>(h) & (num_sets_ - 1)) * kWays;
    for (size_t slot = base; slot < base + kWays; ++slot) {
        if (hashes_[slot] != h || !(entries_[slot].key == key)) continue;
        Entry& e = entries_[slot];
        // Threads that ask the same bring its stamps forward alike, whoever is first.
        const std::atomic_ref<u64> terrain_stamp(e.terrain_stamp);
        const std::atomic_ref<u64> grid_stamp(e.grid_stamp);
        const u64 map_then = terrain_stamp.load(std::memory_order_relaxed);
        const u64 grid_then = grid_stamp.load(std::memory_order_relaxed);
        if (map_then > map.stamp() || grid_then > grid.stamp()) return std::nullopt;
        if (map_then != map.stamp()) {
            if (!map.unchanged_since(map_then, e.read.x0, e.read.z0, e.read.x1, e.read.z1)) {
                return std::nullopt;
            }
            terrain_stamp.store(map.stamp(), std::memory_order_relaxed);
        }
        if (grid_then != grid.stamp()) {
            if (!grid.unchanged_since(grid_then, e.read, grids_read(fp))) return std::nullopt;
            grid_stamp.store(grid.stamp(), std::memory_order_relaxed);
        }
        const std::atomic_ref<u64> last_use(e.last_use);
        if (last_use.load(std::memory_order_relaxed) != clock_) {
            last_use.store(clock_, std::memory_order_relaxed);
        }
        if (e.fits) return true;
        if (e.found.empty()) return false;
        take_nearest(unit, e.found, dest);
        return true;
    }
    return std::nullopt;
}

bool prepare_move(const Unit& unit, const map::Terrain& map, const OccupancyGrid& grid,
                  const OccupancyRect& bounds, Vector3& dest, i32 step,
                  const MoveExclusion* exclude, const MoveTests& tests, PrepareMoveCache& cache) {
    const blueprints::Footprint fp = move_footprint(unit, map, dest);
    const bool on_water = unit.layer() == "Water";
    if (exclude || tests.reservations || tests.units || std::isnan(dest.x) || std::isnan(dest.z)) {
        std::vector<Vector3> local;
        return search_prepare_move(unit, map, grid, bounds, fp, on_water, dest, step, exclude,
                                   tests, nullptr, nullptr, local);
    }
    const i32 side = std::max<i32>(std::max(fp.size_x, fp.size_z), 1);
    const i32 norm_step = step <= 0 ? side * 2 : step;
    const PrepareMoveCache::Key key{dest.x, dest.z, fp, on_water, bounds, norm_step};
    const u64 h = hash_key(key);

    cache.ensure_allocated();
    const size_t set_idx = static_cast<size_t>(h) & (cache.num_sets_ - 1);
    const size_t base = set_idx * PrepareMoveCache::kWays;

    constexpr size_t kNone = std::numeric_limits<size_t>::max();
    size_t matched = kNone;
    size_t empty_slot = kNone;
    size_t lru_slot = base;
    u64 lru_use = std::numeric_limits<u64>::max();

    for (size_t w = 0; w < PrepareMoveCache::kWays; ++w) {
        const size_t slot = base + w;
        const u64 sh = cache.hashes_[slot];
        if (sh == h && cache.entries_[slot].key == key) {
            matched = slot;
            break;
        }
        if (sh == 0) {
            if (empty_slot == kNone) empty_slot = slot;
        } else if (cache.entries_[slot].last_use < lru_use) {
            lru_use = cache.entries_[slot].last_use;
            lru_slot = slot;
        }
    }

    if (matched != kNone) {
        PrepareMoveCache::Entry& e = cache.entries_[matched];
        if (e.terrain_stamp <= map.stamp() && e.grid_stamp <= grid.stamp() &&
            map.unchanged_since(e.terrain_stamp, e.read.x0, e.read.z0, e.read.x1, e.read.z1) &&
            grid.unchanged_since(e.grid_stamp, e.read, grids_read(fp))) {
            e.terrain_stamp = map.stamp();
            e.grid_stamp = grid.stamp();
            e.last_use = ++cache.clock_;
            ++cache.hits_;
            if (e.fits) return true;
            if (e.found.empty()) return false;
            take_nearest(unit, e.found, dest);
            return true;
        }
    }

    ++cache.misses_;
    size_t target = matched;
    if (target == kNone) {
        if (empty_slot != kNone) {
            target = empty_slot;
            ++cache.occupied_;
        } else {
            target = lru_slot;
        }
    }

    cache.hashes_[target] = h;
    PrepareMoveCache::Entry& e = cache.entries_[target];
    e.key = key;
    e.terrain_stamp = map.stamp();
    e.grid_stamp = grid.stamp();
    e.last_use = ++cache.clock_;
    e.fits = false;
    e.found.clear();
    return search_prepare_move(unit, map, grid, bounds, fp, on_water, dest, norm_step, exclude,
                               tests, &e.read, &e.fits, e.found);
}

} // namespace osc::sim
