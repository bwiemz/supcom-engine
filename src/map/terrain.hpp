#pragma once

#include "core/rect_change_log.hpp"
#include "map/heightmap.hpp"
#include "map/scmap_parser.hpp"

#include <array>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace osc::map {

/// Info about a single terrain stratum (texture layer) for rendering.
struct StratumInfo {
    std::string albedo_path;
    f32 albedo_scale = 10.0f;
    std::string normal_path;
    f32 normal_scale = 10.0f; // the normal map repeats every normal_scale world units (M212a)
};

/// A map decal's type, as Moho's CWldTerrainDecal names them (M212b).
enum class DecalType : u32 {
    Undefined = 0,
    Albedo = 1,
    Normals = 2,
    WaterMask = 3,
    WaterAlbedo = 4,
    WaterNormals = 5,
    Glow = 6,
    AlphaNormals = 7,
    GlowMask = 8,
    AlbedoXP = 9,
};

/// A map decal for rendering (static, not simulated). It is placed by its
/// corner: its footprint runs from its position along its x and z axes.
struct DecalInfo {
    DecalType type = DecalType::Albedo;
    std::string texture_path;  ///< its first texture: the albedo
    std::string texture2_path; ///< its second: the specular (empty: none)
    f32 position_x = 0, position_y = 0, position_z = 0;
    f32 scale_x = 1, scale_y = 1, scale_z = 1;
    f32 rotation_x = 0, rotation_y = 0, rotation_z = 0;
    f32 cut_off_lod = 1000.0f;
    f32 near_cut_off_lod = 0.0f;
};

struct Flattening {
    i32 x0 = 0, z0 = 0, x1 = 0, z1 = 0;
    f32 elevation = 0.0f;
};

/// Terrain system combining heightmap and water data.
/// Provides the queries used by simulation code (GetTerrainHeight, GetSurfaceHeight).
class Terrain {
public:
    Terrain(Heightmap heightmap, f32 water_elevation, bool has_water = false);

    /// Raw terrain height at world position (can be below water).
    f32 get_terrain_height(f32 x, f32 z) const;

    /// Surface height: max(terrain_height, water_elevation).
    f32 get_surface_height(f32 x, f32 z) const;

    /// Moho's STIMap::LookAheadForMaxTerrain: Heightmap::look_ahead_max,
    /// raised to the water's surface unless it is for a flier in water.
    f32 look_ahead_for_max_terrain(f32 x, f32 z, bool fly_in_water, f32 look_ahead) const;

    f32 water_elevation() const { return water_elevation_; }
    bool has_water() const { return has_water_; }

    /// Where the segment p + t d, t in [0, length], d of unit length, first meets the ground or
    /// the water: Moho's STIMap::SurfaceIntersection, as t. A start under the water meets it at
    /// once; ground under the water meets the water above it. Without water, a hit at the map's
    /// lowest point or none at all meets the plane there. None if the segment meets nothing.
    std::optional<f32> surface_intersect(f32 px, f32 py, f32 pz, f32 dx, f32 dy, f32 dz,
                                         f32 length) const;
    std::optional<SurfaceHit> surface_intersect(const Segment& segment) const;

    /// The share of the map under water, as Moho's brain:GetMapWaterRatio
    /// measures it: heightfield vertices every 8 units, the border ring
    /// left out, below the water's surface (none if the map has no water).
    f32 water_ratio() const;

    const Heightmap& heightmap() const { return heightmap_; }

    /// Moho's Sim::FlattenMapRect.
    std::optional<Flattening> flatten(i32 x, i32 z, i32 size_x, i32 size_z, f32 elevation);
    const std::vector<Flattening>& flattenings() const { return flattenings_; }
    void set_flattenings(std::vector<Flattening> flattenings);
    u32 flattenings_resets() const { return flattenings_resets_; }
    /// Publish the source's mutable heights into an independently owned
    /// render terrain. Called only while the simulation is settled.
    void copy_deformations_from(const Terrain& source);
    u32 map_width() const { return heightmap_.map_width(); }
    u32 map_height() const { return heightmap_.map_height(); }

