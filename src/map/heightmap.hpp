#pragma once

#include "core/types.hpp"
#include "map/segment.hpp"

#include <optional>
#include <vector>

namespace osc::map {

/// Stores a heightmap grid and provides bilinear-interpolated height queries.
/// Grid dimensions are (map_width + 1) x (map_height + 1).
/// World coordinates (0..map_width, 0..map_height) map directly to grid coordinates.
class Heightmap {
public:
    Heightmap(u32 map_width, u32 map_height, f32 scale,
              std::vector<u16> raw_data);

    /// Bilinear-interpolated height at world position (x, z).
    /// Coordinates are clamped to the valid range.
    f32 get_height(f32 x, f32 z) const;

    /// Raw height at grid position (no interpolation, no bounds check).
    f32 get_height_at_grid(u32 gx, u32 gz) const {
        return static_cast<f32>(data_[gz * grid_width_ + gx]) * scale_;
    }

    /// The raw heights of grid row `gz` (no bounds check).
    const u16* raw_row(u32 gz) const {
        return data_.data() + static_cast<size_t>(gz) * grid_width_;
    }

    /// Where the line p + t * d first meets the terrain, for t in
    /// [start, end]: Moho's CHeightField::Intersection. Each grid cell is two
    /// triangles, split along its (x, z)-(x+1, z+1) diagonal. A line already
    /// under a triangle where it enters the cell meets the terrain where it
    /// entered. t is in d's units; d need not be unit length.
    std::optional<f32> intersect(f32 px, f32 py, f32 pz, f32 dx, f32 dy, f32 dz, f32 start,
                                 f32 end) const;
    std::optional<SurfaceHit> intersect(const Segment& segment) const;

    /// The grid's highest point.
    f32 max_height() const { return max_height_; }
    /// Its lowest point: the floor of Moho's CHeightField tier box. As the highest, an edit
    /// only ever moves it outward.
    f32 min_height() const { return min_height_; }

    /// STIMap::LookAheadForMaxTerrain without the water: the highest point of
    /// the CHeightField tier cell around (x, z) that the look-ahead picks.
    f32 look_ahead_max(f32 x, f32 z, f32 look_ahead) const;

    /// Moho's CHeightField::SetElevationRect.
    void set_rect(i32 x0, i32 z0, i32 x1, i32 z1, f32 elevation);
    void copy_rect(const Heightmap& from, i32 x0, i32 z0, i32 x1, i32 z1);
    void reset();

    /// The heights' digest, for the sync checksum: a sum over the grid's
    /// points of a hash of each one's place and raw height, kept as the
    /// heights change, so two grids differing anywhere differ in it (but
    /// for a 64-bit collision) and an edit costs only its points.
    u64 digest() const { return digest_; }

    u32 grid_width() const { return grid_width_; }
    u32 grid_height() const { return grid_height_; }
    u32 map_width() const { return grid_width_ - 1; }
    u32 map_height() const { return grid_height_ - 1; }
    f32 scale() const { return scale_; }

private:
    u32 grid_width_;   // map_width + 1
    u32 grid_height_;  // map_height + 1
    f32 scale_;        // raw_value * scale = world height
    std::vector<u16> data_; // row-major [gz * grid_width + gx]
    /// A rectangle's heights as set_rect found them: reset() puts them back,
    /// the last first. (A second whole grid would be 2 MB on a 20 km map.)
    struct Overwritten {
        i32 x0 = 0, z0 = 0, x1 = 0, z1 = 0;
        std::vector<u16> heights;
    };
    std::vector<Overwritten> overwritten_;
    void remember(i32 x0, i32 z0, i32 x1, i32 z1);
    f32 max_height_ = 0.0f;
    f32 min_height_ = 0.0f;
    u64 digest_ = 0;
    struct Tier {
        u32 width = 0;
        u32 height = 0;
        std::vector<u16> max;
    };
    std::vector<Tier> tiers_;

    /// The highest point of a cell of tier `tier`, 2^tier grid cells a side (0: a grid cell).
    f32 tier_max(i32 tier, i32 x, i32 z) const;
    void update_tiers(i32 x0, i32 z0, i32 x1, i32 z1);
    /// Point `index` at raw height `raw`'s share of digest_.
    static u64 point_hash(size_t index, u16 raw);
    /// digest_ from every point.
    void recompute_digest();
    /// Point `index` to raw height `raw`, keeping digest_.
    void set_point(size_t index, u16 raw) {
        digest_ += point_hash(index, raw) - point_hash(index, data_[index]);
        data_[index] = raw;
    }
};

/// The path of a shot, for CAiBrain:CheckBlockingTerrain.
enum class ShotArc { Straight, Low, High };

/// Whether the terrain stands between a and b for a shot along `arc`:
/// Moho's CAiBrain:CheckBlockingTerrain. The start is lifted 1 and the end
/// 0.5. An arc is four chords of a half-sine over the span, whose peak is a
/// quarter of the span's length times 0.5 (Low) or 2 (High).
bool terrain_blocks_shot(const Heightmap& heightmap, f32 ax, f32 ay, f32 az, f32 bx, f32 by, f32 bz,
                         ShotArc arc);

} // namespace osc::map
