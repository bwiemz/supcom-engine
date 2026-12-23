#include "map/heightmap.hpp"

#include <algorithm>
#include <bit>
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
        tiers_[t].width = ((map_width - 1) >> (t + 1)) + 1;
        tiers_[t].height = ((map_height - 1) >> (t + 1)) + 1;
        tiers_[t].min.assign(static_cast<size_t>(tiers_[t].width) * tiers_[t].height, 0);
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
                u16 bottom = 0xFFFF;
                u16 top = 0;
                if (below) {
                    for (u32 sz = 2 * z; sz < std::min(2 * z + 2, below->height); ++sz) {
                        for (u32 sx = 2 * x; sx < std::min(2 * x + 2, below->width); ++sx) {
                            bottom = std::min(bottom, below->min[sz * below->width + sx]);
                            top = std::max(top, below->max[sz * below->width + sx]);
                        }
                    }
                } else {
                    for (u32 sz = 2 * z; sz < std::min(2 * z + 3, grid_height_); ++sz) {
                        for (u32 sx = 2 * x; sx < std::min(2 * x + 3, grid_width_); ++sx) {
                            bottom = std::min(bottom, data_[sz * grid_width_ + sx]);
                            top = std::max(top, data_[sz * grid_width_ + sx]);
                        }
                    }
                }
                tier.min[z * tier.width + x] = bottom;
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

f32 Heightmap::max_height() const {
    if (tiers_.empty()) {
        return data_.empty() ? 0.0f : static_cast<f32>(*std::ranges::max_element(data_)) * scale_;
    }
    return static_cast<f32>(tiers_.back().max[0]) * scale_;
}

f32 Heightmap::min_height() const {
    if (tiers_.empty()) {
        return data_.empty() ? 0.0f : static_cast<f32>(*std::ranges::min_element(data_)) * scale_;
    }
    return static_cast<f32>(tiers_.back().min[0]) * scale_;
}

void Heightmap::set_rect(i32 x0, i32 z0, i32 x1, i32 z1, f32 elevation) {
    // Moho's SetElevationRect clips x1 by the field's height too.
    x0 = std::max(x0, 0);
    z0 = std::max(z0, 0);
    x1 = std::min(x1, static_cast<i32>(grid_height_));
    z1 = std::min(z1, static_cast<i32>(grid_height_));
    if (x0 >= x1 || z0 >= z1) {
        return;
    }
    remember(x0, z0, x1, z1);
    const f32 raw = std::clamp(elevation / scale_, 0.0f, 65535.0f);
    const auto value = static_cast<u16>(raw);
    for (i32 z = z0; z < z1; ++z) {
        const size_t row = static_cast<size_t>(z) * grid_width_;
        for (i32 x = x0; x < x1; ++x) set_point(row + static_cast<size_t>(x), value);
    }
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
    if (x0 >= x1 || z0 >= z1) {
        return;
    }
    if (!overwritten_.empty()) remember(x0, z0, x1, z1); // reset() goes back past this too
    for (i32 z = z0; z < z1; ++z) {
        const size_t row = static_cast<size_t>(z) * grid_width_;
        for (i32 x = x0; x < x1; ++x) {
            const size_t i = row + static_cast<size_t>(x);
            set_point(i, from.data_[i]);
        }
    }
    update_tiers(x0, z0, x1, z1);
}

void Heightmap::remember(i32 x0, i32 z0, i32 x1, i32 z1) {
    Overwritten was{x0, z0, x1, z1, {}};
    was.heights.reserve(static_cast<size_t>(x1 - x0) * static_cast<size_t>(z1 - z0));
    for (i32 z = z0; z < z1; ++z) {
        const auto row = data_.begin() + static_cast<std::ptrdiff_t>(z) * grid_width_;
        was.heights.insert(was.heights.end(), row + x0, row + x1);
    }
    overwritten_.push_back(std::move(was));
}