    /// Set terrain stratum data for rendering.
    void set_strata(std::vector<StratumInfo> strata,
                    std::vector<char> blend0, std::vector<char> blend1);

    const std::vector<StratumInfo>& strata() const { return strata_; }
    const std::vector<char>& blend_dds_0() const { return blend_dds_0_; }
    const std::vector<char>& blend_dds_1() const { return blend_dds_1_; }

    /// Set terrain decal data for rendering.
    void set_decals(std::vector<DecalInfo> decals);
    const std::vector<DecalInfo>& decals() const { return decals_; }


    /// The map's normal maps (M212e): tiles of tile_width x tile_height
    /// texels, one a world unit, row by row across the map, each a raw DDS
    /// (DXT5: x in alpha, z in green). None for a terrain made without them
    /// (the renderer makes one from the heights).
    struct NormalMaps {
        u32 tile_width = 0, tile_height = 0;
        std::vector<std::vector<char>> tiles;
    };
    void set_normal_maps(NormalMaps maps) { normal_maps_ = std::move(maps); }
    const NormalMaps& normal_maps() const { return normal_maps_; }

    /// The map's lighting and environment (M210a): SCMP_009's until a map
    /// sets them.
    void set_lighting(const ScmapLighting& lighting, ScmapEnvironment environment) {
        lighting_ = lighting;
        environment_ = std::move(environment);
    }
    const ScmapLighting& lighting() const { return lighting_; }
    const ScmapEnvironment& environment() const { return environment_; }

    /// The map's water (M213a): its parameters, masks, and the elevation of
    /// its abyss (the depth the water map measures down to).
    void set_water(ScmapWater water, ScmapWaterMasks masks, f32 abyss_elevation) {
        water_ = std::move(water);
        water_masks_ = std::move(masks);
        water_abyss_elevation_ = abyss_elevation;
    }
    const ScmapWater& water() const { return water_; }
    const ScmapWaterMasks& water_masks() const { return water_masks_; }
    f32 water_abyss_elevation() const { return water_abyss_elevation_; }

    /// The shoreline's wave generators (M213c).
    void set_waves(std::vector<ScmapWaveGenerator> waves) { waves_ = std::move(waves); }
    const std::vector<ScmapWaveGenerator>& waves() const { return waves_; }

    /// The map's sky (M210b): its dome, horizon, decals and cirrus.
    void set_sky(ScmapSky sky) { sky_ = std::move(sky); }
    const ScmapSky& sky() const { return sky_; }

    /// What the cartographic view draws the map with: its contour bands,
    /// hypsometric colours and decal batches (Moho's defaults until a map's).
    void set_cartographic(ScmapCartographic cartographic) {
        cartographic_ = std::move(cartographic);
    }
    const ScmapCartographic& cartographic() const { return cartographic_; }
    /// The elevation the map's deep water starts at (STIMap's
    /// mWaterElevationDeep; the cartographic view's water blues change there).
    void set_water_deep_elevation(f32 elevation) { water_deep_elevation_ = elevation; }
    f32 water_deep_elevation() const { return water_deep_elevation_; }

    /// The map's terrain types, one TypeCode per map cell, row by row.
    void set_terrain_types(std::vector<u8> types);
    /// The terrain type at a world position: its TypeCode in
    /// /lua/TerrainTypes.lua. Off the map, or on a map without the layer,
    /// it is 1 ('Default').
    u8 terrain_type(f32 x, f32 z) const;
    /// Which terrain types no footprint stands on (/lua/TerrainTypes.lua's
    /// Blocking, by TypeCode: retail's Dirt09 and Lava01).
    void set_blocking_types(const std::array<bool, 256>& blocking) {
        blocking_ = blocking;
        changed_everywhere();
    }
    /// Moho's STIMap::IsBlockingTerrain: map cell (x, z) is blocked -- the
    /// map's last row and column (and beyond), or a cell of a blocking type.
    bool is_blocking_cell(i32 x, i32 z) const {
        if (x < 0 || z < 0 || static_cast<u32>(x) >= map_width() ||
            static_cast<u32>(z) >= map_height())
            return true;
        constexpr u8 kDefault = 1;
        const u8 type =
            terrain_types_.empty()
                ? kDefault
                : terrain_types_[static_cast<size_t>(z) * map_width() + static_cast<u32>(x)];
        return blocking_[type];
    }

