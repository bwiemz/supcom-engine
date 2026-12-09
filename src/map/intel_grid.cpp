#include "map/intel_grid.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <span>

namespace osc::map {

namespace {

// Cached row half-widths for radii 1..kMaxCachedRadius (covers Vision up to
// 256u and Radar/Omni up to 512u in ~16 KiB, resident in L1 cache).
constexpr i32 kMaxCachedRadius = 128;
// Above 4096, r*r exceeds exact float32 precision; fall back to direct loop.
constexpr i32 kMaxExactSpanRadius = 4096;

/// Invert Moho's exact `leg = (i32)sqrt((f32)(r*r - dx*dx))` column bounds into
/// row half-widths `half[k]` for `k in 1..r` (`k = dz < 0 ? -dz : dz + 1`).
/// Row `gz + dz` spans `[gx - half[k], gx + half[k] + 1)` (empty if `half[k] < 0`).
void compute_row_halves(i32 r, i16* half) {
    const i32 r2 = r * r;
    i32 prev_leg = r;
    for (i32 d = 0; d < r; ++d) {
        const i32 leg = static_cast<i32>(std::sqrt(static_cast<f32>(r2 - d * d)));
        for (i32 k = prev_leg; k > leg; --k) {
            half[k] = static_cast<i16>(d - 1);
        }
        prev_leg = leg;
    }
    for (i32 k = prev_leg; k >= 1; --k) {
        half[k] = static_cast<i16>(r - 1);
    }
}

struct CachedCircleTable {
    std::array<u32, kMaxCachedRadius + 1> offset{};
    std::vector<i16> halves;

    CachedCircleTable() {
        u32 total = 0;
        for (i32 r = 1; r <= kMaxCachedRadius; ++r) {
            offset[static_cast<size_t>(r)] = total;
            total += static_cast<u32>(r) + 1;
        }
        halves.assign(total, -1);
        for (i32 r = 1; r <= kMaxCachedRadius; ++r) {
            compute_row_halves(r, halves.data() + offset[static_cast<size_t>(r)]);
        }
    }

