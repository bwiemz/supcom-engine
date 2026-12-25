// Moho's intel grids (M215g): CIntelGrid's raster and queries, and the
// recon an army reads from its grids (CAiReconDBImpl::ReconCanDetect), by
// the decompile (docs/plans/2026-10-01-m215g-intel-grids-design.md).

#include <catch2/catch_test_macros.hpp>

#include "lua/lua_state.hpp"
#include "map/heightmap.hpp"
#include "map/intel_grid.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/manipulator.hpp"
#include "sim/shield.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace osc;
using map::IntelGrid;
using sim::SimState;
using sim::Unit;

namespace {

size_t painted(const IntelGrid& g) {
    size_t n = 0;
    for (const i8 c : g.cells()) n += c != 0 ? 1 : 0;
    return n;
}

} // namespace

TEST_CASE("A circle is rastered as CIntelGrid::Raster does", "[intel]") {
    IntelGrid vision(256, 256, 2);
    CHECK((vision.width() == 128 && vision.height() == 128));
    // Vision 20 at 2-unit cells: 10 cells across, 296 of them
    vision.add_circle(100, 100, 20);
    CHECK(painted(vision) == 296);
    // Columns gx-r to gx+r exclusive, each of rows gz-leg to gz+leg
    // exclusive: cells 41 to 59 across (the first column has no rows), 40
    // to 59 down, leaning a cell to -z.
    CHECK_FALSE(vision.visible(80.5f, 100));
    CHECK(vision.visible(82.5f, 100));
    CHECK(vision.visible(118.5f, 100));
    CHECK(vision.visible(100, 80.5f));
    CHECK(vision.visible(100, 118.5f));
    CHECK_FALSE(vision.visible(100, 120.5f));
    // Rubbed out, it's gone
    vision.sub_circle(100, 100, 20);
    CHECK(painted(vision) == 0);

    // The default WaterVision, 10 at 4-unit cells: 8 cells
    IntelGrid water(256, 256, 4);
    water.add_circle(100, 100, 10);
    CHECK(painted(water) == 8);
    // Under a cell's size, nothing
    water.add_circle(100, 100, 3);
    CHECK(painted(water) == 8);
}

TEST_CASE("An intel grid counts its circles", "[intel]") {
    IntelGrid g(64, 64, 4);
    g.add_circle(32, 32, 8);
    g.add_circle(32, 32, 8);
    CHECK(g.count(8, 8) == 2);
    g.sub_circle(32, 32, 8);
    CHECK(g.visible(32, 32)); // one still over it
    g.sub_circle(32, 32, 8);
    CHECK_FALSE(g.visible(32, 32));
    // Off the grid, nothing: no clamping to its edge
    g.add_circle(2, 2, 12);
    CHECK(g.visible(0, 0));
    CHECK_FALSE(g.visible(-1, 0));
    CHECK_FALSE(g.visible(64, 0));
}

TEST_CASE("A rectangle's sight is any cell it covers, counted above 0", "[intel]") {
    IntelGrid g(128, 128, 2);
    g.add_circle(41, 41, 2); // cells (20, 19) and (20, 20): x 40-42, z 38-42
    CHECK(g.any_in(40.5f, 40.5f, 41, 41));
    CHECK(g.any_in(30, 30, 40.5f, 40.5f)); // the ceiled corner reaches cell 20
    CHECK_FALSE(g.any_in(30, 30, 40, 40)); // ends where cell 20 starts
    CHECK_FALSE(g.any_in(50, 50, 60, 60));
    CHECK_FALSE(g.any_in(-40, -40, -20, -20));
}

namespace {

/// A 128 x 128 map, land for x < 64 and sea beyond (the water at 5, the
/// sea floor below it), with three enemy armies; units are bare (no
/// script), their intel switched on by hand.
struct World {
    lua::LuaState lua;
    SimState sim{lua.raw(), nullptr};

