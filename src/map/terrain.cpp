#include "map/terrain.hpp"

#include <algorithm>
#include <atomic>

namespace osc::map {

u64 Terrain::next_stamp() {
    static std::atomic<u64> next{0};
    return ++next;
}

Terrain::Terrain(Heightmap heightmap, f32 water_elevation, bool has_water)
    : heightmap_(std::move(heightmap)),
      water_elevation_(water_elevation),
      has_water_(has_water) {}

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
    heightmap_.set_rect(f.x0, f.z0, f.x1, f.z1, elevation);
    flattenings_.push_back(f);
    stamp_ = next_stamp();
    return f;
}

void Terrain::set_flattenings(std::vector<Flattening> flattenings) {
    heightmap_.reset();
    ++flattenings_resets_;
    flattenings_ = std::move(flattenings);
    for (const Flattening& f : flattenings_) {
        heightmap_.set_rect(f.x0, f.z0, f.x1, f.z1, f.elevation);
    }
    stamp_ = next_stamp();
}

void Terrain::copy_deformations_from(const Terrain& source) {
    heightmap_ = source.heightmap_;
    flattenings_ = source.flattenings_;
    flattenings_resets_ = source.flattenings_resets_;
    stamp_ = next_stamp();
}

f32 Terrain::water_ratio() const {
    // Moho's CalculateMapWaterRatio: with W heightfield vertices across, the
    // columns 8, 16, ... up to 8 * (((W - 1) >> 3) - 2), likewise the rows.
    const auto buckets = [](u32 vertices) { return static_cast<i32>((vertices - 1) >> 3) - 1; };
    const i32 columns = buckets(heightmap_.grid_width()) - 1;
    const i32 rows = buckets(heightmap_.grid_height()) - 1;
    if (columns <= 0 || rows <= 0) return 0.0f; // too small to sample (Moho: 0/0)
    const f32 water = has_water_ ? water_elevation_ : -10000.0f;
    u32 under = 0;
    for (i32 i = 1; i <= columns; ++i)
        for (i32 k = 1; k <= rows; ++k)
            if (water >
                heightmap_.get_height_at_grid(static_cast<u32>(8 * i), static_cast<u32>(8 * k)))
                ++under;
    return static_cast<f32>(under) / static_cast<f32>(columns * rows);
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
    stamp_ = next_stamp();
}

u8 Terrain::terrain_type(f32 x, f32 z) const {
    constexpr u8 kDefault = 1;
    if (terrain_types_.empty() || x < 0 || z < 0) return kDefault;
    const auto cx = static_cast<u32>(x);
    const auto cz = static_cast<u32>(z);
    if (cx >= map_width() || cz >= map_height()) return kDefault;
    return terrain_types_[static_cast<size_t>(cz) * map_width() + cx];
}

bool Terrain::is_blocking_cell(i32 x, i32 z) const {
    if (x < 0 || z < 0 || static_cast<u32>(x) >= map_width() || static_cast<u32>(z) >= map_height())
        return true;
    constexpr u8 kDefault = 1;
    const u8 type =
        terrain_types_.empty()
            ? kDefault
            : terrain_types_[static_cast<size_t>(z) * map_width() + static_cast<u32>(x)];
    return blocking_[type];
}

void Terrain::set_decals(std::vector<DecalInfo> decals) {
    decals_ = std::move(decals);
}

} // namespace osc::map
