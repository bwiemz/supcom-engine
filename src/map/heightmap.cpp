#include "map/heightmap.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <limits>

namespace osc::map {

Heightmap::Heightmap(u32 map_width, u32 map_height, f32 scale,
                     std::vector<u16> raw_data)
    : grid_width_(map_width + 1),
      grid_height_(map_height + 1),
      scale_(scale),
      data_(std::move(raw_data)) {
    assert(map_width >= 1 && map_height >= 1);
    assert(data_.size() == static_cast<size_t>(grid_width_) * grid_height_);
    if (!data_.empty()) {
        const auto [low, high] = std::minmax_element(data_.begin(), data_.end());
        min_height_ = static_cast<f32>(*low) * scale_;
        max_height_ = static_cast<f32>(*high) * scale_;
    }
    const u32 largest = std::max(map_width, map_height);
    u32 count = 0;
    for (u32 v = largest > 1 ? largest - 1 : 0; v != 0; v >>= 1) {
        ++count;
    }
    if (data_.empty()) {
        count = 0;
    }
    tiers_.resize(count);
    for (u32 t = 0; t < count; ++t) {
        tiers_[t].width = std::max(map_width >> (t + 1), 1u);
        tiers_[t].height = std::max(map_height >> (t + 1), 1u);
        tiers_[t].max.assign(static_cast<size_t>(tiers_[t].width) * tiers_[t].height, 0);
    }
    update_tiers(0, 0, static_cast<i32>(grid_width_), static_cast<i32>(grid_height_));
    recompute_digest();
}

u64 Heightmap::point_hash(size_t index, u16 raw) {
    // splitmix64's finaliser over the point and its height
    u64 z = (static_cast<u64>(index) << 16 | raw) + 0x9e3779b97f4a7c15ull;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

void Heightmap::recompute_digest() {
    digest_ = 0;
    for (size_t i = 0; i < data_.size(); ++i) digest_ += point_hash(i, data_[i]);
}

void Heightmap::update_tiers(i32 x0, i32 z0, i32 x1, i32 z1) {
    i32 lx = std::max(x0 - 1, 0) >> 1;
    i32 lz = std::max(z0 - 1, 0) >> 1;
    i32 hx = (x1 + 1) >> 1;
    i32 hz = (z1 + 1) >> 1;
    for (size_t t = 0; t < tiers_.size(); ++t) {
        Tier& tier = tiers_[t];
        const Tier* below = t > 0 ? &tiers_[t - 1] : nullptr;
        for (u32 z = static_cast<u32>(lz); z < std::min(static_cast<u32>(hz), tier.height); ++z) {
            for (u32 x = static_cast<u32>(lx); x < std::min(static_cast<u32>(hx), tier.width);
                 ++x) {
                u16 top = 0;
                if (below) {
                    for (u32 sz = 2 * z; sz < std::min(2 * z + 2, below->height); ++sz) {
                        for (u32 sx = 2 * x; sx < std::min(2 * x + 2, below->width); ++sx) {
                            top = std::max(top, below->max[sz * below->width + sx]);
                        }
                    }
                } else {
                    for (u32 sz = 2 * z; sz < std::min(2 * z + 3, grid_height_); ++sz) {
                        for (u32 sx = 2 * x; sx < std::min(2 * x + 3, grid_width_); ++sx) {
                            top = std::max(top, data_[sz * grid_width_ + sx]);
                        }
                    }
                }
                tier.max[z * tier.width + x] = top;
            }
        }
        lx >>= 1;
        lz >>= 1;
        hx = (hx + 1) >> 1;
        hz = (hz + 1) >> 1;
    }
}

f32 Heightmap::look_ahead_max(f32 x, f32 z, f32 look_ahead) const {
    if (look_ahead < 1.0f || tiers_.empty()) {
        return get_height(x, z);
    }
    const auto bits = [](i32 v) {
        u32 n = 0;
        for (u32 u = static_cast<u32>(std::max(v, 0)); u != 0; u >>= 1) {
            ++n;
        }
        return static_cast<i32>(n);
    };
    const i32 map_tier = bits(static_cast<i32>(std::min(map_width(), map_height())) - 1);
    const i32 wanted = bits(static_cast<i32>(std::nearbyint(look_ahead * 0.5f)));
    const i32 tier = std::clamp(std::min(map_tier, wanted), 1, static_cast<i32>(tiers_.size()));
    const Tier& cells = tiers_[static_cast<size_t>(tier - 1)];
    const i32 cx = std::clamp(static_cast<i32>(std::nearbyint(x)) >> tier, 0,
                              static_cast<i32>(cells.width) - 1);
    const i32 cz = std::clamp(static_cast<i32>(std::nearbyint(z)) >> tier, 0,
                              static_cast<i32>(cells.height) - 1);
    return static_cast<f32>(
               cells.max[static_cast<size_t>(cz) * cells.width + static_cast<size_t>(cx)]) *
           scale_;
}

void Heightmap::set_rect(i32 x0, i32 z0, i32 x1, i32 z1, f32 elevation) {
    x0 = std::max(x0, 0);
    z0 = std::max(z0, 0);
    x1 = std::min(x1, static_cast<i32>(grid_width_));
    z1 = std::min(z1, static_cast<i32>(grid_height_));
    if (x0 >= x1 || z0 >= z1) {
        return;
    }
    if (original_.empty()) {
        original_ = data_;
    }
    const f32 raw = std::clamp(elevation / scale_, 0.0f, 65535.0f);
    const auto value = static_cast<u16>(raw);
    for (i32 z = z0; z < z1; ++z) {
        const size_t row = static_cast<size_t>(z) * grid_width_;
        for (i32 x = x0; x < x1; ++x) set_point(row + static_cast<size_t>(x), value);
    }
    max_height_ = std::max(max_height_, static_cast<f32>(value) * scale_);
    min_height_ = std::min(min_height_, static_cast<f32>(value) * scale_);
    update_tiers(x0, z0, x1, z1);
}

void Heightmap::copy_rect(const Heightmap& from, i32 x0, i32 z0, i32 x1, i32 z1) {
    if (from.grid_width_ != grid_width_ || from.grid_height_ != grid_height_) {
        return;
    }
    x0 = std::max(x0, 0);
    z0 = std::max(z0, 0);
    x1 = std::min(x1, static_cast<i32>(grid_width_));
    z1 = std::min(z1, static_cast<i32>(grid_height_));
    if (x0 >= x1) {
        return;
    }
    for (i32 z = z0; z < z1; ++z) {
        const size_t row = static_cast<size_t>(z) * grid_width_;
        for (i32 x = x0; x < x1; ++x) {
            const size_t i = row + static_cast<size_t>(x);
            set_point(i, from.data_[i]);
        }
    }
    max_height_ = std::max(max_height_, from.max_height_);
    min_height_ = std::min(min_height_, from.min_height_);
    update_tiers(x0, z0, x1, z1);
}

void Heightmap::reset() {
    if (original_.empty()) {
        return;
    }
    data_ = std::move(original_);
    original_.clear();
    const auto [low, high] = std::minmax_element(data_.begin(), data_.end());
    min_height_ = static_cast<f32>(*low) * scale_;
    max_height_ = static_cast<f32>(*high) * scale_;
    update_tiers(0, 0, static_cast<i32>(grid_width_), static_cast<i32>(grid_height_));
    recompute_digest();
}

f32 Heightmap::get_height(f32 x, f32 z) const {
    // Moho's CHeightField::GetElevation (0x0044FB90): the cell by floor, each corner's
    // index clamped to the grid on its own, then BilinearHeight's order, along z first:
    // a = h00 + (h01 - h00) fz, b = h10 + (h11 - h10) fz, a + (b - a) fx. Off the grid
    // both corners clamp to one, so it reads the edge.
    const auto clamp_index = [](i32 i, i32 hi) { return std::clamp(i, 0, hi); };
    const f32 flx = std::floor(x);
    const f32 flz = std::floor(z);
    const i32 ix = static_cast<i32>(flx);
    const i32 iz = static_cast<i32>(flz);
    const f32 fx = x - flx;
    const f32 fz = z - flz;
    const i32 w = static_cast<i32>(grid_width_) - 1;
    const i32 h = static_cast<i32>(grid_height_) - 1;
    const auto x0 = static_cast<u32>(clamp_index(ix, w));
    const auto x1 = static_cast<u32>(clamp_index(ix + 1, w));
    const auto z0 = static_cast<u32>(clamp_index(iz, h));
    const auto z1 = static_cast<u32>(clamp_index(iz + 1, h));
    const f32 h00 = get_height_at_grid(x0, z0);
    const f32 h01 = get_height_at_grid(x0, z1);
    const f32 h10 = get_height_at_grid(x1, z0);
    const f32 h11 = get_height_at_grid(x1, z1);
    const f32 a = h00 + (h01 - h00) * fz;
    const f32 b = (h11 - h10) * fz + h10;
    return a + (b - a) * fx;
}

namespace {

struct Point {
    f32 x, y, z;
};

Point along(const Point& p, const Point& d, f32 t) {
    return {p.x + d.x * t, p.y + d.y * t, p.z + d.z * t};
}

f32 dot(const Point& a, const Point& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

} // namespace

std::optional<f32> Heightmap::intersect(f32 px, f32 py, f32 pz, f32 dx, f32 dy, f32 dz, f32 start,
                                        f32 end) const {
    for (const f32 v : {px, py, pz, dx, dy, dz, start, end})
        if (!std::isfinite(v)) return std::nullopt;
    const Point pos{px, py, pz};
    const Point dir{dx, dy, dz};

    // Clip the line to the grid, and to below its highest point
    // (CHeightField::ClipSegmentToWorld).
    const auto clip = [&](f32 p, f32 d, f32 hi) {
        if (d == 0.0f) return p >= 0.0f && p <= hi;
        const f32 t0 = (-1.0f / d) * p;
        const f32 t1 = (hi - p) / d;
        const f32 near_t = t1 <= t0 ? t1 : t0;
        const f32 far_t = t1 <= t0 ? t0 : t1;
        if (near_t > start) start = near_t;
        if (far_t <= end) end = far_t;
        return true;
    };
    if (!clip(px, dx, static_cast<f32>(grid_width_ - 1)) ||
        !clip(pz, dz, static_cast<f32>(grid_height_ - 1)))
        return std::nullopt;
    if (dy != 0.0f) {
        const f32 t = (max_height_ - py) / dy;
        if (dy >= 0.0f) {
            if (t <= end) end = t;
        } else if (t > start) {
            start = t;
        }
    }
    if (end < start) return std::nullopt;

    if (dx == 0.0f && dz == 0.0f) {
        const f32 t = (get_height(px, pz) - py) / dy;
        if (t >= start && end >= t) return t;
        return std::nullopt;
    }

    // One of a cell's two triangles against the stretch p1-p2 of the line
    // (DoIntersectionLL/UR). `from` is where the line entered the cell.
    const auto triangle = [&](bool upper, i32 x, i32 z, const Point& p1, const Point& p2,
                              f32 from) -> std::optional<f32> {
        const auto ux = static_cast<u32>(x);
        const auto uz = static_cast<u32>(z);
        const f32 y00 = get_height_at_grid(ux, uz);
        const f32 y11 = get_height_at_grid(ux + 1, uz + 1);
        Point normal{};
        if (upper) { // (x, z), (x+1, z), (x+1, z+1)
            const f32 y10 = get_height_at_grid(ux + 1, uz);
            normal = {y00 - y10, 1.0f, y10 - y11};
        } else { // (x, z), (x, z+1), (x+1, z+1)
            const f32 y01 = get_height_at_grid(ux, uz + 1);
            normal = {y01 - y11, 1.0f, y00 - y01};
        }
        const f32 inv_len = 1.0f / std::sqrt(dot(normal, normal));
        normal = {normal.x * inv_len, normal.y * inv_len, normal.z * inv_len};
        const f32 plane = dot(normal, Point{static_cast<f32>(x), y00, static_cast<f32>(z)});
        if (dot(p1, normal) - plane < 0.0f) return from;
        if (dot(p2, normal) - plane >= 0.0f) return std::nullopt;
        return -((dot(pos, normal) - plane) / dot(dir, normal));
    };

    // The cell's stretch t0..t1: the triangles it crosses, in order
    // (DoIntersection's inner step).
    const auto cell = [&](i32 x, i32 z, f32 t0, f32 t1) -> std::optional<f32> {
        const Point p_start = along(pos, dir, t0);
        const Point p_end = along(pos, dir, t1);
        const auto diag = static_cast<f32>(x - z);
        const f32 start_diag = p_start.x - p_start.z;
        const f32 end_diag = p_end.x - p_end.z;
        const auto split = [&] {
            return along(pos, dir, (diag - (pos.x - pos.z)) / (dir.x - dir.z));
        };
        if (diag <= start_diag) {
            if (end_diag < diag) {
                const Point s = split();
                if (auto hit = triangle(true, x, z, p_start, s, t0)) return hit;
                return triangle(false, x, z, s, p_end, t0);
            }
            return triangle(true, x, z, p_start, p_end, t0);
        }
        if (diag <= end_diag) {
            const Point s = split();
            if (auto hit = triangle(false, x, z, p_start, s, t0)) return hit;
            return triangle(true, x, z, s, p_end, t0);
        }
        return triangle(false, x, z, p_start, p_end, t0);
    };

    // Walk the cells the line crosses in order, skipping coarse max-height
    // pyramid blocks (tiers_) that lie wholly below the line and rejecting
    // leaf cells below the line before triangle plane tests. Every skipped
    // block lands on the exact (x, z, t) the 1x1 DDA would reach.
    const Point first = along(pos, dir, start);
    auto x = static_cast<i32>(std::floor(first.x));
    auto z = static_cast<i32>(std::floor(first.z));
    const i32 step_x = dx > 0.0f ? 1 : (dx < 0.0f ? -1 : 0);
    const i32 step_z = dz > 0.0f ? 1 : (dz < 0.0f ? -1 : 0);
    const auto wall_tx = [&](i32 wx) {
        return step_x == 0 ? end : (static_cast<f32>(wx) - px) / dx;
    };
    const auto wall_tz = [&](i32 wz) {
        return step_z == 0 ? end : (static_cast<f32>(wz) - pz) / dz;
    };
    const auto next_x = [&] { return wall_tx(step_x > 0 ? x + 1 : x); };
    const auto next_z = [&] { return wall_tz(step_z > 0 ? z + 1 : z); };
    const auto last_x = static_cast<i32>(grid_width_) - 1;
    const auto last_z = static_cast<i32>(grid_height_) - 1;
    const u32 map_w = static_cast<u32>(last_x);
    const u32 map_h = static_cast<u32>(last_z);

    // Conservative height margin covering float32 rounding in normal/plane dot
    // products and sub-ULP edge overshoots on steep cliffs.
    // Guard against dx == dz (where cell()'s diagonal split divides by
    // dir.x - dir.z == 0) so we preserve bit-identical results with the 1x1 DDA.
    const bool can_skip = std::abs(dx - dz) > 1e-6f * std::max(std::abs(dx), std::abs(dz));
    const f32 max_coord = static_cast<f32>(std::max(last_x, last_z));
    const f32 height_span = std::max(max_height_ - min_height_, 1.0f);
    const f32 eps = std::max(0.05f, 1e-5f * max_coord * height_span + 1e-4f * max_coord);

    constexpr int kMaxPyramidTiers = 16;
    const int top_tier = std::min<int>(static_cast<int>(tiers_.size()) - 1, kMaxPyramidTiers - 1);
    std::array<f32, kMaxPyramidTiers> fail_until;
    fail_until.fill(-std::numeric_limits<f32>::infinity());

    f32 t = start;
    while (true) {
        if (can_skip && x >= 0 && x < last_x && z >= 0 && z < last_z) {
            bool skipped = false;
            for (int ti = top_tier; ti >= 0; --ti) {
                if (t < fail_until[static_cast<size_t>(ti)]) continue;
                const u32 shift = static_cast<u32>(ti + 1);
                const u32 tx_idx = static_cast<u32>(x) >> shift;
                const u32 tz_idx = static_cast<u32>(z) >> shift;
                // Odd/non-power-of-two edge guard: tiers_[ti] only guarantees
                // exact coverage over complete (1 << shift) blocks inside the map.
                if (tx_idx >= (map_w >> shift) || tz_idx >= (map_h >> shift)) continue;

                const i32 block = 1 << shift;
                const i32 bx0 = static_cast<i32>(tx_idx << shift);
                const i32 bx1 = bx0 + block;
                const i32 bz0 = static_cast<i32>(tz_idx << shift);
                const i32 bz1 = bz0 + block;
                const f32 btx = wall_tx(step_x > 0 ? bx1 : bx0);
                const f32 btz = wall_tz(step_z > 0 ? bz1 : bz0);
                const f32 b_exit_t = std::min(btx, btz);
                const bool b_last = b_exit_t >= end;
                const f32 b_t1 = b_last ? end : b_exit_t;
                if (b_t1 <= t) continue;

                const Tier& tier = tiers_[static_cast<size_t>(ti)];
                const f32 block_max =
                    static_cast<f32>(tier.max[static_cast<size_t>(tz_idx) * tier.width + tx_idx]) *
                    scale_;
                const f32 y_min = std::min(py + dy * t, py + dy * b_t1);
                if (y_min > block_max + eps) {
                    if (b_last) return std::nullopt;
                    t = b_t1;
                    if (btx <= btz) {
                        x = step_x > 0 ? bx1 : bx0 - 1;
                        if (step_z > 0) {
                            i32 nz =
                                std::clamp(static_cast<i32>(std::floor(pz + dz * btx)), z, bz1 - 1);
                            while (nz > z && wall_tz(nz) >= btx) --nz;
                            while (nz + 1 < bz1 && wall_tz(nz + 1) < btx) ++nz;
                            z = nz;
                        } else if (step_z < 0) {
                            i32 nz =
                                std::clamp(static_cast<i32>(std::floor(pz + dz * btx)), bz0, z);
                            while (nz < z && wall_tz(nz + 1) >= btx) ++nz;
                            while (nz > bz0 && wall_tz(nz) < btx) --nz;
                            z = nz;
                        }
                    } else {
                        z = step_z > 0 ? bz1 : bz0 - 1;
                        if (step_x > 0) {
                            i32 nx =
                                std::clamp(static_cast<i32>(std::floor(px + dx * btz)), x, bx1 - 1);
                            while (nx > x && wall_tx(nx) > btz) --nx;
                            while (nx + 1 < bx1 && wall_tx(nx + 1) <= btz) ++nx;
                            x = nx;
                        } else if (step_x < 0) {
                            i32 nx =
                                std::clamp(static_cast<i32>(std::floor(px + dx * btz)), bx0, x);
                            while (nx < x && wall_tx(nx + 1) > btz) ++nx;
                            while (nx > bx0 && wall_tx(nx) <= btz) --nx;
                            x = nx;
                        }
                    }
                    skipped = true;
                    break;
                }
                fail_until[static_cast<size_t>(ti)] = b_t1;
            }
            if (skipped) continue;
        }

        const f32 tx = next_x();
        const f32 tz = next_z();
        const f32 exit_t = std::min(tx, tz);
        const bool last = exit_t >= end;
        const f32 t1 = last ? end : exit_t;
        if (x >= 0 && x < last_x && z >= 0 && z < last_z) {
            bool test_cell = !can_skip;
            if (!test_cell) {
                const u32 ux = static_cast<u32>(x);
                const u32 uz = static_cast<u32>(z);
                const size_t r0 = static_cast<size_t>(uz) * grid_width_ + ux;
                const size_t r1 = r0 + grid_width_;
                const u16 max_raw = std::max({data_[r0], data_[r0 + 1], data_[r1], data_[r1 + 1]});
                const f32 cell_max = static_cast<f32>(max_raw) * scale_;
                const f32 y_min = std::min(py + dy * t, py + dy * t1);
                test_cell = y_min <= cell_max + eps;
            }
            if (test_cell) {
                if (auto hit = cell(x, z, t, t1)) return hit;
            }
        }
        if (last) return std::nullopt;
        t = t1;
        if (tx <= tz) {
            x += step_x;
        } else {
            z += step_z;
        }
    }
}

bool terrain_blocks_shot(const Heightmap& heightmap, f32 ax, f32 ay, f32 az, f32 bx, f32 by, f32 bz,
                         ShotArc arc) {
    ay += 1.0f;
    by += 0.5f;
    // One chord: cast from its start, as far as it is long.
    const auto blocked = [&](const Point& from, const Point& to) {
        const Point v{to.x - from.x, to.y - from.y, to.z - from.z};
        const f32 length = std::sqrt(v.x * v.x + v.z * v.z + v.y * v.y);
        if (length == 0.0f) return false;
        const f32 inv = 1.0f / length;
        const auto hit = heightmap.intersect(from.x, from.y, from.z, v.x * inv, v.y * inv,
                                             v.z * inv, 0.0f, length);
        return hit && length >= *hit;
    };
    const Point a{ax, ay, az};
    const Point b{bx, by, bz};
    if (arc == ShotArc::Straight) return blocked(a, b);

    // Four chords; each step adds its share of the half-sine's height.
    constexpr f32 kSteps[] = {0.707f, 0.293f, -0.293f, -0.707f};
    const Point quarter{(b.x - a.x) * 0.25f, (b.y - a.y) * 0.25f, (b.z - a.z) * 0.25f};
    const f32 quarter_length =
        std::sqrt(quarter.z * quarter.z + quarter.y * quarter.y + quarter.x * quarter.x);
    const f32 scale = arc == ShotArc::Low ? 0.5f : 2.0f;
    Point previous = a;
    Point current = a;
    for (const f32 step : kSteps) {
        current = {current.x + quarter.x, current.y + quarter.y, current.z + quarter.z};
        current.y += step * quarter_length * scale;
        if (blocked(previous, current)) return true;
        previous = current;
    }
    return false;
}

} // namespace osc::map
