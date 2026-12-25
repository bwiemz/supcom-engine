#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/scenario_loader.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/scmap_parser.hpp"
#include "map/terrain.hpp"
#include "sim/entity_registry.hpp"
#include "sim/sim_state.hpp"
#include "support/memory_mount.hpp"
#include "vfs/virtual_file_system.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using namespace osc;
using namespace osc::map;
using Catch::Matchers::WithinAbs;

// ================================================================
// Heightmap tests
// ================================================================

TEST_CASE("Heightmap grid point queries", "[map]") {
    // 2x2 map → 3x3 grid
    // Grid:
    //   100  200  300
    //   400  500  600
    //   700  800  900
    std::vector<u16> data = {100, 200, 300, 400, 500, 600, 700, 800, 900};
    f32 scale = 1.0f; // 1:1 for easy math

    Heightmap hm(2, 2, scale, data);

    REQUIRE(hm.map_width() == 2);
    REQUIRE(hm.map_height() == 2);
    REQUIRE(hm.grid_width() == 3);
    REQUIRE(hm.grid_height() == 3);

    // Exact grid points
    CHECK_THAT(hm.get_height(0, 0), WithinAbs(100.0, 0.01));
    CHECK_THAT(hm.get_height(1, 0), WithinAbs(200.0, 0.01));
    CHECK_THAT(hm.get_height(2, 0), WithinAbs(300.0, 0.01));
    CHECK_THAT(hm.get_height(0, 1), WithinAbs(400.0, 0.01));
    CHECK_THAT(hm.get_height(1, 1), WithinAbs(500.0, 0.01));
    CHECK_THAT(hm.get_height(2, 2), WithinAbs(900.0, 0.01));
}

TEST_CASE("Heightmap bilinear interpolation", "[map]") {
    // 2x2 map → 3x3 grid, scale = 0.1
    std::vector<u16> data = {0, 100, 0, 0, 100, 0, 0, 0, 0};
    f32 scale = 0.1f;

    Heightmap hm(2, 2, scale, data);

    // Grid point (1,0) = 100 * 0.1 = 10.0
    CHECK_THAT(hm.get_height(1, 0), WithinAbs(10.0, 0.01));

    // Midpoint between (0,0)=0 and (1,0)=10 → should be 5.0
    CHECK_THAT(hm.get_height(0.5f, 0), WithinAbs(5.0, 0.01));

    // Midpoint between (1,0)=10 and (1,1)=10 → should be 10.0
    CHECK_THAT(hm.get_height(1, 0.5f), WithinAbs(10.0, 0.01));

    // Center of first cell: bilinear of (0,0)=0, (1,0)=10, (0,1)=0, (1,1)=10
    // fx=0.5, fz=0.5 → h0 = lerp(0,10,0.5)=5, h1 = lerp(0,10,0.5)=5, result=5
    CHECK_THAT(hm.get_height(0.5f, 0.5f), WithinAbs(5.0, 0.01));
}

TEST_CASE("Heightmap clamps out-of-range coordinates", "[map]") {
    std::vector<u16> data = {10, 20, 30, 40};
    Heightmap hm(1, 1, 1.0f, data); // 1x1 map → 2x2 grid

    // Negative coords should clamp to (0,0) = 10
    CHECK_THAT(hm.get_height(-5.0f, -5.0f), WithinAbs(10.0, 0.01));

    // Beyond max should clamp to (1,1) = 40
    CHECK_THAT(hm.get_height(10.0f, 10.0f), WithinAbs(40.0, 0.01));
}

TEST_CASE("Heightmap with real-world scale", "[map]") {
    // Typical SupCom scale: 1/128
    f32 scale = 1.0f / 128.0f;
    std::vector<u16> data = {0, 0, 0, 3200, 0, 0, 0, 0, 0};
    Heightmap hm(2, 2, scale, data);

    // Grid point (0,1) = 3200 / 128 = 25.0
    CHECK_THAT(hm.get_height(0, 1), WithinAbs(25.0, 0.01));
}

TEST_CASE("The map's water ratio samples as Moho's does", "[map]") {
    // A 64x64 map: Moho samples columns and rows 8..48 (6 x 6), not the
    // border. Low ground (height 0) where x <= 24, and along the far edge
    // (x >= 56), which isn't sampled; the rest at height 100.
    const u32 size = 64;
    std::vector<u16> data((size + 1) * (size + 1), 100);
    for (u32 z = 0; z <= size; ++z)
        for (u32 x = 0; x <= size; ++x)
            if (x <= 24 || x >= 56) data[z * (size + 1) + x] = 0;
    const Heightmap hm(size, size, 1.0f, data);

    CHECK_THAT(Terrain(hm, 50.0f, true).water_ratio(), WithinAbs(0.5, 1e-6)); // 3 of 6 columns
    CHECK(Terrain(hm, 50.0f, false).water_ratio() == 0.0f);                   // no water on the map
    CHECK(Terrain(hm, 150.0f, true).water_ratio() == 1.0f);                   // all of it under
    CHECK(Terrain(hm, 0.0f, true).water_ratio() == 0.0f); // level with it isn't under
    CHECK(Terrain(Heightmap(8, 8, 1.0f, std::vector<u16>(81, 0)), 50.0f, true).water_ratio() ==
          0.0f); // too small to sample

    // Cached water_ratio must stay bit-exact across flatten(), set_flattenings(), and
    // copy_deformations_from().
    Terrain t(hm, 50.0f, true);
    REQUIRE_THAT(t.water_ratio(), WithinAbs(0.5, 1e-6)); // primes cache (18 of 36 samples)
    // Raise sample (8, 8) above water -> 17 of 36
    t.flatten(7, 7, 2, 2, 100.0f);
    CHECK(t.water_ratio() == Terrain(t.heightmap(), 50.0f, true).water_ratio());
    CHECK_THAT(t.water_ratio(), WithinAbs(17.0 / 36.0, 1e-6));
    // Flatten between sample points (no 8*i, 8*k hit) -> unchanged
    t.flatten(1, 1, 3, 3, 0.0f);
    CHECK(t.water_ratio() == Terrain(t.heightmap(), 50.0f, true).water_ratio());
    // Lower dry samples (32, 8) and (32, 16) below water -> 19 of 36
    t.flatten(32, 8, 1, 9, 0.0f);
    CHECK(t.water_ratio() == Terrain(t.heightmap(), 50.0f, true).water_ratio());
    CHECK_THAT(t.water_ratio(), WithinAbs(19.0 / 36.0, 1e-6));
    // Clearing flattenings restores the original ratio
    t.set_flattenings({});
    CHECK(t.water_ratio() == Terrain(hm, 50.0f, true).water_ratio());
    CHECK_THAT(t.water_ratio(), WithinAbs(0.5, 1e-6));
}

