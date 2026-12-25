#pragma once

// The occupation grid and footprint fitting (roadmap item 4b): Moho's
// COGrid, and OCCUPY_MobileCheck / OCCUPY_FootprintFits (faf-re COGrid.cpp,
// STIMap.cpp). Which cells of the map structures and props stand on, and
// whether a footprint may stand at a place -- the test the pathfinder asks
// of every cell it considers.

#include "blueprints/footprint.hpp"
#include "core/rect_change_log.hpp"
#include "core/types.hpp"

#include <vector>

namespace osc::map {
class Terrain;
}

namespace osc::sim {

/// A rectangle of map cells, [x0, x1) x [z0, z1).
struct OccupancyRect {
    i32 x0 = 0;
    i32 z0 = 0;
    i32 x1 = 0;
    i32 z1 = 0;

    bool operator==(const OccupancyRect&) const = default;
};

/// Where an army's units may go: the playable area, or the whole map with UseWholeMap.
struct MoveArea {
    OccupancyRect rect;
    bool whole_map = false;

    bool operator==(const MoveArea&) const = default;
    /// Moho's STIMap::IsWithin with no border.
    bool contains(f32 x, f32 z) const;
};

/// Moho's SFootprint::ToCellPos: the cell a footprint centred at (wx, wz)
/// has its corner in, lrint(world - size / 2).
OccupancyRect footprint_rect(const blueprints::Footprint& fp, f32 wx, f32 wz);

/// The caps whose claims the ground grid holds; the water grid holds WATER's.
constexpr u8 kGroundGridCaps =
    blueprints::occupancy::kLand | blueprints::occupancy::kSeabed | blueprints::occupancy::kSub;

/// Moho's COGrid: one bit a map cell for what stands on the ground (LAND,
/// SEABED or SUB caps) and one for what floats (WATER). Off the map counts
/// as occupied.
class OccupancyGrid {
public:
    OccupancyGrid() = default;
    OccupancyGrid(u32 width, u32 height);

    /// The grids a claim with `caps` writes, as fill does: kGroundGrid for
    /// LAND, SEABED or SUB, kWaterGrid for WATER. None for a claim with
    /// neither, such as a tree's, a rock's or a wreck's.
    static constexpr u8 kGroundGrid = 0x01;
    static constexpr u8 kWaterGrid = 0x02;
    static constexpr u8 grids_of(u8 caps) {
        return static_cast<u8>(((caps & kGroundGridCaps) != 0 ? kGroundGrid : 0) |
                               ((caps & blueprints::occupancy::kWater) != 0 ? kWaterGrid : 0));
    }

    u32 width() const { return width_; }
    u32 height() const { return height_; }

    /// Mark the rect occupied in the ground grid (caps with LAND, SEABED or
    /// SUB) and/or the water grid (WATER), as Moho's ExecuteOccupy.
    void fill(u8 caps, const OccupancyRect& r, bool occupied);
    /// Whether any cell of the rect is occupied (or off the map).
    bool ground_any(const OccupancyRect& r) const { return any(ground_, r); }
    bool water_any(const OccupancyRect& r) const { return any(water_, r); }
    bool ground_at(i32 x, i32 z) const { return ground_any({x, z, x + 1, z + 1}); }
    bool water_at(i32 x, i32 z) const { return water_any({x, z, x + 1, z + 1}); }
    /// Moho's mOccupation: places units have claimed to come to rest (an
    /// aircraft's landing place, Unit::ReserveOgridRect), which a move's
    /// destination (PrepareMove) keeps clear of. Off the map, nothing. The
    /// cells of `own`, the asking unit's reservation, count as free (Moho's
    /// Unit::CanReserveOgridRect).
    void reserve(const OccupancyRect& r, bool reserved) { set(reserved_, r, reserved); }
    bool reserved_any(const OccupancyRect& r, const OccupancyRect& own = {}) const;

    /// Changes with every write to the ground or water grid (what footprint_fits reads; the
    /// reservations aside): unique in the process, so a search kept with it (PrepareMoveMemo)
    /// knows when to look again. A copy keeps its source's until either changes.
    u64 stamp() const { return stamp_; }
    /// No write to `grids` (kGroundGrid, kWaterGrid) since stamp() was `since` has touched the
    /// cells of `r`; false when that is too far back to tell.
    bool unchanged_since(u64 since, const OccupancyRect& r, u8 grids) const {
        return since == stamp_ || changes_.unchanged_since(since, r.x0, r.z0, r.x1, r.z1, grids);
    }

private:
    static u64 next_stamp();

    bool any(const std::vector<u64>& cells, const OccupancyRect& r) const;
    void set(std::vector<u64>& cells, const OccupancyRect& r, bool occupied);

    // One bit a cell, each row starting on a fresh word: cell (x, z) is bit x & 63 of word
    // z * words_per_row_ + x / 64 (a sixty-fourth of a byte grid's memory).
    u32 width_ = 0;
    u32 height_ = 0;
    u32 words_per_row_ = 0;
    std::vector<u64> ground_;
    std::vector<u64> water_;
    std::vector<u64> reserved_;
    u64 stamp_ = next_stamp();
    RectChangeLog changes_{stamp_};
};

/// The caps a footprint at cell `x0, z0` has from the map alone: Moho's
/// OCCUPY_MobileCheck (and OccupancyCapsOfFootprintAt for a single cell).
/// None off the map or on blocking terrain; else its own caps less WATER,
/// SUB and SEABED where the water over its highest point is shallower than
/// MinWaterDepth, and less LAND and SEABED where the water over its lowest
/// is deeper than MaxWaterDepth, or the ground under it steps more than
/// MaxSlope between neighbouring points.
u8 map_caps(const blueprints::Footprint& fp, const map::Terrain& terrain, i32 x0, i32 z0);

/// Moho's OCCUPY_MobileCheck from `caps`, map_caps() at the same cell: it finds blocking ground at
/// every corner, a single cell's three other corners too.
u8 mobile_caps(const blueprints::Footprint& fp, const map::Terrain& terrain, i32 x0, i32 z0,
               u8 caps);

/// Moho's OCCUPY_FootprintFits: the caps `fp` has at cell `x0, z0` with
/// what stands there -- `caps` (map_caps when kAnyCaps) less LAND and
/// SEABED on occupied ground (unless it ignores structures) and less WATER
/// on occupied water.
constexpr u8 kAnyCaps = 0xFF;
u8 footprint_fits(const blueprints::Footprint& fp, const map::Terrain& terrain,
                  const OccupancyGrid& grid, i32 x0, i32 z0, u8 caps = kAnyCaps);

/// Moho's Entity::GetStartingLayer with no layer asked for: the layer a
/// unit whose footprint has `caps` is made or warped on at (x, z). An AIR
/// footprint flies, but an experimental's starts on the ground; over dry
/// ground it's Land; in water a sub (not an experimental) dives, a WATER
/// footprint or a FERRYBEACON floats, the rest stands on the seabed.
const char* starting_layer(u8 caps, bool experimental, const map::Terrain& terrain, f32 x, f32 z,
                           bool beacon = false);

/// What one entity occupies: its caps and rects (a footprint, or a
/// blueprint's Physics.OccupyRects).
struct GroundOccupant {
    u8 caps = 0;
    std::vector<OccupancyRect> rects;
};

} // namespace osc::sim