    World() {
        constexpr u32 kSize = 128;
        std::vector<u16> heights((kSize + 1) * (kSize + 1), 1000);
        for (u32 z = 0; z <= kSize; ++z)
            for (u32 x = 64; x <= kSize; ++x) heights[z * (kSize + 1) + x] = 100;
        map::Heightmap hm(kSize, kSize, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<map::Terrain>(std::move(hm), 5.0f, true));
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.add_army("ARMY_3", "ARMY_3");
    }

    Unit* unit(i32 army, f32 x, f32 z, const char* layer, f32 y = 6.0f) {
        auto u = std::make_unique<Unit>();
        u->set_army(army);
        u->set_layer(layer);
        u->set_position({x, y, z});
        Unit* raw = u.get();
        sim.entity_registry().register_entity(std::move(u));
        return raw;
    }
    static void give(Unit* u, const char* type, f32 radius) {
        u->add_intel(type, radius);
        u->enable_intel(type);
    }
    u8 recon(const Unit* u, u32 army) const { return sim.recon_of(*u, army); }
};

constexpr u8 kLOS = SimState::kReconLOS;
constexpr u8 kRadar = SimState::kReconRadar;
constexpr u8 kSonar = SimState::kReconSonar;
constexpr u8 kOmni = SimState::kReconOmni;

} // namespace

TEST_CASE("Recon reads the grid each layer asks", "[intel]") {
    World w;
    Unit* eye = w.unit(0, 70, 64, "Water");
    World::give(eye, "Vision", 30);
    World::give(eye, "Radar", 60);
    World::give(eye, "Sonar", 60);
    Unit* tank = w.unit(1, 50, 64, "Land");
    Unit* ship = w.unit(1, 90, 64, "Water");
    Unit* sub = w.unit(1, 90, 70, "Sub", -2.0f);
    w.sim.tick();

    // Sight, radar and omni see land and air; sonar never
    CHECK(w.recon(tank, 0) == (kLOS | kRadar));
    // On the water: sight, radar and sonar
    CHECK(w.recon(ship, 0) == (kLOS | kRadar | kSonar));
    // Under it: only the water grid's sight (WaterVision), sonar and omni
    CHECK(w.recon(sub, 0) == kSonar);
    World::give(eye, "WaterVision", 30);
    w.sim.tick();
    CHECK(w.recon(sub, 0) == (kLOS | kSonar));
    // ...and WaterVision sees nothing above the water
    eye->disable_intel("Vision");
    w.sim.tick();
    CHECK(w.recon(tank, 0) == kRadar);
    // Its own and an ally's: everything
    CHECK(w.recon(eye, 0) == SimState::kReconAll);
    w.sim.set_alliance(0, 2, sim::Alliance::Ally);
    Unit* friend_ = w.unit(2, 20, 20, "Land");
    CHECK(w.recon(friend_, 0) == SimState::kReconAll);
}

TEST_CASE("Fields counter an army's senses; omni beats them", "[intel]") {
    World w;
    Unit* eye = w.unit(0, 40, 40, "Land");
    World::give(eye, "Vision", 40);
    World::give(eye, "Radar", 80);
    Unit* tank = w.unit(1, 40, 60, "Land");
    Unit* field = w.unit(1, 40, 64, "Land");
    w.sim.tick();
    CHECK(w.recon(tank, 0) == (kLOS | kRadar));

    // A radar stealth field over it: no radar, but it's still in sight
    World::give(field, "RadarStealthField", 12);
    w.sim.tick();
    CHECK(w.recon(tank, 0) == kLOS);
    // A cloak field: out of sight too
    World::give(field, "CloakField", 12);
    w.sim.tick();
    CHECK(w.recon(tank, 0) == 0);
    // The field's owner isn't fooled by its own field
    Unit* own = w.unit(1, 40, 40, "Land");
    World::give(own, "Vision", 30);
    w.sim.tick();
    CHECK(w.sim.recon_at({40, 6, 60}, 1) != 0);
    // Omni beats every counter
    World::give(eye, "Omni", 40);
    w.sim.tick();
    CHECK(w.recon(tank, 0) == (kLOS | kRadar | kOmni));
}