namespace {
/// A size x size map at `height`, with the given grid points changed.
Heightmap grid(u32 size, u16 height, std::initializer_list<std::array<u32, 3>> points = {}) {
    std::vector<u16> data((size + 1) * (size + 1), height);
    for (const auto& [x, z, h] : points) data[z * (size + 1) + x] = static_cast<u16>(h);
    return Heightmap(size, size, 1.0f, std::move(data));
}
} // namespace

TEST_CASE("A line meets the heightfield where Moho's intersection does", "[map]") {
    const Heightmap flat = grid(32, 10);
    CHECK(flat.max_height() == 10.0f);

    // Down through y = 10 halfway along; above it all the way; from under it.
    auto hit = flat.intersect(5, 20, 5, 15, -20, 15, 0.0f, 1.0f);
    REQUIRE(hit);
    CHECK_THAT(*hit, WithinAbs(0.5, 1e-5));
    CHECK_FALSE(flat.intersect(5, 30, 5, 15, -10, 15, 0.0f, 1.0f));
    hit = flat.intersect(5, 5, 5, 1, 0, 0, 0.0f, 10.0f);
    REQUIRE(hit);
    CHECK(*hit == 0.0f); // under the terrain where it starts

    // Past the far end of [start, end], or off the grid: no hit.
    CHECK_FALSE(flat.intersect(5, 20, 5, 15, -20, 15, 0.0f, 0.4f));
    CHECK_FALSE(flat.intersect(-10, 5, 5, 0, 0, 1, 0.0f, 10.0f));

    // Straight down.
    hit = flat.intersect(10.5f, 50, 10.5f, 0, -1, 0, 0.0f, 100.0f);
    REQUIRE(hit);
    CHECK_THAT(*hit, WithinAbs(40.0, 1e-4));

    // Each cell is two triangles, split along its (x, z)-(x+1, z+1) diagonal.
    // Raising the corner (6, 5) raises only the cell's upper triangle, the
    // plane y = 100 (x - z): along z = 5.2 it reaches y = 5 at x = 5.25.
    const Heightmap corner = grid(16, 0, {{6, 5, 100}});
    hit = corner.intersect(0, 5, 5.2f, 1, 0, 0, 0.0f, 16.0f);
    REQUIRE(hit);
    CHECK_THAT(*hit, WithinAbs(5.25, 1e-4));
    // Along the diagonal itself the ground is flat (bilinear would rise to 25).
    CHECK_FALSE(corner.intersect(5.1f, 1, 5.1f, 1, 0, 1, 0.0f, 0.8f));
    // Wholly in the upper triangle: y = 50 at x = 5.7, 0.2 along.
    hit = corner.intersect(5.5f, 50, 5.2f, 1, 0, 0, 0.0f, 10.0f);
    REQUIRE(hit);
    CHECK_THAT(*hit, WithinAbs(0.2, 1e-4));
    // A dip at (6, 5) on ground at 50: the upper triangle's plane, carried into
    // the lower one, would rise above y = 55 there; the lower one is flat.
    const Heightmap dip = grid(16, 50, {{6, 5, 0}});
    CHECK_FALSE(dip.intersect(0, 55, 5.6f, 1, 0, 0, 0.0f, 5.4f));

    // A line at 3:1 across cells, one axis at a time. With (10, 7) raised to
    // 100, cell (9, 6)'s lower triangle is y = 100 (x - 9): the line
    // (1, 5, 4.2) + t (3, 0, 1) meets y = 5 there at x = 9.05, t = 8.05 / 3.
    const Heightmap spike = grid(32, 0, {{10, 7, 100}});
    hit = spike.intersect(1, 5, 4.2f, 3, 0, 1, 0.0f, 4.0f);
    REQUIRE(hit);
    CHECK_THAT(*hit, WithinAbs(8.05 / 3.0, 1e-4));
    // The same line passes (10, 9)'s cells by: it is in row 7 there.
    CHECK_FALSE(grid(32, 0, {{10, 9, 100}}).intersect(1, 5, 4.2f, 3, 0, 1, 0.0f, 4.0f));

    // Non-finite input meets nothing.
    CHECK_FALSE(flat.intersect(5, std::numeric_limits<f32>::quiet_NaN(), 5, 1, 0, 0, 0.0f, 10.0f));
}

TEST_CASE("A line over the ground along its cells' diagonal meets nothing", "[map]") {
    const Heightmap flat = grid(64, 10, {{60, 3, 200}});
    const f32 k = std::sqrt(0.5f);
    CHECK_FALSE(flat.intersect(1.5f, 11, 14.5f, k, 0, k, 0.0f, 40.0f));
    CHECK_FALSE(flat.intersect(4, 11, 2, -k, 0, -k, 0.0f, 40.0f));
    CHECK_FALSE(terrain_blocks_shot(flat, 1.5f, 10, 14.5f, 21.5f, 10.5f, 34.5f, ShotArc::Straight));
}

TEST_CASE("A line exactly along a line of the grid leaves cells out, as Moho's walk does",
          "[map]") {
    const Heightmap post = grid(32, 0, {{5, 8, 100}});
    CHECK_FALSE(post.intersect(0.5f, 5, 8, 1, 0, 0, 0.0f, 24.0f));
    CHECK(post.intersect(0.5f, 5, 8.25f, 1, 0, 0, 0.0f, 24.0f));
}