void Heightmap::reset() {
    if (overwritten_.empty()) {
        return;
    }
    for (auto was = overwritten_.rbegin(); was != overwritten_.rend(); ++was) {
        auto from = was->heights.begin();
        for (i32 z = was->z0; z < was->z1; ++z) {
            const auto row = data_.begin() + static_cast<std::ptrdiff_t>(z) * grid_width_;
            std::copy_n(from, was->x1 - was->x0, row + was->x0);
            from += was->x1 - was->x0;
        }
    }
    overwritten_ = {};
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

/// DoIntersectionLL/UR's sum of a product with a triangle's normal.
f32 dot(const Point& a, const Point& b) {
    return (a.z * b.z + a.y * b.y) + a.x * b.x;
}

struct Cell {
    i32 x, z;
};

/// Moho's walk over the cells, `step` grid cells a side, that a line crosses in plan. It runs up
/// both axes: one the line runs down is mirrored, and `cell` mirrors it back.
class CellWalk {
public:
    CellWalk(i32 step, f32 x0, f32 z0, f32 x1, f32 z1)
        : x_(x0, x1, step), z_(z0, z1, step), step_(step) {}

    Cell cell() const { return {x_.edge ^ x_.mask, z_.edge ^ z_.mask}; }
    bool past_end() const {
        return static_cast<f32>(x_.edge) > x_.last || static_cast<f32>(z_.edge) > z_.last;
    }

    void advance() {
        (z_.reach(step_) * x_.span > x_.reach(step_) * z_.span ? x_ : z_).edge += step_;
    }
    void retreat() { (z_.reach(0) * x_.span > x_.reach(0) * z_.span ? z_ : x_).edge -= step_; }

    /// On to cells of `step` within the one it stands in. On a line that runs exactly along a
    /// cell's side both tests below come out level and it leaves cells out, as Moho's does.
    void refine(i32 step) {
        if (x_.first >= static_cast<f32>(x_.edge) && z_.first >= static_cast<f32>(z_.edge)) {
            step_ = step;
            x_.start(step);
            z_.start(step);
            return;
        }
        while (step < step_) {
            step_ >>= 1;
            x_.mask >>= 1;
            z_.mask >>= 1;
            if (x_.reach(0) * z_.span >= z_.reach(step_) * x_.span) {
                z_.edge += step_;
            } else if (z_.reach(0) * x_.span >= x_.reach(step_) * z_.span) {
                x_.edge += step_;
            }
        }
    }

private:
    struct Axis {
        f32 first, last, span;
        i32 edge = 0;
        i32 mask = 0;

        Axis(f32 from, f32 to, i32 step)
            : first(to >= from ? from : -from), last(to >= from ? to : -to), span(last - first),
              mask(to >= from ? 0 : -step) {
            start(step);
        }
        void start(i32 step) {
            edge = static_cast<i32>(std::floor(first)) & -step;
            mask = mask ? -step : 0;
        }
        f32 reach(i32 step) const { return static_cast<f32>(edge + step) - last; }
    };
    Axis x_, z_;
    i32 step_;
};

} // namespace

f32 Heightmap::tier_max(i32 tier, i32 x, i32 z) const {
    if (tier <= 0) {
        const auto ux = static_cast<u32>(x);
        const auto uz = static_cast<u32>(z);
        return std::max({get_height_at_grid(ux, uz), get_height_at_grid(ux + 1, uz),
                         get_height_at_grid(ux, uz + 1), get_height_at_grid(ux + 1, uz + 1)});
    }
    const Tier& cells = tiers_[static_cast<size_t>(tier - 1)];
    return static_cast<f32>(
               cells.max[static_cast<size_t>(z) * cells.width + static_cast<size_t>(x)]) *
           scale_;
}