TEST_CASE("A unit's own stealth hides it only out of sight", "[intel]") {
    World w;
    Unit* eye = w.unit(0, 40, 40, "Land");
    World::give(eye, "Vision", 20);
    World::give(eye, "Radar", 80);
    Unit* near = w.unit(1, 40, 50, "Land");
    Unit* far = w.unit(1, 40, 90, "Land");
    for (Unit* u : {near, far}) World::give(u, "RadarStealth", 0);
    w.sim.tick();
    CHECK(w.recon(near, 0) == (kLOS | kRadar)); // in sight: the stealth doesn't count
    CHECK(w.recon(far, 0) == 0);
    // A cloak hides it from sight, and then its stealth from radar
    World::give(near, "Cloak", 0);
    w.sim.tick();
    CHECK(w.recon(near, 0) == 0);
}

TEST_CASE("Allies' grids count for an army that they call an ally", "[intel]") {
    World w;
    Unit* scout = w.unit(2, 40, 40, "Land");
    World::give(scout, "Vision", 30);
    Unit* tank = w.unit(1, 40, 50, "Land");
    w.sim.tick();
    CHECK(w.recon(tank, 0) == 0);
    // Army 3 calls army 1 its ally: army 1 reads its grids, not the reverse
    w.sim.get_army(2)->set_alliance(0, sim::Alliance::Ally);
    CHECK(w.recon(tank, 0) == kLOS);
    Unit* eye = w.unit(0, 100, 100, "Land");
    World::give(eye, "Vision", 30);
    Unit* boat = w.unit(1, 100, 110, "Land");
    w.sim.tick();
    CHECK(w.recon(boat, 0) == kLOS);
    CHECK(w.recon(boat, 2) == 0);
}

TEST_CASE("A moving source repaints as Moho's handles do", "[intel]") {
    World w;
    Unit* radar = w.unit(0, 30, 64, "Land");
    World::give(radar, "Radar", 30); // 7 cells; repaints after 10 units
    w.sim.tick();
    const map::IntelGrids& grids = *w.sim.intel_grids();
    const map::IntelGrid& g = grids.grid(0, map::IntelLayer::Radar);
    // About cell 7: columns 1 to 13
    CHECK(g.visible(6, 64));
    CHECK_FALSE(g.visible(66, 64));

    // Moving: painted where it was until it has gone a third of its radius
    radar->set_position({36, 6, 64});
    radar->place_now();
    w.sim.tick();
    radar->set_position({38, 6, 64});
    radar->place_now();
    w.sim.tick();
    CHECK(g.visible(6, 64));
    radar->set_position({41, 6, 64});
    radar->place_now();
    w.sim.tick();
    // About cell 10: columns 4 to 16
    CHECK_FALSE(g.visible(6, 64));
    CHECK(g.visible(66, 64));

    // Stopping, at once
    radar->set_position({45, 6, 64});
    radar->place_now();
    w.sim.tick();
    CHECK(g.visible(18, 64));
    CHECK_FALSE(g.visible(70, 64));
    w.sim.tick(); // it stood still: the motion stopped
    // About cell 11: columns 5 to 17
    CHECK_FALSE(g.visible(18, 64));
    CHECK(g.visible(70, 64));

    // Off, it is rubbed out; gone, too
    radar->disable_intel("Radar");
    w.sim.tick();
    size_t lit = 0;
    for (const i8 c : g.cells()) lit += c != 0 ? 1 : 0;
    CHECK(lit == 0);
    radar->enable_intel("Radar");
    w.sim.tick();
    CHECK(g.visible(45, 64));
    w.sim.entity_registry().destroy(*radar);
    w.sim.tick();
    CHECK(g.visible(45, 64));
    w.sim.tick();
    CHECK_FALSE(g.visible(45, 64));
}