namespace {

// Moho's triangle test in every cell a line crosses, one after another. `top` is the grid's
// highest point.
std::optional<f32> intersect_reference_1x1(const Heightmap& hm, f32 top, f32 px, f32 py, f32 pz,
                                           f32 dx, f32 dy, f32 dz, f32 start, f32 end) {
    for (const f32 v : {px, py, pz, dx, dy, dz, start, end})
        if (!std::isfinite(v)) return std::nullopt;
    struct Pt {
        f32 x, y, z;
    };
    const auto along = [](const Pt& p, const Pt& d, f32 t) -> Pt {
        return {p.x + d.x * t, p.y + d.y * t, p.z + d.z * t};
    };
    const auto dot = [](const Pt& a, const Pt& b) -> f32 {
        return (a.z * b.z + a.y * b.y) + a.x * b.x;
    };
    const Pt pos{px, py, pz};
    const Pt dir{dx, dy, dz};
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
    if (!clip(px, dx, static_cast<f32>(hm.grid_width() - 1)) ||
        !clip(pz, dz, static_cast<f32>(hm.grid_height() - 1)))
        return std::nullopt;
    if (dy != 0.0f) {
        const f32 t = (top - py) / dy;
        if (dy >= 0.0f) {
            if (t <= end) end = t;
        } else if (t > start) {
            start = t;
        }
    }
    if (end < start) return std::nullopt;
    if (dx == 0.0f && dz == 0.0f) {
        const f32 t = (hm.get_height(px, pz) - py) / dy;
        if (t >= start && end >= t) return t;
        return std::nullopt;
    }
    const auto triangle = [&](bool upper, i32 x, i32 z, const Pt& p1, const Pt& p2,
                              f32 from) -> std::optional<f32> {
        const auto ux = static_cast<u32>(x);
        const auto uz = static_cast<u32>(z);
        const f32 y00 = hm.get_height_at_grid(ux, uz);
        const f32 y11 = hm.get_height_at_grid(ux + 1, uz + 1);
        Pt normal{};
        if (upper) {
            const f32 y10 = hm.get_height_at_grid(ux + 1, uz);
            normal = {y00 - y10, 1.0f, y10 - y11};
        } else {
            const f32 y01 = hm.get_height_at_grid(ux, uz + 1);
            normal = {y01 - y11, 1.0f, y00 - y01};
        }
        const f32 inv_len =
            1.0f / std::sqrt((normal.x * normal.x + normal.y * normal.y) + normal.z * normal.z);
        normal = {normal.x * inv_len, normal.y * inv_len, normal.z * inv_len};
        const f32 plane =
            (normal.z * static_cast<f32>(z) + normal.x * static_cast<f32>(x)) + normal.y * y00;
        if (dot(p1, normal) - plane < 0.0f) return from;
        if (!(dot(p2, normal) - plane < 0.0f)) {
            return std::nullopt;
        }
        return -((dot(pos, normal) - plane) / dot(dir, normal));
    };
    const auto cell = [&](i32 x, i32 z, f32 t0, f32 t1) -> std::optional<f32> {
        const Pt p_start = along(pos, dir, t0);
        const Pt p_end = along(pos, dir, t1);
        const auto diag = static_cast<f32>(x - z);
        const f32 start_diag = p_start.x - p_start.z;
        const f32 end_diag = p_end.x - p_end.z;
        const auto split = [&] {
            return along(pos, dir, (diag - (pos.x - pos.z)) / (dir.x - dir.z));
        };
        if (diag <= start_diag) {
            if (end_diag < diag) {
                const Pt s = split();
                if (auto hit = triangle(true, x, z, p_start, s, t0)) return hit;
                return triangle(false, x, z, s, p_end, t0);
            }
            return triangle(true, x, z, p_start, p_end, t0);
        }
        if (diag <= end_diag) {
            const Pt s = split();
            if (auto hit = triangle(false, x, z, p_start, s, t0)) return hit;
            return triangle(true, x, z, s, p_end, t0);
        }
        return triangle(false, x, z, p_start, p_end, t0);
    };
    const Pt first = along(pos, dir, start);
    auto x = static_cast<i32>(std::floor(first.x));
    auto z = static_cast<i32>(std::floor(first.z));
    const i32 step_x = dx > 0.0f ? 1 : (dx < 0.0f ? -1 : 0);
    const i32 step_z = dz > 0.0f ? 1 : (dz < 0.0f ? -1 : 0);
    const auto next_x = [&] {
        return step_x == 0 ? end : (static_cast<f32>(step_x > 0 ? x + 1 : x) - px) / dx;
    };
    const auto next_z = [&] {
        return step_z == 0 ? end : (static_cast<f32>(step_z > 0 ? z + 1 : z) - pz) / dz;
    };
    const auto last_x = static_cast<i32>(hm.grid_width()) - 1;
    const auto last_z = static_cast<i32>(hm.grid_height()) - 1;
    f32 t = start;
    while (true) {
        const f32 tx = next_x();
        const f32 tz = next_z();
        const f32 exit_t = std::min(tx, tz);
        const bool last = exit_t >= end;
        const f32 t1 = last ? end : exit_t;
        if (x >= 0 && x < last_x && z >= 0 && z < last_z) {
            if (auto hit = cell(x, z, t, t1)) return hit;
        }
        if (last) return std::nullopt;
        t = t1;
        if (tx <= tz) x += step_x;
        else z += step_z;
    }
}

} // namespace