std::optional<f32> Heightmap::intersect(f32 px, f32 py, f32 pz, f32 dx, f32 dy, f32 dz, f32 start,
                                        f32 end) const {
    for (const f32 v : {px, py, pz, dx, dy, dz, start, end}) {
        if (!std::isfinite(v)) {
            return std::nullopt;
        }
    }
    const Point pos{px, py, pz};
    const Point dir{dx, dy, dz};
    const i32 top_tier = static_cast<i32>(tiers_.size());

    // Clip the line to the grid, and to below its highest point
    // (CHeightField::ClipSegmentToWorld).
    const auto clip = [&](f32 p, f32 d, f32 hi) {
        if (d == 0.0f) {
            return p >= 0.0f && p <= hi;
        }
        const f32 t0 = (-1.0f / d) * p;
        const f32 t1 = (hi - p) / d;
        const f32 near_t = t1 > t0 ? t0 : t1;
        const f32 far_t = t1 > t0 ? t1 : t0;
        if (near_t > start) {
            start = near_t;
        }
        if (!(far_t > end)) {
            end = far_t;
        }
        return true;
    };
    if (!clip(px, dx, static_cast<f32>(grid_width_ - 1)) ||
        !clip(pz, dz, static_cast<f32>(grid_height_ - 1))) {
        return std::nullopt;
    }
    if (dy != 0.0f) {
        const f32 t = (tier_max(top_tier, 0, 0) - py) / dy;
        if (dy < 0.0f) {
            if (t > start) {
                start = t;
            }
        } else if (!(t > end)) {
            end = t;
        }
    }
    if (!(end >= start)) {
        return std::nullopt;
    }

    if (dx == 0.0f && dz == 0.0f) {
        const f32 t = (get_height(px, pz) - py) / dy;
        if (t >= start && end >= t) {
            return t;
        }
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
        const f32 inv_len =
            1.0f / std::sqrt((normal.x * normal.x + normal.y * normal.y) + normal.z * normal.z);
        normal = {normal.x * inv_len, normal.y * inv_len, normal.z * inv_len};
        const f32 plane =
            (normal.z * static_cast<f32>(z) + normal.x * static_cast<f32>(x)) + normal.y * y00;
        if (dot(p1, normal) - plane < 0.0f) {
            return from;
        }
        // A line along the cells' diagonal is split at no point (0 / 0): that is no hit.
        if (!(dot(p2, normal) - plane < 0.0f)) {
            return std::nullopt;
        }
        return -((dot(pos, normal) - plane) / dot(dir, normal));
    };

    // The cell's stretch t0..t1: the triangles it crosses, in order
    // (DoIntersection's inner step).
    const auto cross_cell = [&](const Cell& c, f32 t0, f32 t1) -> std::optional<f32> {
        const Point p_start = along(pos, dir, t0);
        const Point p_end = along(pos, dir, t1);
        const auto diag = static_cast<f32>(c.x - c.z);
        const f32 start_diag = p_start.x - p_start.z;
        const f32 end_diag = p_end.x - p_end.z;
        const bool upper = diag <= start_diag;
        if (upper ? !(end_diag < diag) : !(diag <= end_diag)) {
            return triangle(upper, c.x, c.z, p_start, p_end, t0);
        }
        const Point split = along(pos, dir, (diag - (pos.x - pos.z)) / (dir.x - dir.z));
        if (const auto hit = triangle(upper, c.x, c.z, p_start, split, t0)) {
            return hit;
        }
        return triangle(!upper, c.x, c.z, split, p_end, t0);
    };

    // The cells it crosses, first of a tier as coarse as it is long: down a tier wherever it may
    // meet the ground, and never up again.
    const f32 cells = (end - start) * std::max(std::abs(dx), std::abs(dz)) * 2.0f;
    i32 tier = std::clamp(static_cast<i32>(std::bit_width(static_cast<u32>(std::ceil(cells)))) - 1,
                          0, top_tier);
    CellWalk walk(1 << tier, px + dx * start, pz + dz * start, px + dx * end, pz + dz * end);
    Cell at = walk.cell();
    while (true) {
        walk.advance();
        const bool last = walk.past_end();
        Cell next = at;
        f32 next_t = end;
        if (!last) {
            next = walk.cell();
            next_t = next.x == at.x ? (static_cast<f32>(std::max(at.z, next.z)) - pz) / dz
                                    : (static_cast<f32>(std::max(at.x, next.x)) - px) / dx;
        }
        if (at.x >= 0 && at.x < static_cast<i32>(map_width()) && at.z >= 0 &&
            at.z < static_cast<i32>(map_height())) {
            if (tier > 0) {
                const f32 top = tier_max(tier, at.x >> tier, at.z >> tier);
                if (top >= dy * start + py || top >= dy * next_t + py) {
                    walk.retreat();
                    --tier;
                    walk.refine(1 << tier);
                    at = walk.cell();
                    continue;
                }
            } else if (const auto hit = cross_cell(at, start, next_t)) {
                return hit;
            }
        }
        if (last) {
            return std::nullopt;
        }
        at = next;
        start = next_t;
    }
}

std::optional<SurfaceHit> Heightmap::intersect(const Segment& segment) const {
    const CastLine line(segment);
    const auto t =
        intersect(line.px, line.py, line.pz, line.dx, line.dy, line.dz, 0.0f, line.length);
    return t ? std::optional(line.at(*t)) : std::nullopt;
}

bool terrain_blocks_shot(const Heightmap& heightmap, f32 ax, f32 ay, f32 az, f32 bx, f32 by, f32 bz,
                         ShotArc arc) {
    ay += 1.0f;
    by += 0.5f;
    const auto hit = [&heightmap](const Point& from, const Point& to) {
        return heightmap.intersect(segment(from.x, from.y, from.z, to.x, to.y, to.z));
    };
    const Point a{ax, ay, az};
    const Point b{bx, by, bz};
    if (arc == ShotArc::Straight) {
        const Point v{b.x - a.x, b.y - a.y, b.z - a.z};
        const auto met = hit(a, b);
        return met && std::sqrt((v.z * v.z + v.y * v.y) + v.x * v.x) >= met->distance;
    }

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
        const Point v{current.x - previous.x, current.y - previous.y, current.z - previous.z};
        const auto met = hit(previous, current);
        if (met && std::sqrt((v.x * v.x + v.z * v.z) + v.y * v.y) >= met->distance) {
            return true;
        }
        previous = current;
    }
    return false;
}

} // namespace osc::map
