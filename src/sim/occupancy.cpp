#include "sim/occupancy.hpp"

#include "map/terrain.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>

namespace osc::sim {

namespace oc = blueprints::occupancy;

namespace {

constexpr u8 kLandSeabed = oc::kLand | oc::kSeabed;
constexpr u8 kWaterSubSeabed = oc::kWater | oc::kSub | oc::kSeabed;
constexpr f32 kNoWater = -10000.0f; // Moho's water elevation on a dry map

} // namespace

OccupancyRect footprint_rect(const blueprints::Footprint& fp, f32 wx, f32 wz) {
    const auto x0 = static_cast<i32>(std::lrint(wx - static_cast<f32>(fp.size_x) * 0.5f));
    const auto z0 = static_cast<i32>(std::lrint(wz - static_cast<f32>(fp.size_z) * 0.5f));
    return {x0, z0, x0 + fp.size_x, z0 + fp.size_z};
}

namespace {

/// The bits of word `word` (cells 64 * word .. 64 * word + 63 of a row) that lie in [lo, hi).
/// Every shift stays below 64.
constexpr u64 row_word_mask(i32 lo, i32 hi, i32 word) {
    const i32 base = word * 64;
    const i32 a = std::clamp(lo - base, 0, 64);
    const i32 b = std::clamp(hi - base, 0, 64);
    if (a >= b) return 0;
    const u64 below_b = b == 64 ? ~0ull : (1ull << static_cast<u32>(b)) - 1ull;
    return below_b & (~0ull << static_cast<u32>(a));
}

} // namespace

OccupancyGrid::OccupancyGrid(u32 width, u32 height)
    : width_(width), height_(height), words_per_row_((width + 63u) / 64u),
      ground_(static_cast<size_t>(words_per_row_) * height, 0),
      water_(static_cast<size_t>(words_per_row_) * height, 0),
      reserved_(static_cast<size_t>(words_per_row_) * height, 0) {}

bool OccupancyGrid::reserved_any(const OccupancyRect& r, const OccupancyRect& own) const {
    // Moho's IsRectOccupied reads the bits within the map only.
    const i32 x0 = std::max(r.x0, 0);
    const i32 z0 = std::max(r.z0, 0);
    const i32 x1 = std::min(r.x1, static_cast<i32>(width_));
    const i32 z1 = std::min(r.z1, static_cast<i32>(height_));
    if (x0 >= x1) return false;
    const i32 w0 = x0 >> 6;
    const i32 w1 = (x1 - 1) >> 6;
    for (i32 z = z0; z < z1; ++z) {
        const bool own_row = z >= own.z0 && z < own.z1;
        const u64* row = reserved_.data() + static_cast<size_t>(z) * words_per_row_;
        for (i32 w = w0; w <= w1; ++w) {
            u64 mask = row_word_mask(x0, x1, w);
            if (own_row) mask &= ~row_word_mask(own.x0, own.x1, w);
            if ((row[w] & mask) != 0) return true;
        }
    }
    return false;
}

bool OccupancyGrid::any(const std::vector<u64>& cells, const OccupancyRect& r) const {
    if (r.x0 < 0 || r.z0 < 0 || r.x1 > static_cast<i32>(width_) || r.z1 > static_cast<i32>(height_))
        return true;
    if (r.x0 >= r.x1) return false;
    const i32 w0 = r.x0 >> 6;
    const i32 w1 = (r.x1 - 1) >> 6;
    for (i32 z = r.z0; z < r.z1; ++z) {
        const u64* row = cells.data() + static_cast<size_t>(z) * words_per_row_;
        for (i32 w = w0; w <= w1; ++w)
            if ((row[w] & row_word_mask(r.x0, r.x1, w)) != 0) return true;
    }
    return false;
}

u64 OccupancyGrid::next_stamp() {
    static std::atomic<u64> next{0};
    return ++next;
}

void OccupancyGrid::set(std::vector<u64>& cells, const OccupancyRect& r, bool occupied) {
    const i32 x0 = std::max(r.x0, 0);
    const i32 z0 = std::max(r.z0, 0);
    const i32 x1 = std::min(r.x1, static_cast<i32>(width_));
    const i32 z1 = std::min(r.z1, static_cast<i32>(height_));
    if (x0 >= x1) return;
    const i32 w0 = x0 >> 6;
    const i32 w1 = (x1 - 1) >> 6;
    for (i32 z = z0; z < z1; ++z) {
        u64* row = cells.data() + static_cast<size_t>(z) * words_per_row_;
        for (i32 w = w0; w <= w1; ++w) {
            const u64 mask = row_word_mask(x0, x1, w);
            row[w] = occupied ? (row[w] | mask) : (row[w] & ~mask);
        }
    }
}

void OccupancyGrid::fill(u8 caps, const OccupancyRect& r, bool occupied) {
    const u8 grids = grids_of(caps);
    if ((grids & (kGroundGrid | kWaterGrid)) == 0) return;
    stamp_ = next_stamp();
    changes_.record(stamp_, r.x0, r.z0, r.x1, r.z1, grids);
    if ((grids & kGroundGrid) != 0) set(ground_, r, occupied);
    if ((grids & kWaterGrid) != 0) set(water_, r, occupied);
}

bool MoveArea::contains(f32 x, f32 z) const {
    const auto x0 = static_cast<f32>(rect.x0);
    const auto z0 = static_cast<f32>(rect.z0);
    const auto x1 = static_cast<f32>(rect.x1);
    const auto z1 = static_cast<f32>(rect.z1);
    if (x0 > x || z0 > z) {
        return false;
    }
    // The map's far edges are outside it, a playable area's are inside.
    return whole_map ? !(x >= x1 || z >= z1) : !(x > x1 || z > z1);
}

u8 map_caps(const blueprints::Footprint& fp, const map::Terrain& terrain, i32 x0, i32 z0) {
    const map::Heightmap& hm = terrain.heightmap();
    const auto width = static_cast<i32>(hm.grid_width()); // vertices
    const auto depth = static_cast<i32>(hm.grid_height());
    const bool single = std::max(fp.size_x, fp.size_z) == 1;
    // A single cell is the cell's four corners (OccupancyCapsOfFootprintAt);
    // a larger footprint all the points from its corner to its far corner.
    const i32 x1 = x0 + (single ? 1 : fp.size_x);
    const i32 z1 = z0 + (single ? 1 : fp.size_z);
    if (x0 < 0 || z0 < 0 || x1 > width - 1 || z1 > depth - 1) return 0;

    const f32 water = terrain.has_water() ? terrain.water_elevation() : kNoWater;
    if (single) {
        if (terrain.has_pow2_scale()) {
            map::Terrain::CellCaps c;
            terrain.cell_caps_row(x0, x0 + 1, z0, &c);
            if (c.blocking != 0) return 0;
            const f32 scale = hm.scale();
            const f32 lowest = static_cast<f32>(c.min_raw) * scale;
            const f32 highest = static_cast<f32>(c.max_raw) * scale;
            u8 caps = fp.caps;
            if (fp.min_water_depth > water - highest) caps &= static_cast<u8>(~kWaterSubSeabed);
            if (water - lowest > fp.max_water_depth) caps &= static_cast<u8>(~kLandSeabed);
            if ((caps & kLandSeabed) != 0 && fp.max_slope != 0.0f) {
                const f32 step = static_cast<f32>(c.max_diff_raw) * scale;
                if (step > fp.max_slope) caps &= static_cast<u8>(~kLandSeabed);
            }
            return caps;
        }
        map::Terrain::CellCapsF32 c;
        terrain.cell_caps_row(x0, x0 + 1, z0, &c);
        if (c.blocking != 0) return 0;
        u8 caps = fp.caps;
        if (fp.min_water_depth > water - c.highest) caps &= static_cast<u8>(~kWaterSubSeabed);
        if (water - c.lowest > fp.max_water_depth) caps &= static_cast<u8>(~kLandSeabed);
        if ((caps & kLandSeabed) != 0 && fp.max_slope != 0.0f && c.max_step > fp.max_slope) {
            caps &= static_cast<u8>(~kLandSeabed);
        }
        return caps;
    }

    // Multi-cell footprint: fuse blocking check, min/max height, and horizontal/vertical edge
    // steps into a single row-major pass so each heightmap vertex is read once instead of 5x.
    const bool track_slope = (fp.caps & kLandSeabed) != 0 && fp.max_slope != 0.0f;
    const auto span_x = static_cast<size_t>(static_cast<i64>(x1) - static_cast<i64>(x0) + 1);
    constexpr size_t kStackCols = 32;
    std::array<f32, kStackCols> stack_prev{};
    std::vector<f32> heap_prev;
    f32* prev_row = nullptr;
    if (track_slope) {
        if (span_x <= kStackCols) {
            prev_row = stack_prev.data();
        } else {
            heap_prev.resize(span_x);
            prev_row = heap_prev.data();
        }
    }

    f32 lowest = hm.get_height_at_grid(static_cast<u32>(x0), static_cast<u32>(z0));
    f32 highest = lowest;
    f32 step = 0.0f;
    for (i32 z = z0; z <= z1; ++z) {
        f32 prev_x = 0.0f;
        for (i32 x = x0; x <= x1; ++x) {
            if (terrain.is_blocking_cell(x, z)) return 0;
            const f32 h = hm.get_height_at_grid(static_cast<u32>(x), static_cast<u32>(z));
            lowest = std::min(lowest, h);
            highest = std::max(highest, h);
            if (track_slope) {
                const auto col = static_cast<size_t>(x - x0);
                if (x > x0) step = std::max(step, std::fabs(h - prev_x));
                if (z > z0) step = std::max(step, std::fabs(h - prev_row[col]));
                prev_row[col] = h;
                prev_x = h;
            }
        }
    }
    u8 caps = fp.caps;
    if (fp.min_water_depth > water - highest) caps &= static_cast<u8>(~kWaterSubSeabed);
    if (water - lowest > fp.max_water_depth) caps &= static_cast<u8>(~kLandSeabed);
    if (track_slope && (caps & kLandSeabed) != 0 && step > fp.max_slope) {
        caps &= static_cast<u8>(~kLandSeabed);
    }
    return caps;
}

u8 mobile_caps(const blueprints::Footprint& fp, const map::Terrain& terrain, i32 x0, i32 z0,
               u8 caps) {
    if (caps != 0 && std::max(fp.size_x, fp.size_z) == 1 &&
        (terrain.is_blocking_cell(x0 + 1, z0) || terrain.is_blocking_cell(x0, z0 + 1) ||
         terrain.is_blocking_cell(x0 + 1, z0 + 1))) {
        return 0;
    }
    return caps;
}

u8 footprint_fits(const blueprints::Footprint& fp, const map::Terrain& terrain,
                  const OccupancyGrid& grid, i32 x0, i32 z0, u8 caps) {
    if (caps == kAnyCaps) caps = map_caps(fp, terrain, x0, z0);
    // A single cell asks its own cell; a larger footprint its rect.
    const bool single = std::max(fp.size_x, fp.size_z) == 1;
    const OccupancyRect r = single ? OccupancyRect{x0, z0, x0 + 1, z0 + 1}
                                   : OccupancyRect{x0, z0, x0 + fp.size_x, z0 + fp.size_z};
    if ((fp.flags & blueprints::kFootprintIgnoreStructures) == 0 && (caps & kLandSeabed) != 0 &&
        grid.ground_any(r))
        caps &= static_cast<u8>(~kLandSeabed);
    if ((caps & oc::kWater) != 0 && grid.water_any(r)) caps &= static_cast<u8>(~oc::kWater);
    return caps;
}

const char* starting_layer(u8 caps, bool experimental, const map::Terrain& terrain, f32 x, f32 z,
                           bool beacon) {
    if ((caps & oc::kAir) != 0) {
        return experimental ? "Land" : "Air";
    }
    if (!terrain.has_water() || terrain.water_elevation() <= terrain.get_terrain_height(x, z)) {
        return "Land";
    }
    if ((caps & oc::kSub) != 0 && !experimental) {
        return "Sub";
    }
    if ((caps & oc::kWater) != 0 || beacon) {
        return "Water";
    }
    return "Seabed";
}

} // namespace osc::sim