TEST_CASE("Hierarchical Heightmap::intersect matches 1x1 DDA bit-for-bit across randomized rays "
          "and odd map sizes",
          "[map]") {
    u64 rng = 0xfeedfacecafebeefull;
    const auto next_u32 = [&] {
        rng = rng * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<u32>(rng >> 32);
    };
    const auto next_f = [&](f32 lo, f32 hi) {
        return lo + (static_cast<f32>(next_u32() & 0xFFFFFFu) / static_cast<f32>(0x1000000u)) *
                        (hi - lo);
    };

    struct MapSpec {
        u32 w, h;
        f32 scale;
        bool cliffs;
        u32 rays;
    };
    const std::vector<MapSpec> specs = {
        {64, 64, 1.0f / 128.0f, false, 4000}, // realistic rolling hills + spikes
        {64, 64, 1.0f, true, 3000},           // extreme cliffs up to 65535
        {1, 1, 1.0f, false, 500},             // minimal odd map
        {3, 5, 0.25f, false, 1500},           // odd small non-power-of-two (edge cells!)
        {7, 7, 1.0f / 128.0f, false, 1500},   // odd square (rightmost col / bottom row uncovered)
        {13, 19, 1.0f / 64.0f, false, 2000},  // odd rectangular
        {37, 29, 1.0f / 128.0f, false, 2500}, // larger odd rectangular
        {64, 16, 1.0f / 128.0f, false, 2000}, // wide power-of-two rectangular
    };

    for (const MapSpec& sp : specs) {
        std::vector<u16> heights(static_cast<size_t>(sp.w + 1) * (sp.h + 1), 0);
        for (u32 z = 0; z <= sp.h; ++z) {
            for (u32 x = 0; x <= sp.w; ++x) {
                u16 v = 0;
                if (sp.cliffs) {
                    v = (next_u32() % 5 == 0) ? static_cast<u16>(next_u32() & 0xFFFFu)
                                              : static_cast<u16>(next_u32() % 64);
                } else {
                    const f32 hill = 1600.0f + 900.0f * std::sin(static_cast<f32>(x) * 0.23f) *
                                                   std::cos(static_cast<f32>(z) * 0.19f);
                    // Put spikes on the rightmost column & bottom row too (odd-map coverage test).
                    const bool edge_spike = (x == sp.w || z == sp.h) && ((x + z) % 3 == 0);
                    v = edge_spike ? 6000 : static_cast<u16>(std::clamp(hill, 0.0f, 65535.0f));
                }
                heights[static_cast<size_t>(z) * (sp.w + 1) + x] = v;
            }
        }
        Heightmap hm(sp.w, sp.h, sp.scale, std::move(heights));

        const auto fuzz_rays = [&](u32 count) {
            const f32 fw = static_cast<f32>(sp.w);
            const f32 fh = static_cast<f32>(sp.h);
            const f32 mh = std::max(hm.max_height(), 1.0f);
            f32 top = 0.0f;
            for (u32 z = 0; z <= sp.h; ++z) {
                for (u32 x = 0; x <= sp.w; ++x) {
                    top = std::max(top, hm.get_height_at_grid(x, z));
                }
            }
            for (u32 i = 0; i < count; ++i) {
                const u32 mode = i % 10;
                f32 px = next_f(-4.0f, fw + 4.0f);
                f32 pz = next_f(-4.0f, fh + 4.0f);
                f32 py = next_f(-5.0f, mh * 1.4f);
                f32 dx = next_f(-1.0f, 1.0f);
                f32 dy = next_f(-0.8f, 0.8f);
                f32 dz = next_f(-1.0f, 1.0f);
                f32 start = next_f(0.0f, 2.0f);
                f32 end = start + next_f(0.1f, std::max(fw, fh) * 1.8f);

                if (mode == 0) {
                    dy = 0.0f; // strictly horizontal grazing ray
                } else if (mode == 1) {
                    dx = 0.0f; // axis-aligned along z
                } else if (mode == 2) {
                    dz = 0.0f; // axis-aligned along x
                } else if (mode == 3) {
                    // Exact diagonal hitting integer block corners (tx == tz tie-breaking!)
                    px = std::floor(next_f(0.0f, fw));
                    pz = std::floor(next_f(0.0f, fh));
                    dx = (i & 16u) ? 1.0f : -1.0f;
                    dz = (i & 32u) ? 1.0f : -1.0f;
                    dy = next_f(-0.2f, 0.2f);
                    start = 0.0f;
                } else if (mode == 4) {
                    // Steep downward shot from high above terrain (max tier skipping)
                    py = mh + next_f(5.0f, 40.0f);
                    dy = next_f(-1.5f, -0.05f);
                } else if (mode == 5) {
                    // Upward ray starting near/below terrain
                    py = next_f(0.0f, mh);
                    dy = next_f(0.01f, 1.0f);
                } else if (mode == 6) {
                    // Grazing right above the rightmost/bottom edge cells (odd map trap)
                    px = fw - next_f(0.0f, 1.5f);
                    pz = next_f(0.0f, fh);
                    dx = next_f(-0.05f, 0.05f);
                    dz = (i & 16u) ? 1.0f : -1.0f;
                    py = mh * next_f(0.4f, 1.05f);
                    dy = next_f(-0.1f, 0.1f);
                } else if (mode == 7) {
                    // Anti-diagonal hitting exact block corners (btx == btz with pyramid skip on!)
                    px = std::floor(next_f(0.0f, fw));
                    pz = std::floor(next_f(0.0f, fh));
                    dx = (i & 16u) ? 1.0f : -1.0f;
                    dz = -dx;
                    dy = next_f(-0.2f, 0.2f);
                    start = 0.0f;
                }

                const auto got = hm.intersect(px, py, pz, dx, dy, dz, start, end);
                const auto ref =
                    intersect_reference_1x1(hm, top, px, py, pz, dx, dy, dz, start, end);
                INFO("map=" << sp.w << "x" << sp.h << " scale=" << sp.scale << " cliffs="
                            << sp.cliffs << " max_h=" << hm.max_height() << " ray=" << i
                            << " mode=" << mode << " p=(" << px << "," << py << "," << pz << ") d=("
                            << dx << "," << dy << "," << dz << ") [" << start << "," << end
                            << "] ref=" << (ref ? *ref : -1.0f) << " got=" << (got ? *got : -1.0f));
                REQUIRE(got.has_value() == ref.has_value());
                if (got) {
                    REQUIRE(std::bit_cast<u32>(*got) == std::bit_cast<u32>(*ref));
                }
            }
        };

        fuzz_rays(sp.rays);

        // Also deform terrain via set_rect() (updates tiers_) and reset(), then re-fuzz!
        if (sp.w >= 7 && sp.h >= 7) {
            hm.set_rect(2, 2, static_cast<i32>(sp.w) - 1, static_cast<i32>(sp.h) - 1,
                        hm.max_height() * 0.25f);
            fuzz_rays(400);
            hm.reset();
            fuzz_rays(400);
        }
    }
}

TEST_CASE("Terrain blocks a shot as CheckBlockingTerrain says", "[map]") {
    // A ridge 12 high along x = 30 on flat ground.
    std::vector<u16> data(65 * 65, 0);
    for (u32 z = 0; z <= 64; ++z) data[z * 65 + 30] = 12;
    const Heightmap ridge(64, 64, 1.0f, std::move(data));

    // Straight and low shots across it are blocked; a high arc (its peak 20
    // over the line) clears it; on flat ground nothing is.
    CHECK(terrain_blocks_shot(ridge, 10, 0, 32.5f, 50, 0, 32.5f, ShotArc::Straight));
    CHECK(terrain_blocks_shot(ridge, 10, 0, 32.5f, 50, 0, 32.5f, ShotArc::Low));
    CHECK_FALSE(terrain_blocks_shot(ridge, 10, 0, 32.5f, 50, 0, 32.5f, ShotArc::High));
    const Heightmap flat = grid(64, 0);
    CHECK_FALSE(terrain_blocks_shot(flat, 10, 0, 32.5f, 50, 0, 32.5f, ShotArc::Straight));
    CHECK_FALSE(terrain_blocks_shot(flat, 10, 0, 32.5f, 50, 0, 32.5f, ShotArc::Low));

    // The start is lifted 1 and the end 0.5 above what is given.
    const Heightmap raised = grid(64, 10);
    CHECK_FALSE(terrain_blocks_shot(raised, 10, 9.2f, 32.5f, 50, 9.6f, 32.5f, ShotArc::Straight));
    CHECK(terrain_blocks_shot(raised, 10, 8.5f, 32.5f, 50, 9.6f, 32.5f, ShotArc::Straight));
    CHECK(terrain_blocks_shot(raised, 10, 9.2f, 32.5f, 50, 9.0f, 32.5f, ShotArc::Straight));

    // A shot of no length (once lifted) is never blocked, even underground.
    CHECK_FALSE(terrain_blocks_shot(raised, 10, -50, 32, 10, -49.5f, 32, ShotArc::Straight));
}

// ================================================================
// SCMAP parser tests
// ================================================================

