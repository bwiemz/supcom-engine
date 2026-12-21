#include "map/terrain.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdlib>

namespace osc::map {

namespace {

/// True iff `s` is a positive normal IEEE-754 power of two with enough exponent headroom
/// that `u16 * s` and `|a - b| * s` are exact without subnormals or overflow.
bool is_exact_pow2_scale(f32 s) {
    if (!(s > 0.0f) || !std::isfinite(s)) return false;
    const u32 bits = std::bit_cast<u32>(s);
    const u32 exp = (bits >> 23) & 0xFFu;
    return (bits & 0x007FFFFFu) == 0 && exp >= 16 && exp <= 230;
}

} // namespace

u64 Terrain::next_stamp() {
    static std::atomic<u64> next{0};
    return ++next;
}

Terrain::Terrain(Heightmap heightmap, f32 water_elevation, bool has_water)
    : heightmap_(std::move(heightmap)), water_elevation_(water_elevation), has_water_(has_water),
      pow2_scale_(is_exact_pow2_scale(heightmap_.scale())) {}

f32 Terrain::get_terrain_height(f32 x, f32 z) const {
    return heightmap_.get_height(x, z);
}

f32 Terrain::get_surface_height(f32 x, f32 z) const {
    return std::max(heightmap_.get_height(x, z), water_elevation_);
}

namespace {

/// Moho's PlaneIntersection for the level plane at `height`: where the segment meets it, if
/// within [0, length] (an unordered t is no hit).
std::optional<f32> level_plane_intersect(f32 py, f32 dy, f32 length, f32 height) {
    if (dy == 0.0f) {
        return std::nullopt;
    }
    const f32 t = (height - py) / dy;
    if (!(t >= 0.0f) || !(length >= t)) {
        return std::nullopt;
    }
    return t;
}

} // namespace

std::optional<f32> Terrain::surface_intersect(f32 px, f32 py, f32 pz, f32 dx, f32 dy, f32 dz,
                                              f32 length) const {
    if (!has_water_) {
        const auto hit = heightmap_.intersect(px, py, pz, dx, dy, dz, 0.0f, length);
        if (hit && py + dy * *hit > heightmap_.min_height()) {
            return hit;
        }
        return level_plane_intersect(py, dy, length, heightmap_.min_height());
    }
    if (water_elevation_ > py) {
        return 0.0f;
    }
    const auto hit = heightmap_.intersect(px, py, pz, dx, dy, dz, 0.0f, length);
    if (!hit || py + dy * *hit < water_elevation_) {
        return level_plane_intersect(py, dy, length, water_elevation_);
    }
    return hit;
}

std::optional<SurfaceHit> Terrain::surface_intersect(const Segment& segment) const {
    const CastLine line(segment);
    const auto t =
        surface_intersect(line.px, line.py, line.pz, line.dx, line.dy, line.dz, line.length);
    return t ? std::optional(line.at(*t)) : std::nullopt;
}

f32 Terrain::look_ahead_for_max_terrain(f32 x, f32 z, bool fly_in_water, f32 look_ahead) const {
    const f32 ground = heightmap_.look_ahead_max(x, z, look_ahead);
    return fly_in_water ? ground : std::max(ground, water_elevation_);
}

std::optional<Flattening> Terrain::flatten(i32 x, i32 z, i32 size_x, i32 size_z, f32 elevation) {
    Flattening f;
    f.x0 = std::max(x, 0);
    f.z0 = std::max(z, 0);
    f.x1 = std::min(static_cast<i32>(heightmap_.grid_width()) - 1, x + size_x + 1);
    f.z1 = std::min(static_cast<i32>(heightmap_.grid_height()) - 1, z + size_z + 1);
    f.elevation = elevation;
    if (x >= f.x1 || z >= f.z1) {
        return std::nullopt;
    }
    const auto water_buckets = [](u32 vertices) {
        return static_cast<i32>((vertices - 1u) >> 3u) - 1;
    };
    const i32 water_cols = water_buckets(heightmap_.grid_width()) - 1;
    const i32 water_rows = water_buckets(heightmap_.grid_height()) - 1;
    const bool update_water =
        water_ratio_valid_ && water_cols > 0 && water_rows > 0 && f.x1 > 8 && f.z1 > 8;
    const i32 wi0 = update_water ? std::max(1, (f.x0 + 7) / 8) : 1;
    const i32 wi1 = update_water ? std::min(water_cols, (f.x1 - 1) / 8) : 0;
    const i32 wk0 = update_water ? std::max(1, (f.z0 + 7) / 8) : 1;
    const i32 wk1 = update_water ? std::min(water_rows, (f.z1 - 1) / 8) : 0;
    const f32 water_level = has_water_ ? water_elevation_ : -10000.0f;
    const bool has_water_samples = update_water && wi0 <= wi1 && wk0 <= wk1;
    if (has_water_samples) {
        for (i32 i = wi0; i <= wi1; ++i) {
            for (i32 k = wk0; k <= wk1; ++k) {
                if (water_level >
                    heightmap_.get_height_at_grid(static_cast<u32>(8 * i), static_cast<u32>(8 * k)))
                    --water_ratio_under_;
            }
        }
    }
    heightmap_.set_rect(f.x0, f.z0, f.x1, f.z1, elevation);
    if (has_water_samples) {
        for (i32 i = wi0; i <= wi1; ++i) {
            for (i32 k = wk0; k <= wk1; ++k) {
                if (water_level >
                    heightmap_.get_height_at_grid(static_cast<u32>(8 * i), static_cast<u32>(8 * k)))
                    ++water_ratio_under_;
            }
        }
        water_ratio_cached_ =
            static_cast<f32>(water_ratio_under_) / static_cast<f32>(water_cols * water_rows);
    }
    flattenings_.push_back(f);
    stamp_ = next_stamp();
    // The points set, and a point either side for the cells they corner.
    changes_.record(stamp_, f.x0 - 1, f.z0 - 1, f.x1 + 1, f.z1 + 1);
    if (cell_lut_valid_) {
        update_cell_lut_rect(f.x0 - 1, f.z0 - 1, f.x1 + 1, f.z1 + 1);
    }
    return f;
}

void Terrain::set_flattenings(std::vector<Flattening> flattenings) {
    heightmap_.reset();
    ++flattenings_resets_;
    flattenings_ = std::move(flattenings);
    for (const Flattening& f : flattenings_) {
        heightmap_.set_rect(f.x0, f.z0, f.x1, f.z1, f.elevation);
    }
    changed_everywhere();
}

void Terrain::copy_deformations_from(const Terrain& source) {
    heightmap_ = source.heightmap_;
    flattenings_ = source.flattenings_;
    flattenings_resets_ = source.flattenings_resets_;
    pow2_scale_ = is_exact_pow2_scale(heightmap_.scale());
    changed_everywhere();
}

void Terrain::rebuild_cell_lut() const {
    const u32 mw = map_width();
    const u32 mh = map_height();
    const size_t total = static_cast<size_t>(mw) * mh;
    if (pow2_scale_) {
        cell_lut_f32_.clear();
        cell_lut_.resize(total);
    } else {
        cell_lut_.clear();
        cell_lut_f32_.resize(total);
    }
    if (mw > 0 && mh > 0) {
        update_cell_lut_rect(0, 0, static_cast<i32>(mw), static_cast<i32>(mh));
    }
    cell_lut_valid_ = true;
}

void Terrain::update_cell_lut_rect(i32 x0, i32 z0, i32 x1, i32 z1) const {
    const i32 mw = static_cast<i32>(map_width());
    const i32 mh = static_cast<i32>(map_height());
    if (mw <= 0 || mh <= 0) return;
    const i32 cx0 = std::max(x0, 0);
    const i32 cz0 = std::max(z0, 0);
    const i32 cx1 = std::min(x1, mw);
    const i32 cz1 = std::min(z1, mh);
    if (cx0 >= cx1 || cz0 >= cz1) return;

    const auto cell_blocked = [&](i32 x, i32 z) -> u8 {
        constexpr u8 kDefault = 1;
        const u8 type = terrain_types_.empty()
                            ? kDefault
                            : terrain_types_[static_cast<size_t>(z) * static_cast<size_t>(mw) +
                                             static_cast<size_t>(x)];
        return blocking_[type] ? 1 : 0;
    };

    if (pow2_scale_) {
        const f32 inv_scale = 1.0f / heightmap_.scale();
        const auto raw_at = [&](i32 x, i32 z) -> u16 {
            return static_cast<u16>(
                heightmap_.get_height_at_grid(static_cast<u32>(x), static_cast<u32>(z)) *
                inv_scale);
        };
        for (i32 z = cz0; z < cz1; ++z) {
            const size_t row = static_cast<size_t>(z) * static_cast<size_t>(mw);
            u16 h00 = raw_at(cx0, z);
            u16 h01 = raw_at(cx0, z + 1);
            for (i32 x = cx0; x < cx1; ++x) {
                const u16 h10 = raw_at(x + 1, z);
                const u16 h11 = raw_at(x + 1, z + 1);
                const u16 lo = std::min({h00, h10, h01, h11});
                const u16 hi = std::max({h00, h10, h01, h11});
                const i32 d0 = std::abs(static_cast<i32>(h10) - static_cast<i32>(h00));
                const i32 d1 = std::abs(static_cast<i32>(h11) - static_cast<i32>(h01));
                const i32 d2 = std::abs(static_cast<i32>(h01) - static_cast<i32>(h00));
                const i32 d3 = std::abs(static_cast<i32>(h11) - static_cast<i32>(h10));
                cell_lut_[row + static_cast<size_t>(x)] = {
                    lo, hi, static_cast<u16>(std::max({d0, d1, d2, d3})), cell_blocked(x, z), 0,
                };
                h00 = h10;
                h01 = h11;
            }
        }
    } else {
        for (i32 z = cz0; z < cz1; ++z) {
            const size_t row = static_cast<size_t>(z) * static_cast<size_t>(mw);
            f32 h00 = heightmap_.get_height_at_grid(static_cast<u32>(cx0), static_cast<u32>(z));
            f32 h01 = heightmap_.get_height_at_grid(static_cast<u32>(cx0), static_cast<u32>(z + 1));
            for (i32 x = cx0; x < cx1; ++x) {
                const f32 h10 =
                    heightmap_.get_height_at_grid(static_cast<u32>(x + 1), static_cast<u32>(z));
                const f32 h11 =
                    heightmap_.get_height_at_grid(static_cast<u32>(x + 1), static_cast<u32>(z + 1));
                const f32 lo = std::min({h00, h10, h01, h11});
                const f32 hi = std::max({h00, h10, h01, h11});
                const f32 step = std::max({std::fabs(h10 - h00), std::fabs(h11 - h01),
                                           std::fabs(h01 - h00), std::fabs(h11 - h10)});
                cell_lut_f32_[row + static_cast<size_t>(x)] = {lo, hi, step, cell_blocked(x, z)};
                h00 = h10;
                h01 = h11;
            }
        }
    }
}

f32 Terrain::water_ratio() const {
    if (water_ratio_valid_) return water_ratio_cached_;
    // Moho's CalculateMapWaterRatio: with W heightfield vertices across, the
    // columns 8, 16, ... up to 8 * (((W - 1) >> 3) - 2), likewise the rows.
    const auto buckets = [](u32 vertices) { return static_cast<i32>((vertices - 1) >> 3) - 1; };
    const i32 columns = buckets(heightmap_.grid_width()) - 1;
    const i32 rows = buckets(heightmap_.grid_height()) - 1;
    if (columns <= 0 || rows <= 0) {
        water_ratio_under_ = 0;
        water_ratio_cached_ = 0.0f;
        water_ratio_valid_ = true;
        return 0.0f; // too small to sample (Moho: 0/0)
    }
    const f32 water = has_water_ ? water_elevation_ : -10000.0f;
    u32 under = 0;
    for (i32 i = 1; i <= columns; ++i)
        for (i32 k = 1; k <= rows; ++k)
            if (water >
                heightmap_.get_height_at_grid(static_cast<u32>(8 * i), static_cast<u32>(8 * k)))
                ++under;
    water_ratio_under_ = under;
    water_ratio_cached_ = static_cast<f32>(under) / static_cast<f32>(columns * rows);
    water_ratio_valid_ = true;
    return water_ratio_cached_;
}

void Terrain::set_strata(std::vector<StratumInfo> strata,
                         std::vector<char> blend0, std::vector<char> blend1) {
    strata_ = std::move(strata);
    blend_dds_0_ = std::move(blend0);
    blend_dds_1_ = std::move(blend1);
}

void Terrain::set_terrain_types(std::vector<u8> types) {
    const size_t cells = static_cast<size_t>(map_width()) * map_height();
    terrain_types_ = types.size() == cells ? std::move(types) : std::vector<u8>{};
    changed_everywhere();
}

u8 Terrain::terrain_type(f32 x, f32 z) const {
    constexpr u8 kDefault = 1;
    if (terrain_types_.empty() || x < 0 || z < 0) return kDefault;
    const auto cx = static_cast<u32>(x);
    const auto cz = static_cast<u32>(z);
    if (cx >= map_width() || cz >= map_height()) return kDefault;
    return terrain_types_[static_cast<size_t>(cz) * map_width() + cx];
}

void Terrain::set_decals(std::vector<DecalInfo> decals) {
    decals_ = std::move(decals);
}

} // namespace osc::map