TEST_CASE("A creeping source repaints after 30 ticks, after 5 in FAF's patched exe", "[intel]") {
    // CIntelPosHandle::UpdatePos repaints a moving source after 30 ticks of
    // moving short of a third of its radius; FAF's exe makes it 5
    // (FA-Binary-Patches hooks/IntelUpdate.cpp), so a slow unit's radar
    // trails it by at most half a second
    const auto creep = [](bool faf) {
        World w;
        w.sim.set_faf_exe(faf);
        Unit* radar = w.unit(0, 30, 64, "Land");
        World::give(radar, "Radar", 30); // columns 1 to 13 about cell 7
        w.sim.tick();
        for (int i = 1; i <= 18; ++i) { // 5.4 in all: short of a third of 30
            radar->set_position({30.0f + 0.3f * static_cast<f32>(i), 6, 64});
            radar->place_now();
            w.sim.tick();
        }
        const map::IntelGrid& g = w.sim.intel_grids()->grid(0, map::IntelLayer::Radar);
        return std::pair{g.visible(5, 64), g.visible(57, 64)};
    };
    // Retail: still painted where it started
    CHECK(creep(false) == std::pair{true, false});
    // FAF: repainted at least twice on the way, a cell on
    CHECK(creep(true) == std::pair{false, true});
}

TEST_CASE("A repaint's distance is measured in CIntelPosHandle's arithmetic, to the bit",
          "[intel]") {
    const auto repaints = [](f32 radius, const sim::Vector3& from, const sim::Vector3& to) {
        std::vector<bool> out;
        for (const bool switched : {false, true}) {
            World w;
            Unit* radar = w.unit(0, from.x, from.z, "Land", from.y);
            World::give(radar, "Radar", radius);
            w.sim.tick();
            radar->set_position(to);
            radar->place_now();
            if (switched) {
                World::give(radar, "Sonar", 20);
            }
            w.sim.tick();
            const auto& handles = radar->painted_intel().handles;
            out.push_back(handles[static_cast<size_t>(sim::IntelSource::Radar)].pos.x == to.x);
        }
        REQUIRE(out[0] == out[1]);
        return bool{out[0]};
    };
    const sim::Vector3 start{30, 6, 64};

    SECTION("a third of the radius is a float product") {
        // 45 * 0.333f squared is 224.55024719, 45 * 0.333 rounded once 224.55021667;
        // this move's square is 224.55023193
        CHECK_FALSE(repaints(45, start, {40.94f, 7.182f, 74.172f}));
        CHECK(repaints(45, start, {40.94f, 7.182f, 74.173f}));
        CHECK_FALSE(repaints(45, start, {40.94f, 7.182f, 74.171f}));
    }
    SECTION("the height's square is added last") {
        // 30's threshold is 99.80009460 either way; x, z, y sum to 99.80008698, x, y, z to it
        CHECK_FALSE(repaints(30, start, {34.441f, 6.715f, 72.92f}));
        CHECK(repaints(30, start, {34.441f, 6.715f, 72.921f}));
    }
    SECTION("the heights are compared raised by 1") {
        // 7.699 - 5.932 is 1.76699972, 8.699 - 6.932 is 1.76699924: short of the threshold
        CHECK_FALSE(repaints(30, {30, 5.932f, 64}, {39.436f, 7.699f, 66.764f}));
        CHECK(repaints(30, {30, 5.932f, 64}, {39.436f, 7.7f, 66.764f}));
    }
}

TEST_CASE("Without fog of war every army is in sight of everything but a cloak", "[intel][fow]") {
    World w;
    w.sim.set_fog_of_war("none");
    Unit* tank = w.unit(1, 40, 60, "Land");
    Unit* cloaked = w.unit(1, 40, 70, "Land");
    World::give(cloaked, "Cloak", 0);
    w.sim.tick();
    CHECK(w.recon(tank, 0) == kLOS);
    CHECK(w.recon(cloaked, 0) == 0);
    CHECK(w.sim.intel_grids()->grid(0, map::IntelLayer::Vision).empty());
}