namespace {
/// Build a minimal synthetic .scmap file for testing.
/// With `waves`, the water block follows the elevations (whether the water
/// is on or not, as in retail's maps), its generators written at `version`'s
/// layout; the file ends there.
std::vector<u8> build_test_scmap(u32 map_w, u32 map_h, f32 height_scale,
                                 const std::vector<u16>& heights, bool has_water = false,
                                 f32 water_elev = 0.0f,
                                 const std::vector<ScmapWaveGenerator>* waves = nullptr,
                                 i32 version = 56) {
    std::vector<u8> buf;
    auto write_u8 = [&](u8 v) { buf.push_back(v); };
    auto write_i16 = [&](i16 v) {
        buf.push_back(static_cast<u8>(v & 0xFF));
        buf.push_back(static_cast<u8>((v >> 8) & 0xFF));
    };
    auto write_i32 = [&](i32 v) {
        u32 uv;
        std::memcpy(&uv, &v, 4);
        buf.push_back(static_cast<u8>(uv & 0xFF));
        buf.push_back(static_cast<u8>((uv >> 8) & 0xFF));
        buf.push_back(static_cast<u8>((uv >> 16) & 0xFF));
        buf.push_back(static_cast<u8>((uv >> 24) & 0xFF));
    };
    auto write_f32 = [&](f32 v) {
        u32 uv;
        std::memcpy(&uv, &v, 4);
        write_i32(static_cast<i32>(uv));
    };
    auto write_cstring = [&](const char* s) {
        while (*s) buf.push_back(static_cast<u8>(*s++));
        buf.push_back(0);
    };

    // Magic
    buf.push_back('M'); buf.push_back('a'); buf.push_back('p'); buf.push_back(0x1a);

    // Version major
    write_i32(2);

    // Unknown x2
    write_i32(0);
    write_i32(0);

    // Scaled dimensions
    write_f32(static_cast<f32>(map_w));
    write_f32(static_cast<f32>(map_h));

    // Unknown int32 + int16
    write_i32(0);
    write_i16(0);

    // Preview image (empty)
    write_i32(0);

    // Version minor
    write_i32(version);

    // Dimensions
    write_i32(static_cast<i32>(map_w));
    write_i32(static_cast<i32>(map_h));

    // Height scale
    write_f32(height_scale);

    // Heightmap data
    for (auto h : heights) {
        write_i16(h);
    }

    // Flag byte + shader/env strings + cubemap count
    if (version >= 54) {
        write_u8(0); // unknown flag byte
    }
    write_cstring("TTerrainXP");        // terrain shader
    write_cstring("/textures/bg.dds");  // background texture
    write_cstring("/textures/sky.dds"); // sky cubemap
    if (version >= 55) {
        write_i32(1); // env cubemaps
        write_cstring("<default>");
    }
    write_cstring("/textures/envcube.dds");

    // 23 lighting floats, each distinct: 1.0, 1.1, ... 3.2
    for (int i = 0; i < 23; i++) {
        write_f32(1.0f + 0.1f * static_cast<f32>(i));
    }

    // Water: the flag, then the elevations either way (-10000 on a dry map)
    write_u8(has_water ? 1 : 0);
    write_f32(has_water ? water_elev : -10000.0f);
    write_f32(has_water ? water_elev - 5.0f : -10000.0f);  // deep
    write_f32(has_water ? water_elev - 10.0f : -10000.0f); // abyss
    if (!waves) return buf;

    // The water's properties: 20 floats, two textures, four repeats, four
    // normal layers
    for (int i = 0; i < 20; i++) write_f32(0.5f);
    write_cstring("/textures/cube.dds");
    write_cstring("/textures/ramp.dds");
    for (int i = 0; i < 4; i++) write_f32(0.01f);
    for (int i = 0; i < 4; i++) {
        write_f32(0.1f);
        write_f32(0.2f);
        write_cstring("/textures/waves.dds");
    }
    write_i32(static_cast<i32>(waves->size()));
    for (const ScmapWaveGenerator& g : *waves) {
        write_cstring(g.texture.c_str());
        write_cstring(g.ramp.c_str());
        for (f32 v : g.position) write_f32(v);
        write_f32(g.angle);
        for (f32 v : g.direction) write_f32(v);
        for (f32 v : g.lifetime) write_f32(v);
        for (f32 v : g.interval) write_f32(v);
        write_f32(g.begin_size);
        write_f32(g.end_size);
        if (version > 51) {
            write_f32(g.frame_count);
            for (f32 v : g.frame_rate) write_f32(v);
            write_f32(g.strip_count);
        }
    }
    return buf;
}
} // namespace

TEST_CASE("SCMAP parser extracts heightmap", "[map]") {
    // 4x4 map → 5x5 grid = 25 samples
    u32 w = 4, h = 4;
    std::vector<u16> heights;
    for (u32 z = 0; z <= h; z++) {
        for (u32 x = 0; x <= w; x++) {
            heights.push_back(static_cast<i16>((z * (w + 1) + x) * 100));
        }
    }

    auto scmap = build_test_scmap(w, h, 1.0f / 128.0f, heights);
    auto result = parse_scmap(scmap);

    REQUIRE(result.ok());
    auto& data = result.value();
    CHECK(data.map_width == 4);
    CHECK(data.map_height == 4);
    CHECK(data.heightmap.size() == 25);
    CHECK(data.height_scale == 1.0f / 128.0f);
    CHECK(data.version_minor == 56);

    // First sample should be 0
    CHECK(data.heightmap[0] == 0);
    // Last sample: (4*5+4)*100 = 2400
    CHECK(data.heightmap[24] == 2400);
}

TEST_CASE("SCMAP parser extracts water data", "[map]") {
    u32 w = 2, h = 2;
    std::vector<u16> heights(9, 100);

    auto scmap = build_test_scmap(w, h, 1.0f, heights, true, 25.0f);
    auto result = parse_scmap(scmap);

    REQUIRE(result.ok());
    auto& data = result.value();
    CHECK(data.has_water == true);
    CHECK_THAT(data.water_elevation, WithinAbs(25.0, 0.01));
}

TEST_CASE("SCMAP parser reads the map's lighting and environment (M210a)", "[map]") {
    std::vector<u16> heights(9, 100);
    auto result = parse_scmap(build_test_scmap(2, 2, 1.0f, heights, true, 25.0f));
    REQUIRE(result.ok());
    const auto& d = result.value();
    CHECK(d.environment.terrain_shader == "TTerrainXP");
    CHECK(d.environment.background == "/textures/bg.dds");
    CHECK(d.environment.sky_cubemap == "/textures/sky.dds");
    REQUIRE(d.environment.cubemaps.size() == 1);
    CHECK(d.environment.cubemaps[0].first == "<default>");
    CHECK(d.environment.cubemaps[0].second == "/textures/envcube.dds");
    // The 23 floats in order: multiplier, sun direction, ambience, sun
    // colour, shadow fill, specular (4), bloom, fog colour, start, end.
    const auto& l = d.lighting;
    const auto at = [](int i) { return 1.0 + 0.1 * i; };
    CHECK_THAT(l.multiplier, WithinAbs(at(0), 1e-5));
    CHECK_THAT(l.sun_direction[0], WithinAbs(at(1), 1e-5));
    CHECK_THAT(l.sun_direction[2], WithinAbs(at(3), 1e-5));
    CHECK_THAT(l.sun_ambience[0], WithinAbs(at(4), 1e-5));
    CHECK_THAT(l.sun_color[0], WithinAbs(at(7), 1e-5));
    CHECK_THAT(l.shadow_fill[2], WithinAbs(at(12), 1e-5));
    CHECK_THAT(l.specular[0], WithinAbs(at(13), 1e-5));
    CHECK_THAT(l.specular[3], WithinAbs(at(16), 1e-5));
    CHECK_THAT(l.bloom, WithinAbs(at(17), 1e-5));
    CHECK_THAT(l.fog_color[0], WithinAbs(at(18), 1e-5));
    CHECK_THAT(l.fog_start, WithinAbs(at(21), 1e-5));
    CHECK_THAT(l.fog_end, WithinAbs(at(22), 1e-5));
    // What follows still parses: the water after the block.
    CHECK(d.has_water);
    CHECK_THAT(d.water_elevation, WithinAbs(25.0, 0.01));
}