    std::span<const i16> halves_for(i32 r) const {
        return {halves.data() + offset[static_cast<size_t>(r)], static_cast<size_t>(r) + 1};
    }
};

const CachedCircleTable& circle_table() {
    static const CachedCircleTable table;
    return table;
}

inline void add_span(i8* row, i32 x0, i32 x1, u8 udelta) {
    for (i32 cx = x0; cx < x1; ++cx) {
        row[cx] = static_cast<i8>(static_cast<u8>(row[cx]) + udelta);
    }
}

inline i32 row_half_for(std::span<const i16> halves, i32 r, i32 dz) {
    if (dz < -r || dz >= r) return -1;
    const i32 k = dz < 0 ? -dz : dz + 1;
    return halves[static_cast<size_t>(k)];
}

void raster_direct_column_major(std::vector<i8>& cells, u32 width_u, u32 height_u, i32 gx, i32 gz,
                                i32 r, i8 delta) {
    const auto width = static_cast<i32>(width_u);
    const auto height = static_cast<i32>(height_u);
    const i32 x_begin = std::clamp(gx - r, 0, width);
    const i32 x_end = std::clamp(gx + r, 0, width);
    const i32 r2 = r * r;
    const u8 udelta = static_cast<u8>(delta);
    for (i32 cx = x_begin; cx < x_end; ++cx) {
        const i32 dx = gx - cx;
        const auto leg = static_cast<i32>(std::sqrt(static_cast<f32>(r2 - dx * dx)));
        const i32 z_begin = std::clamp(gz - leg, 0, height);
        const i32 z_end = std::clamp(gz + leg, 0, height);
        for (i32 cz = z_begin; cz < z_end; ++cz) {
            i8& cell = cells[static_cast<size_t>(cz) * width_u + static_cast<size_t>(cx)];
            cell = static_cast<i8>(static_cast<u8>(cell) + udelta);
        }
    }
}

} // namespace

IntelGrid::IntelGrid(u32 map_width, u32 map_height, u32 cell_size)
    : cell_(std::max<u32>(cell_size, 1)), width_(map_width / cell_), height_(map_height / cell_),
      cells_(static_cast<size_t>(width_) * height_, 0) {}

i32 IntelGrid::cell_x(f32 x) const {
    return static_cast<i32>(std::floor(x * (1.0f / static_cast<f32>(cell_))));
}

i32 IntelGrid::cell_z(f32 z) const {
    return static_cast<i32>(std::floor(z * (1.0f / static_cast<f32>(cell_))));
}

bool IntelGrid::visible_cell(i32 gx, i32 gz) const {
    if (active_sources_ == 0 || gx < 0 || gz < 0 || static_cast<u32>(gx) >= width_ ||
        static_cast<u32>(gz) >= height_)
        return false;
    return count(static_cast<u32>(gx), static_cast<u32>(gz)) != 0;
}

bool IntelGrid::any_in(f32 x0, f32 z0, f32 x1, f32 z1) const {
    if (active_sources_ == 0 || cells_.empty()) return false;
    const auto g = static_cast<f32>(cell_);
    // The rect in whole units (floored least corner, ceiled greatest), then
    // in cells (FloorDivToGridCell, CeilDivToGridCell).
    const auto lo = [&](f32 w) { return static_cast<i64>(std::floor(std::floor(w) / g)); };
    const auto hi = [&](f32 w) { return static_cast<i64>(std::ceil(std::ceil(w) / g)); };
    const i64 gx0 = std::max<i64>(0, lo(x0));
    const i64 gz0 = std::max<i64>(0, lo(z0));
    const i64 gx1 = std::min<i64>(width_, hi(x1));
    const i64 gz1 = std::min<i64>(height_, hi(z1));
    for (i64 z = gz0; z < gz1; ++z)
        for (i64 x = gx0; x < gx1; ++x)
            // Strictly above 0 here, where a point asks for "not 0"
            // (Moho's own asymmetry).
            if (count(static_cast<u32>(x), static_cast<u32>(z)) > 0) return true;
    return false;
}

void IntelGrid::raster_cells(i32 gx, i32 gz, u32 radius_cells, i8 delta) {
    if (cells_.empty() || radius_cells == 0 || delta == 0) return;
    const auto r = static_cast<i32>(radius_cells);
    if (r > kMaxExactSpanRadius) {
        raster_direct_column_major(cells_, width_, height_, gx, gz, r, delta);
        return;
    }

    std::vector<i16> dyn_halves;
    std::span<const i16> halves;
    if (r <= kMaxCachedRadius) {
        halves = circle_table().halves_for(r);
    } else {
        dyn_halves.assign(static_cast<size_t>(r) + 1, -1);
        compute_row_halves(r, dyn_halves.data());
        halves = dyn_halves;
    }

    const auto width = static_cast<i64>(width_);
    const auto height = static_cast<i64>(height_);
    const i32 z_begin = static_cast<i32>(std::clamp<i64>(static_cast<i64>(gz) - r, 0, height));
    const i32 z_end = static_cast<i32>(std::clamp<i64>(static_cast<i64>(gz) + r, 0, height));
    if (z_begin >= z_end) return;

    const u8 udelta = static_cast<u8>(delta);
    for (i32 cz = z_begin; cz < z_end; ++cz) {
        const i32 h = row_half_for(halves, r, cz - gz);
        if (h < 0) continue;
        const i32 x0 = static_cast<i32>(std::clamp<i64>(static_cast<i64>(gx) - h, 0, width));
        const i32 x1 = static_cast<i32>(std::clamp<i64>(static_cast<i64>(gx) + h + 1, 0, width));
        if (x0 < x1) {
            add_span(cells_.data() + static_cast<size_t>(cz) * width_, x0, x1, udelta);
        }
    }
}

void IntelGrid::move_circle(i32 old_gx, i32 old_gz, i32 new_gx, i32 new_gz, u32 radius_cells) {
    if (cells_.empty() || radius_cells == 0) return;
    if (old_gx == new_gx && old_gz == new_gz) return;
    const auto r = static_cast<i32>(radius_cells);
    if (r > kMaxExactSpanRadius) {
        raster_direct_column_major(cells_, width_, height_, old_gx, old_gz, r, -1);
        raster_direct_column_major(cells_, width_, height_, new_gx, new_gz, r, 1);
        return;
    }

    // Disjoint bounding boxes: no overlap to skip.
    const i64 dist_x = std::abs(static_cast<i64>(new_gx) - static_cast<i64>(old_gx));
    const i64 dist_z = std::abs(static_cast<i64>(new_gz) - static_cast<i64>(old_gz));
    if (dist_x >= 2 * static_cast<i64>(r) || dist_z >= 2 * static_cast<i64>(r)) {
        raster_cells(old_gx, old_gz, radius_cells, -1);
        raster_cells(new_gx, new_gz, radius_cells, 1);
        return;
    }

    std::vector<i16> dyn_halves;
    std::span<const i16> halves;
    if (r <= kMaxCachedRadius) {
        halves = circle_table().halves_for(r);
    } else {
        dyn_halves.assign(static_cast<size_t>(r) + 1, -1);
        compute_row_halves(r, dyn_halves.data());
        halves = dyn_halves;
    }

    const auto width = static_cast<i64>(width_);
    const auto height = static_cast<i64>(height_);
    const i32 z_begin = static_cast<i32>(
        std::clamp<i64>(static_cast<i64>(std::min(old_gz, new_gz)) - r, 0, height));
    const i32 z_end = static_cast<i32>(
        std::clamp<i64>(static_cast<i64>(std::max(old_gz, new_gz)) + r, 0, height));
    constexpr u8 kSub = static_cast<u8>(i8{-1});
    constexpr u8 kAdd = static_cast<u8>(i8{1});

    for (i32 cz = z_begin; cz < z_end; ++cz) {
        const i32 oh = row_half_for(halves, r, cz - old_gz);
        const i32 nh = row_half_for(halves, r, cz - new_gz);
        const i32 ox0 =
            oh >= 0 ? static_cast<i32>(std::clamp<i64>(static_cast<i64>(old_gx) - oh, 0, width))
                    : 0;
        const i32 ox1 =
            oh >= 0 ? static_cast<i32>(std::clamp<i64>(static_cast<i64>(old_gx) + oh + 1, 0, width))
                    : 0;
        const i32 nx0 =
            nh >= 0 ? static_cast<i32>(std::clamp<i64>(static_cast<i64>(new_gx) - nh, 0, width))
                    : 0;
        const i32 nx1 =
            nh >= 0 ? static_cast<i32>(std::clamp<i64>(static_cast<i64>(new_gx) + nh + 1, 0, width))
                    : 0;
        const bool has_old = ox0 < ox1;
        const bool has_new = nx0 < nx1;
        if (!has_old && !has_new) continue;

        i8* row = cells_.data() + static_cast<size_t>(cz) * width_;
        if (!has_old) {
            add_span(row, nx0, nx1, kAdd);
            continue;
        }
        if (!has_new) {
            add_span(row, ox0, ox1, kSub);
            continue;
        }
        // Overlap [ov0, ov1) receives (-1 + 1) == 0 mod 256; update only the
        // non-overlapping crescent portions on either side.
        const i32 ov0 = std::max(ox0, nx0);
        const i32 ov1 = std::min(ox1, nx1);
        if (ov0 >= ov1) {
            add_span(row, ox0, ox1, kSub);
            add_span(row, nx0, nx1, kAdd);
        } else {
            if (ox0 < ov0) add_span(row, ox0, ov0, kSub);
            if (ov1 < ox1) add_span(row, ov1, ox1, kSub);
            if (nx0 < ov0) add_span(row, nx0, ov0, kAdd);
            if (ov1 < nx1) add_span(row, ov1, nx1, kAdd);
        }
    }
}

IntelGrids::IntelGrids(u32 map_width, u32 map_height, u32 armies, bool fog_of_war)
    : map_width_(map_width), map_height_(map_height), fog_(fog_of_war), grids_(armies) {
    for (auto& army : grids_) {
        for (size_t i = 0; i < kIntelLayers; ++i) {
            const auto layer = static_cast<IntelLayer>(i);
            if (!fog_of_war && (layer == IntelLayer::Vision || layer == IntelLayer::Water))
                continue;
            army[i] = IntelGrid(map_width, map_height, intel_cell_size(layer));
        }
    }
}

} // namespace osc::map
