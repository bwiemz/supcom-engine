#pragma once

#include "blueprints/footprint.hpp"
#include "core/types.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"

#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

namespace osc::test {

inline std::unique_ptr<map::Terrain> flat_terrain(u32 size) {
    std::vector<u16> heights(static_cast<std::size_t>(size + 1) * (size + 1), 1280);
    map::Heightmap hm(size, size, 1.0f / 128.0f, std::move(heights));
    return std::make_unique<map::Terrain>(std::move(hm), 0.0f, false);
}

inline map::Heightmap flat_heightmap(f32 ground) {
    return {256, 256, 1.0f / 128.0f,
            std::vector<u16>(257 * 257, static_cast<u16>(ground * 128.0f))};
}

inline blueprints::NamedFootprint land_class(int size, const char* name = "Land") {
    blueprints::NamedFootprint f;
    f.name = name;
    f.size_x = static_cast<u8>(size);
    f.size_z = static_cast<u8>(size);
    f.caps = blueprints::occupancy::kLand;
    f.max_water_depth = 0.05f;
    f.max_slope = 0.75f;
    return f;
}

} // namespace osc::test