namespace {
ScmapWaveGenerator sample_wave(f32 x) {
    ScmapWaveGenerator g;
    g.texture = "/env/common/decals/shoreline/turbulance02_albedo.dds";
    g.ramp = "/env/common/decals/shoreline/waveramptest.dds";
    g.position[0] = x;
    g.position[1] = 17.5f;
    g.position[2] = 40.0f;
    g.angle = 1.25f;
    g.direction[0] = 0.1f;
    g.direction[2] = -0.2f;
    g.lifetime[0] = 30.0f;
    g.lifetime[1] = 45.0f;
    g.interval[0] = 2.0f;
    g.interval[1] = 5.0f;
    g.begin_size = 3.0f;
    g.end_size = 6.0f;
    g.frame_count = 4.0f;
    g.frame_rate[0] = 0.5f;
    g.frame_rate[1] = 0.75f;
    g.strip_count = 3.0f;
    return g;
}
} // namespace

TEST_CASE("SCMAP parser reads the water's wave generators (M213c)", "[map]") {
    const std::vector<ScmapWaveGenerator> waves = {sample_wave(10.0f), sample_wave(20.0f)};
    std::vector<u16> heights(9, 100);
    auto result = parse_scmap(build_test_scmap(2, 2, 1.0f, heights, true, 25.0f, &waves));
    REQUIRE(result.ok());
    const auto& d = result.value();
    REQUIRE(d.waves.size() == 2);
    const ScmapWaveGenerator& g = d.waves[1];
    CHECK(g.texture == waves[1].texture);
    CHECK(g.ramp == waves[1].ramp);
    CHECK(g.position[0] == 20.0f);
    CHECK(g.position[1] == 17.5f);
    CHECK(g.position[2] == 40.0f);
    CHECK(g.angle == 1.25f);
    CHECK(g.direction[0] == 0.1f);
    CHECK(g.direction[2] == -0.2f);
    CHECK(g.lifetime[0] == 30.0f);
    CHECK(g.lifetime[1] == 45.0f);
    CHECK(g.interval[0] == 2.0f);
    CHECK(g.interval[1] == 5.0f);
    CHECK(g.begin_size == 3.0f);
    CHECK(g.end_size == 6.0f);
    CHECK(g.frame_count == 4.0f);
    CHECK(g.frame_rate[0] == 0.5f);
    CHECK(g.frame_rate[1] == 0.75f);
    CHECK(g.strip_count == 3.0f);
    // The file ends after them: read short, not whole
    CHECK_FALSE(d.read_whole);
}

TEST_CASE("A map before v52 has no wave frames: Moho's defaults", "[map]") {
    const std::vector<ScmapWaveGenerator> waves = {sample_wave(10.0f), sample_wave(20.0f)};
    std::vector<u16> heights(9, 100);
    auto result = parse_scmap(build_test_scmap(2, 2, 1.0f, heights, true, 25.0f, &waves, 51));
    REQUIRE(result.ok());
    const auto& d = result.value();
    REQUIRE(d.waves.size() == 2);
    // Each read in step: the first's strings and defaults, the second's
    // strings and fields
    CHECK(d.waves[0].frame_count == 1.0f);
    CHECK(d.waves[0].strip_count == 1.0f);
    CHECK(d.waves[1].texture == waves[1].texture);
    CHECK(d.waves[1].ramp == waves[1].ramp);
    CHECK(d.waves[1].position[0] == 20.0f);
    CHECK(d.waves[1].end_size == 6.0f);
    CHECK(d.waves[1].frame_count == 1.0f);
    CHECK(d.waves[1].frame_rate[0] == 1.0f);
    CHECK(d.waves[1].frame_rate[1] == 0.0f);
    CHECK(d.waves[1].strip_count == 1.0f);
}

TEST_CASE("A dry map's water block is read all the same", "[map]") {
    // Retail's dry maps (water flag off) still hold the elevations, the
    // water's properties and its waves: the parser had skipped them and read
    // everything after from the wrong place
    const std::vector<ScmapWaveGenerator> waves = {sample_wave(10.0f)};
    std::vector<u16> heights(9, 100);
    auto result = parse_scmap(build_test_scmap(2, 2, 1.0f, heights, false, 0.0f, &waves));
    REQUIRE(result.ok());
    const auto& d = result.value();
    CHECK_FALSE(d.has_water);
    CHECK(d.water_elevation == 0.0f); // the -10000 isn't kept
    REQUIRE(d.waves.size() == 1);
    CHECK(d.waves[0].texture == waves[0].texture);
    CHECK(d.waves[0].strip_count == 3.0f);
}

TEST_CASE("A wave count the file can't hold is refused", "[map]") {
    std::vector<ScmapWaveGenerator> waves = {sample_wave(10.0f)};
    std::vector<u16> heights(9, 100);
    std::vector<u8> bytes = build_test_scmap(2, 2, 1.0f, heights, true, 25.0f, &waves);
    // The count sits before the one generator's two strings and 17 floats
    const size_t record = waves[0].texture.size() + 1 + waves[0].ramp.size() + 1 + 17 * 4;
    const size_t at = bytes.size() - record - 4;
    const u32 huge = 20000000;
    std::memcpy(bytes.data() + at, &huge, 4);
    auto result = parse_scmap(bytes);
    REQUIRE(result.ok()); // the header still loads
    CHECK(result.value().waves.empty());
}

