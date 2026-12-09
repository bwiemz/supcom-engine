#pragma once

// Moho's PathTables (roadmap item 4c, faf-re PathTables.cpp): one cluster
// map a footprint class, in spec order, all sharing one cache, each fed
// windows of where its class may stand.

#include "blueprints/footprint.hpp"
#include "core/types.hpp"
#include "sim/occupancy.hpp"
#include "sim/path_clusters.hpp"

#include <bit>
#include <memory>
#include <vector>

namespace osc {
class WorkerPool;
}

namespace osc::map {
class Terrain;
}

namespace osc::sim {

/// Precomputed bit-packed multi-cell terrain passability cache (`map_caps()`).
///
/// Strictly read-only (`const`) during parallel pathfinding/navigation passes:
/// - Main thread calls `sync(terrain)` and `prewarm(fp, terrain)` before parallel dispatch.
/// - Worker threads only call `const` `lookup()` / `find_entry()`, falling back to stateless
///   `map_caps()` on any uncached spec or stale stamp without mutating the cache.
/// - Pure-layer multi-cell footprints (Land, Water, Sub, Water|Sub, Seabed) pack to 1 bit/cell
///   (512 KB at 2048x2048); mixed-layer footprints (Hover, Amphibious) pack to 2 bits/cell.
class TerrainCapsCache {
public:
    struct Key {
        u8 size_x = 1;
        u8 size_z = 1;
        u8 caps = 0;
        u32 max_slope_bits = 0;
        u32 min_water_bits = 0;
        u32 max_water_bits = 0;
        u64 hash = 0;

        static Key from_footprint(const blueprints::Footprint& fp) noexcept {
            Key k;
            k.size_x = fp.size_x;
            k.size_z = fp.size_z;
            k.caps = fp.caps;
            k.max_slope_bits = std::bit_cast<u32>(fp.max_slope);
            k.min_water_bits = std::bit_cast<u32>(fp.min_water_depth);
            k.max_water_bits = std::bit_cast<u32>(fp.max_water_depth);
            u64 h = static_cast<u64>(k.size_x) | (static_cast<u64>(k.size_z) << 8) |
                    (static_cast<u64>(k.caps) << 16) | (static_cast<u64>(k.max_slope_bits) << 24);
            h ^= (static_cast<u64>(k.min_water_bits) << 32) | k.max_water_bits;
            h *= 0x9E3779B97F4A7C15ull;
            k.hash = h ^ (h >> 32);
            return k;
        }

        bool operator==(const Key& o) const noexcept {
            return hash == o.hash && size_x == o.size_x && size_z == o.size_z && caps == o.caps &&
                   max_slope_bits == o.max_slope_bits && min_water_bits == o.min_water_bits &&
                   max_water_bits == o.max_water_bits;
        }
    };

    struct Entry {
        Key key;
        blueprints::Footprint fp;
        u32 width = 0;
        u32 height = 0;
        bool two_bit = false;
        u8 land_only_caps = 0;
        u8 water_only_caps = 0;
        std::vector<u64> bits;

        u8 get(i32 x, i32 z) const noexcept {
            if (x < 0 || z < 0 || static_cast<u32>(x) >= width || static_cast<u32>(z) >= height) {
                return 0;
            }
            const size_t idx =
                static_cast<size_t>(z) * static_cast<size_t>(width) + static_cast<size_t>(x);
            if (!two_bit) {
                return ((bits[idx >> 6] >> (idx & 63u)) & 1ull) != 0 ? key.caps : 0;
            }
            const size_t bit_pos = idx << 1;
            const u64 code = (bits[bit_pos >> 6] >> (bit_pos & 63u)) & 3ull;
            switch (code) {
            case 0: return 0;
            case 1: return land_only_caps;
            case 2: return water_only_caps;
            default: return key.caps;
            }
        }
    };

    static bool cacheable(const blueprints::Footprint& fp) noexcept {
        return fp.size_x >= 1 && fp.size_z >= 1 && std::max(fp.size_x, fp.size_z) > 1 &&
               (fp.caps & blueprints::occupancy::kAir) == 0;
    }

    /// Synchronize existing entries with `terrain` (O(1) when stamp unchanged; patches only
    /// newly flattened rectangles incrementally via Terrain::flattenings() + RectChangeLog).
    void sync(const map::Terrain& terrain, WorkerPool* pool = nullptr);