    /// Packed 1x1 cell summary for fast map_caps() lookups when Heightmap::scale()
    /// is an exact positive power of two (all standard FA maps: scale == 1/128).
    struct CellCaps {
        u16 min_raw = 0;
        u16 max_raw = 0;
        u16 max_diff_raw = 0;
        u8 blocking = 0;
        u8 pad = 0;
    };

    /// Exact f32 fallback when Heightmap::scale() is not an exact power of two.
    struct CellCapsF32 {
        f32 lowest = 0.0f;
        f32 highest = 0.0f;
        f32 max_step = 0.0f;
        u8 blocking = 0;
    };

    /// True when the packed u16 1x1 LUT is bit-exact for this terrain's heightmap scale.
    bool has_pow2_cell_lut() const { return pow2_scale_; }
    /// Lazily-built 1x1 cell LUT (map_width() * map_height() entries), kept current across
    /// flatten(), set_flattenings(), copy_deformations_from(), set_terrain_types(), and
    /// set_blocking_types().
    const std::vector<CellCaps>& cell_caps_lut() const {
        if (!cell_lut_valid_) rebuild_cell_lut();
        return cell_lut_;
    }
    const std::vector<CellCapsF32>& cell_caps_f32_lut() const {
        if (!cell_lut_valid_) rebuild_cell_lut();
        return cell_lut_f32_;
    }

    /// Changes whenever what a footprint stands on does (the heights, the terrain types or which
    /// block): unique in the process, so a search kept with it (PrepareMoveMemo) knows when to
    /// look again. A copy keeps its source's until either changes.
    u64 stamp() const { return stamp_; }
    /// Nothing a footprint stands on has changed in grid points or cells [x0, x1) x [z0, z1)
    /// since stamp() was `since`; false when that is too far back to tell.
    bool unchanged_since(u64 since, i32 x0, i32 z0, i32 x1, i32 z1) const {
        return since == stamp_ || changes_.unchanged_since(since, x0, z0, x1, z1);
    }

private:
    static u64 next_stamp();
    void changed_everywhere() {
        stamp_ = next_stamp();
        changes_.forget_all(stamp_);
        cell_lut_valid_ = false;
        water_ratio_valid_ = false;
    }
    void rebuild_cell_lut() const;
    void update_cell_lut_rect(i32 x0, i32 z0, i32 x1, i32 z1) const;

    Heightmap heightmap_;
    std::vector<Flattening> flattenings_;
    u32 flattenings_resets_ = 0;
    f32 water_elevation_;
    bool has_water_;
    std::vector<StratumInfo> strata_;
    std::vector<char> blend_dds_0_;
    std::vector<char> blend_dds_1_;
    std::vector<DecalInfo> decals_;
    NormalMaps normal_maps_;
    std::vector<u8> terrain_types_;
    std::array<bool, 256> blocking_{};
    ScmapLighting lighting_;
    ScmapEnvironment environment_;
    ScmapWater water_;
    ScmapWaterMasks water_masks_;
    std::vector<ScmapWaveGenerator> waves_;
    f32 water_abyss_elevation_ = 0.0f;
    f32 water_deep_elevation_ = 0.0f;
    ScmapSky sky_;
    ScmapCartographic cartographic_;
    u64 stamp_ = next_stamp();
    RectChangeLog changes_{stamp_};
    bool pow2_scale_ = false;
    mutable bool cell_lut_valid_ = false;
    mutable std::vector<CellCaps> cell_lut_;
    mutable std::vector<CellCapsF32> cell_lut_f32_;
    mutable bool water_ratio_valid_ = false;
    mutable u32 water_ratio_under_ = 0;
    mutable f32 water_ratio_cached_ = 0.0f;
};

} // namespace osc::map