namespace {
struct MapContents {
    u32 decals = 0;
    u32 groups = 0;
    u32 entries = 0; ///< in each group
    u32 props = 1;
    i32 version = 56;
    f32 prop_scale = 0;
    std::string prop_id = {};
};

std::vector<u8> map_with(const MapContents& c) {
    const std::vector<ScmapWaveGenerator> waves;
    std::vector<u8> buf =
        build_test_scmap(2, 2, 1.0f, std::vector<u16>(9, 100), true, 25.0f, &waves, c.version);
    const auto words = [&](size_t n, u32 value = 0) {
        for (size_t i = 0; i < n; ++i) {
            for (int shift = 0; shift < 32; shift += 8) {
                buf.push_back(static_cast<u8>(value >> shift));
            }
        }
    };
    const auto bytes = [&](size_t n) { buf.insert(buf.end(), n, u8{0}); };
    const auto text = [&](const std::string& t) {
        buf.insert(buf.end(), t.begin(), t.end());
        buf.push_back(0);
    };
    const auto blob = [&](const std::string& t) {
        words(1, static_cast<u32>(t.size()));
        buf.insert(buf.end(), t.begin(), t.end());
    };
    if (c.version >= 56) {
        words(6);
    }
    if (c.version >= 57) {
        words(1);
    }
    if (c.version >= 54) {
        for (const std::string kind : {"albedo", "normal"}) {
            for (int i = 0; i < (kind == "albedo" ? 10 : 9); ++i) {
                text(kind + std::to_string(i));
                words(1);
            }
        }
    } else {
        text("tiles");
        words(1, 6);
        for (const char* i : {"0", "1", "2", "3", "4", "9"}) {
            text(std::string("albedo") + i);
            text(std::string("normal") + i);
            words(2);
        }
    }
    words(2);
    words(1, c.decals);
    words(c.decals * size_t{17});
    words(1, c.groups);
    for (u32 i = 0; i < c.groups; ++i) {
        words(1, i);
        bytes(1);
        words(1, c.entries);
        words(c.entries);
    }
    words(3); // no normal maps
    if (c.version >= 54) {
        blob("low");
        blob("high");
    } else {
        words(1, 1);
        blob("low");
    }
    words(1, 1);
    blob("water");
    bytes(3 + 4); // the water masks and the terrain types
    if (c.version < 53) {
        text("album");
        text("normal");
    }
    words(1, c.props);
    for (u32 i = 0; i < c.props; ++i) {
        text(c.prop_id);
        words(12);
        words(3, std::bit_cast<u32>(c.prop_scale));
    }
    return buf;
}
} // namespace

TEST_CASE("SCMAP parser reads a map however much stands on it", "[map]") {
    const MapContents c =
        GENERATE(MapContents{}, MapContents{.props = 100001}, MapContents{.decals = 100001},
                 MapContents{.groups = 10001}, MapContents{.groups = 1, .entries = 100001});
    CAPTURE(c.decals, c.groups, c.entries, c.props);
    const auto result = parse_scmap(map_with(c));
    REQUIRE(result.ok());
    CHECK(result.value().props.size() == c.props);
    CHECK(result.value().decals.size() == c.decals);
    CHECK(result.value().read_whole);
}

TEST_CASE("SCMAP parser reads every version's layout", "[map]") {
    const i32 version = GENERATE(range(51, 58));
    CAPTURE(version);
    const auto result = parse_scmap(map_with({.version = version}));
    REQUIRE(result.ok());
    const ScmapData& d = result.value();
    CHECK(d.read_whole);
    CHECK(d.props.size() == 1);
    CHECK(d.environment.terrain_shader == "TTerrainXP");
    REQUIRE(d.environment.cubemaps.size() == 1);
    CHECK(d.environment.cubemaps[0].first == "<default>");
    CHECK(d.environment.cubemaps[0].second == "/textures/envcube.dds");
    REQUIRE(d.strata.size() == 10);
    CHECK(d.strata[0].albedo_path == "albedo0");
    CHECK(d.strata[4].normal_path == "normal4");
    CHECK(d.strata[5].albedo_path == (version >= 54 ? "albedo5" : ""));
    CHECK(d.strata[9].albedo_path == "albedo9");
    CHECK(std::string(d.blend_dds_0.begin(), d.blend_dds_0.end()) == "low");
    CHECK(std::string(d.blend_dds_1.begin(), d.blend_dds_1.end()) ==
          (version >= 54 ? "high" : "low"));
}

TEST_CASE("A prop count the file can't hold gives the props it holds", "[map]") {
    std::vector<u8> bytes = map_with({.props = 2});
    const size_t at = bytes.size() - 2 * 61 - 4;
    const u32 huge = 0xFFFFFFFF;
    std::memcpy(bytes.data() + at, &huge, 4);
    const auto result = parse_scmap(bytes);
    REQUIRE(result.ok());
    CHECK(result.value().props.size() == 2);
    CHECK_FALSE(result.value().read_whole);
}

TEST_CASE("SCMAP parser gives an older map SetupHorizonAndCirrus's sky (M210b)", "[map]") {
    // Version 56 has no sky block: the dome is over the map's centre, from
    // the water or else the terrain's floor.
    std::vector<u16> heights(9, 512);
    heights[4] = 256; // the floor: 256 / 128 = 2
    auto wet = parse_scmap(build_test_scmap(2, 2, 1.0f / 128.0f, heights, true, 25.0f));
    REQUIRE(wet.ok());
    CHECK_THAT(wet.value().sky.elevation, WithinAbs(25.0, 1e-5));
    CHECK_THAT(wet.value().sky.origin[0], WithinAbs(1.0, 1e-5));
    CHECK_THAT(wet.value().sky.origin[2], WithinAbs(1.0, 1e-5));
    CHECK(wet.value().sky.cirrus_texture == "/textures/environment/cirrus001_512.dds");
    auto dry = parse_scmap(build_test_scmap(2, 2, 1.0f / 128.0f, heights));
    REQUIRE(dry.ok());
    CHECK_THAT(dry.value().sky.elevation, WithinAbs(2.0, 1e-5));
}

TEST_CASE("The cartographic view's contours and colours are read from version 56",
          "[map][cartographic]") {
    // CWldTerrainRes::Load (and the FAF map editor): from version 56 a band
    // count and five ARGB colours, from 57 the imager's elevation offset;
    // an older map gets Moho's defaults and no bytes are read for them.
    const std::vector<u16> heights(9, 1000);
    const std::vector<ScmapWaveGenerator> waves;
    const auto with_block = [&](i32 version) {
        auto bytes = build_test_scmap(2, 2, 1.0f / 128.0f, heights, true, 25.0f, &waves, version);
        const auto put = [&](u32 v) {
            for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<u8>(v >> (8 * i)));
        };
        put(33);
        for (u32 c : {0xFF000001u, 0xFF000002u, 0xFF000003u, 0xFF000004u, 0xFF000005u}) put(c);
        u32 offset = 0;
        const f32 value = 7.5f;
        std::memcpy(&offset, &value, 4);
        put(offset);
        return parse_scmap(bytes);
    };
    // Version 55: the strata follow the waves straight away (a parser that
    // took bytes there would read them garbled)
    auto old_bytes = build_test_scmap(2, 2, 1.0f / 128.0f, heights, true, 25.0f, &waves, 55);
    const auto string = [&](const std::string& text) {
        old_bytes.insert(old_bytes.end(), text.begin(), text.end());
        old_bytes.push_back(0);
    };
    const auto scale = [&](f32 value) {
        u32 bits = 0;
        std::memcpy(&bits, &value, 4);
        for (int i = 0; i < 4; ++i) old_bytes.push_back(static_cast<u8>(bits >> (8 * i)));
    };
    for (int i = 0; i < 10; ++i) {
        string("/albedo" + std::to_string(i) + ".dds");
        scale(4.0f + static_cast<f32>(i));
    }
    for (int i = 0; i < 9; ++i) {
        string("/normal" + std::to_string(i) + ".dds");
        scale(2.0f + static_cast<f32>(i));
    }
    auto older = parse_scmap(old_bytes);
    REQUIRE(older.ok());
    const ScmapData& o = older.value();
    CHECK(o.cartographic.topographic_samples == 20);
    CHECK(o.cartographic.hypsometric[0] == 0xFF0E3EFFu);
    CHECK(o.cartographic.hypsometric[3] == 0xFF4C9D32u);
    CHECK(o.cartographic.hypsometric[4] == 0xFFFFFFFFu);
    REQUIRE(o.strata.size() == 10);
    CHECK(o.strata[0].albedo_path == "/albedo0.dds");
    CHECK(o.strata[9].albedo_path == "/albedo9.dds");
    CHECK(o.strata[9].albedo_scale == 13.0f);
    CHECK(o.strata[8].normal_path == "/normal8.dds");
    CHECK(o.strata[8].normal_scale == 10.0f);

    auto v56 = with_block(56);
    REQUIRE(v56.ok());
    CHECK(v56.value().cartographic.topographic_samples == 33);
    CHECK(v56.value().cartographic.hypsometric[0] == 0xFF000001u);
    CHECK(v56.value().cartographic.hypsometric[4] == 0xFF000005u);
    CHECK(v56.value().cartographic.imager_elevation_offset == 0.0f);

    auto v57 = with_block(57);
    REQUIRE(v57.ok());
    CHECK(v57.value().cartographic.topographic_samples == 33);
    CHECK(v57.value().cartographic.imager_elevation_offset == 7.5f);
}