    /// Ensure a multi-cell footprint's passability grid is cached and up to date.
    /// Must only be called on the main sim thread before parallel work.
    void prewarm(const blueprints::Footprint& fp, const map::Terrain& terrain,
                 WorkerPool* pool = nullptr);

    /// Strictly read-only lookup for an entry matching `fp` when synced to `terrain`.
    /// Returns nullptr if not cacheable, uncached, or terrain stamp changed.
    const Entry* find_entry(const blueprints::Footprint& fp,
                            const map::Terrain& terrain) const noexcept;

    /// Strictly read-only `map_caps()` lookup; falls back to stateless `map_caps()` on miss.
    u8 lookup(const blueprints::Footprint& fp, const map::Terrain& terrain, i32 x0,
              i32 z0) const noexcept;
    /// Strictly read-only `footprint_fits` at world `(wx, wz)` routed through this cache.
    u8 footprint_fits_at(const blueprints::Footprint& fp, const map::Terrain& terrain,
                         const OccupancyGrid& grid, f32 wx, f32 wz) const noexcept;

    u64 terrain_stamp() const noexcept { return terrain_stamp_; }
    size_t entry_count() const noexcept { return entries_.size(); }

private:
    static void fill_rect(Entry& entry, const map::Terrain& terrain, i32 x0, i32 z0, i32 x1, i32 z1,
                          WorkerPool* pool);

    const map::Terrain* terrain_ = nullptr;
    u64 terrain_stamp_ = 0;
    u32 flattenings_resets_ = 0;
    size_t flattenings_count_ = 0;
    u32 width_ = 0;
    u32 height_ = 0;
    std::vector<std::unique_ptr<Entry>> entries_;
};

/// Moho's OccupySourceBinding: one class's occupation windows, from the
/// map and what stands on it (OCCUPY_Filter, cell by cell).
class FootprintOccupation final : public path::OccupationSource {
public:
    FootprintOccupation(const blueprints::Footprint& fp, const map::Terrain& terrain,
                        const OccupancyGrid& grid);
    path::OccupationWindow window(i32 x, i32 z) const override;
    bool thread_safe() const override { return true; }
    void prepare_parallel() const override;

private:
    blueprints::Footprint fp_;
    blueprints::Footprint cell_; ///< the class's tests, on one cell
    const map::Terrain& terrain_;
    const OccupancyGrid& grid_;
};

class PathTables {
public:
    /// For `terrain` and `grid`, which must outlive the tables.
    PathTables(const std::vector<blueprints::NamedFootprint>& classes, const map::Terrain& terrain,
               const OccupancyGrid& grid);
    PathTables(const PathTables&) = delete;
    PathTables& operator=(const PathTables&) = delete;

    size_t size() const { return maps_.size(); }
    /// Class `index`'s map (Moho's ClusterMapForFootprint).
    path::ClusterMap& map(size_t index) { return *maps_[index]; }
    const path::ClusterMap& map(size_t index) const { return *maps_[index]; }
    const path::ClusterCache& cache() const { return cache_; }

    /// Cells `r` changed what stands on them: dirty every class's clusters
    /// over them (Moho's DirtyClusters).
    void dirty(const OccupancyRect& r);
    /// Every class's map's dirty clusters and background cursor, for the
    /// sync checksum.
    void fingerprint(Fnv& f) const;
    /// Rebuild dirty clusters, the maps in class order spending one budget
    /// (Moho's UpdateBackground).
    void update_background(i32 budget);
    /// Same, with an explicit WorkerPool* (nullptr forces single-threaded execution).
    void update_background(i32 budget, WorkerPool* pool);
    /// Every map caught up.
    bool done() const;

    /// Bit-packed multi-cell terrain caps cache synced to this table's terrain.
    const TerrainCapsCache& caps_cache() const { return caps_cache_; }
    TerrainCapsCache& caps_cache() { return caps_cache_; }
    void sync_caps(WorkerPool* pool = nullptr);
    void prewarm_caps(const blueprints::Footprint& fp, WorkerPool* pool = nullptr);
    /// Ensure terrain's 1x1 cell LUT is materialized on the main thread before parallel reads.
    void prepare_parallel_terrain() const;
    const map::Terrain& terrain() const { return *terrain_; }

private:
    const map::Terrain* terrain_ = nullptr;
    TerrainCapsCache caps_cache_;
    path::ClusterCache cache_;
    std::vector<std::unique_ptr<FootprintOccupation>> sources_;
    std::vector<std::unique_ptr<path::ClusterMap>> maps_;
};

} // namespace osc::sim