TEST_CASE("Row-major IntelGrid raster and move_circle match Moho's column-major raster bit-for-bit",
          "[intel]") {
    // Reference verbatim Moho column-major raster (CIntelGrid::Raster).
    const auto ref_raster = [](std::vector<i8>& cells, u32 width_u, u32 height_u, i32 gx, i32 gz,
                               u32 radius_cells, i8 delta) {
        const auto width = static_cast<i32>(width_u);
        const auto height = static_cast<i32>(height_u);
        const auto r = static_cast<i32>(radius_cells);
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
                i8& c = cells[static_cast<size_t>(cz) * width_u + static_cast<size_t>(cx)];
                c = static_cast<i8>(static_cast<u8>(c) + udelta);
            }
        }
    };

    // Exhaustive radius sweep r = 0..64 plus dynamic-table radii > 128, interior + edge positions.
    const std::vector<std::pair<i32, i32>> centers = {
        {80, 80}, {0, 0}, {159, 159}, {2, 157}, {-5, 40}, {163, 75},
    };
    std::vector<u32> radii;
    for (u32 r = 0; r <= 64; ++r) radii.push_back(r);
    radii.push_back(128);
    radii.push_back(129);
    radii.push_back(145);

    IntelGrid g(320, 320, 2); // 160x160 cells
    std::vector<i8> ref(static_cast<size_t>(g.width()) * g.height(), 0);
    CHECK(g.cells().empty()); // none until something is painted
    g.add_circle(80.0f, 80.0f, 2);
    g.sub_circle(80.0f, 80.0f, 2);
    REQUIRE(g.cells() == ref);
    for (const u32 r : radii) {
        const auto [gx, gz] = centers[r % centers.size()];
        const f32 wx = static_cast<f32>(gx) * 2.0f + 0.5f;
        const f32 wz = static_cast<f32>(gz) * 2.0f + 0.5f;
        g.add_circle(wx, wz, r * 2);
        ref_raster(ref, g.width(), g.height(), gx, gz, r, 1);
        REQUIRE(g.cells() == ref);
        g.sub_circle(wx, wz, r * 2);
        ref_raster(ref, g.width(), g.height(), gx, gz, r, -1);
        REQUIRE(g.cells() == ref);
    }

    // move_circle equivalence across 1-cell, 2-cell, diagonal, edge, disjoint, and u8-wrapped runs.
    IntelGrid moved(256, 256, 2); // 128x128 cells
    std::vector<i8> moved_ref(static_cast<size_t>(moved.width()) * moved.height(), 0);

    // Stack 130 overlapping circles to force signed i8 wrap-around (127 -> -128 -> -127).
    for (int i = 0; i < 130; ++i) {
        moved.add_circle(128.5f, 128.5f, 20);
        ref_raster(moved_ref, moved.width(), moved.height(), 64, 64, 10, 1);
    }
    REQUIRE(moved.cells() == moved_ref);
    REQUIRE(moved.count(64, 64) == static_cast<i8>(130));

    struct MoveStep {
        i32 ox, oz, nx, nz;
        u32 r;
    };
    const std::vector<MoveStep> steps = {
        {64, 64, 64, 64, 10},                          // no-op
        {64, 64, 65, 64, 10},                          // +1 x (wrapped interior!)
        {65, 64, 66, 65, 10},                          // diagonal +1,+1
        {66, 65, 64, 63, 10},                          // diagonal -2,-2
        {64, 63, 70, 63, 10},                          // partial overlap
        {70, 63, 10, 10, 10},                          // disjoint jump
        {10, 10, 0, 0, 10},                            // clipped against top-left edge
        {0, 0, -4, 2, 10},                             // center off-grid
        {-4, 2, 127, 126, 15},                         // clipped against bottom-right edge
        {127, 126, 126, 125, 15}, {60, 60, 61, 60, 1}, // minimal radius 1
        {60, 60, 62, 61, 130},                         // dynamic table > kMaxCachedRadius
    };
    for (const MoveStep& s : steps) {
        moved.move_circle(s.ox, s.oz, s.nx, s.nz, s.r);
        ref_raster(moved_ref, moved.width(), moved.height(), s.ox, s.oz, s.r, -1);
        ref_raster(moved_ref, moved.width(), moved.height(), s.nx, s.nz, s.r, 1);
        REQUIRE(moved.cells() == moved_ref);
    }
}