TEST_CASE("SCMAP parser rejects invalid magic", "[map]") {
    std::vector<u8> bad_data = {'N', 'O', 'T', 'M'};
    bad_data.resize(100, 0);
    auto result = parse_scmap(bad_data);
    REQUIRE_FALSE(result.ok());
}

TEST_CASE("SCMAP parser rejects truncated file", "[map]") {
    std::vector<u8> tiny = {'M', 'a', 'p', 0x1a};
    auto result = parse_scmap(tiny);
    REQUIRE_FALSE(result.ok());
}

// ================================================================
// Terrain tests
// ================================================================

TEST_CASE("Terrain height queries with water", "[map]") {
    // 2x2 map, all heights at 10.0, water at 20.0
    std::vector<u16> data(9, 1280); // 1280 * (1/128) = 10.0
    Heightmap hm(2, 2, 1.0f / 128.0f, data);
    Terrain terrain(std::move(hm), 20.0f, true);

    CHECK(terrain.map_width() == 2);
    CHECK(terrain.map_height() == 2);
    CHECK(terrain.has_water() == true);
    CHECK_THAT(terrain.water_elevation(), WithinAbs(20.0, 0.01));

    // Terrain is at 10.0, surface should be max(10, 20) = 20
    CHECK_THAT(terrain.get_terrain_height(1, 1), WithinAbs(10.0, 0.01));
    CHECK_THAT(terrain.get_surface_height(1, 1), WithinAbs(20.0, 0.01));
}

TEST_CASE("Terrain height queries above water", "[map]") {
    // Heights at 30.0, water at 20.0 → surface = terrain (above water)
    std::vector<u16> data(9, 3840); // 3840 * (1/128) = 30.0
    Heightmap hm(2, 2, 1.0f / 128.0f, data);
    Terrain terrain(std::move(hm), 20.0f, true);

    CHECK_THAT(terrain.get_terrain_height(1, 1), WithinAbs(30.0, 0.01));
    CHECK_THAT(terrain.get_surface_height(1, 1), WithinAbs(30.0, 0.01));
}

TEST_CASE("Terrain without water", "[map]") {
    std::vector<u16> data(9, 2560); // 2560 * (1/128) = 20.0
    Heightmap hm(2, 2, 1.0f / 128.0f, data);
    Terrain terrain(std::move(hm), 0.0f);

    CHECK(terrain.has_water() == false);
    CHECK_THAT(terrain.get_terrain_height(1, 1), WithinAbs(20.0, 0.01));
    CHECK_THAT(terrain.get_surface_height(1, 1), WithinAbs(20.0, 0.01));
}

namespace {
struct LoadedMap {
    lua::LuaState state;
    vfs::VirtualFileSystem files;
    sim::SimState sim{state.raw(), nullptr};

    explicit LoadedMap(const std::vector<u8>& bytes) {
        lua::register_moho_bindings(state, sim);
        lua::register_sim_bindings(state, sim);
        auto mount = std::make_unique<test::MemoryMount>();
        mount->add("/maps/m/m_scenario.lua",
                   "ScenarioInfo = {name = 'm', type = 'skirmish', size = {2, 2},"
                   " map = '/maps/m/m.scmap'}");
        mount->add("/maps/m/m.scmap", std::vector<char>(bytes.begin(), bytes.end()));
        files.mount("/", std::move(mount));
        const auto loaded =
            lua::ScenarioLoader().load_scenario(state, files, "/maps/m/m_scenario.lua", sim);
        INFO((loaded.ok() ? std::string() : loaded.error().message));
        REQUIRE(loaded.ok());
        REQUIRE(sim.terrain());
    }
};
} // namespace

TEST_CASE("A map's prop keeps no scale from the map file", "[map]") {
    const f32 scale = GENERATE(1.0f, 2.0f);
    CAPTURE(scale);
    const std::vector<u8> bytes = map_with({.prop_scale = scale});
    const auto parsed = parse_scmap(bytes);
    REQUIRE(parsed.ok());
    REQUIRE(parsed.value().props.size() == 1);
    REQUIRE(parsed.value().props[0].sx == scale);

    LoadedMap m(bytes);
    int props = 0;
    m.sim.entity_registry().for_each([&](const sim::Entity& e) {
        ++props;
        CHECK(e.is_prop());
        CHECK(e.scale_x() == 1.0f);
        CHECK(e.scale_y() == 1.0f);
        CHECK(e.scale_z() == 1.0f);
    });
    CHECK(props == 1);
}

TEST_CASE("A map's prop takes its blueprint id in lower case with forward slashes", "[map]") {
    for (const std::string id : {
             "/env/evergreen/props/trees/pine06_big_prop.bp",
             "/env/Evergreen/Props/Trees/Pine06_Big_prop.bp",
             "\\env\\evergreen\\props\\trees\\Pine06_Big_prop.bp",
         }) {
        INFO(id);
        LoadedMap m(map_with({.prop_id = id}));
        int props = 0;
        m.sim.entity_registry().for_each([&](const sim::Entity& e) {
            ++props;
            CHECK(e.blueprint_id() == "/env/evergreen/props/trees/pine06_big_prop.bp");
        });
        CHECK(props == 1);
    }
}
