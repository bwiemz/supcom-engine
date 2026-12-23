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

bool Terrain::cell_blocked(i32 x, i32 z) const {
    constexpr u8 kDefault = 1;
    return blocking_[terrain_types_.empty() ? kDefault
                                            : terrain_types_[static_cast<size_t>(z) * map_width() +
                                                             static_cast<size_t>(x)]];
}

void Terrain::cell_caps_row(i32 x0, i32 x1, i32 z, CellCaps* out) const {
    const u16* const top = heightmap_.raw_row(static_cast<u32>(z));
    const u16* const bottom = heightmap_.raw_row(static_cast<u32>(z) + 1);
    for (i32 x = x0; x < x1; ++x, ++out) {
        const u16 h00 = top[x];
        const u16 h10 = top[x + 1];
        const u16 h01 = bottom[x];
        const u16 h11 = bottom[x + 1];
        const auto step = [](u16 a, u16 b) { return static_cast<u16>(a > b ? a - b : b - a); };
        out->min_raw = std::min(std::min(h00, h10), std::min(h01, h11));
        out->max_raw = std::max(std::max(h00, h10), std::max(h01, h11));
        out->max_diff_raw = std::max(std::max(step(h10, h00), step(h11, h01)),
                                     std::max(step(h01, h00), step(h11, h10)));
        out->blocking = cell_blocked(x, z) ? 1 : 0;
    }
}

void Terrain::cell_caps_row(i32 x0, i32 x1, i32 z, CellCapsF32* out) const {
    const auto at = [&](i32 x, i32 row) {
        return heightmap_.get_height_at_grid(static_cast<u32>(x), static_cast<u32>(row));
    };
    for (i32 x = x0; x < x1; ++x, ++out) {
        const f32 h00 = at(x, z);
        const f32 h10 = at(x + 1, z);
        const f32 h01 = at(x, z + 1);
        const f32 h11 = at(x + 1, z + 1);
        out->lowest = std::min({h00, h10, h01, h11});
        out->highest = std::max({h00, h10, h01, h11});
        out->max_step = std::max({std::fabs(h10 - h00), std::fabs(h11 - h01), std::fabs(h01 - h00),
                                  std::fabs(h11 - h10)});
        out->blocking = cell_blocked(x, z) ? 1 : 0;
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
