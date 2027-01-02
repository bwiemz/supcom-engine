// The occupation grid and footprint fitting (roadmap item 4b): Moho's
// OCCUPY_MobileCheck / OCCUPY_FootprintFits and COGrid (faf-re STIMap.cpp,
// COGrid.cpp), and the claims structures and props make on it.

#include <catch2/catch_test_macros.hpp>

#include "blueprints/footprint.hpp"
#include "core/rect_change_log.hpp"
#include "blueprints/blueprint_store.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/manipulator.hpp"
#include "sim/occupancy.hpp"
#include "sim/prepare_move.hpp"
#include "sim/saved_game.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

#include <algorithm>

extern "C" {
#include <lua.h>
}

#include <array>
#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using osc::f32;
using osc::u64;
using osc::u8;
using osc::blueprints::Footprint;
using osc::sim::EntityId;
using osc::sim::GroundOccupant;
using osc::sim::OccupancyGrid;
using osc::sim::OccupancyRect;
namespace oc = osc::blueprints::occupancy;

namespace {

constexpr f32 kScale = 1.0f / 128.0f; // a height unit, as the .scmap's

/// A 64 x 64 map: land at height 10 east of x = 32, a seabed at 0 west of
/// it, a cliff (height 20) from z = 48, water at 5 when `wet`.
std::unique_ptr<osc::map::Terrain> terrain(bool wet) {
    std::vector<osc::u16> heights(65 * 65);
    for (int z = 0; z <= 64; ++z)
        for (int x = 0; x <= 64; ++x)
            heights[static_cast<size_t>(z) * 65 + static_cast<size_t>(x)] =
                static_cast<osc::u16>((z >= 48  ? 20.0f
                                       : x > 32 ? 10.0f
                                                : 0.0f) /
                                      kScale);
    osc::map::Heightmap hm(64, 64, kScale, std::move(heights));
    return std::make_unique<osc::map::Terrain>(std::move(hm), 5.0f, wet);
}

constexpr Footprint fp(int size, u8 caps, f32 max_depth, f32 min_depth, f32 slope) {
    Footprint f;
    f.size_x = static_cast<u8>(size);
    f.size_z = static_cast<u8>(size);
    f.caps = caps;
    f.max_water_depth = max_depth;
    f.min_water_depth = min_depth;
    f.max_slope = slope;
    return f;
}

// Retail's classes, as footprints.lua specs them.
constexpr Footprint kVehicle2x2 = fp(2, oc::kLand, 0.05f, 0, 0.75f);
constexpr Footprint kAmphibious3x3 = fp(3, oc::kLand | oc::kSeabed, 25, 0, 0.75f);
constexpr Footprint kWaterLand1x1 = fp(1, oc::kLand | oc::kWater, 1, 0.1f, 0.75f);
constexpr Footprint kWater3x3 = fp(3, oc::kWater, 0, 0.25f, 0);

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

} // namespace

TEST_CASE("A footprint's caps on the map: depths, slope, blocking ground and edges",
          "[occupancy]") {
    const auto wet = terrain(true);
    using osc::sim::map_caps;
    // On land, a vehicle stands; in the water at 5 deep, it doesn't.
    CHECK(map_caps(kVehicle2x2, *wet, 40, 10) == oc::kLand);
    CHECK(map_caps(kVehicle2x2, *wet, 10, 10) == 0);
    // An amphibian: on land LAND alone (no water over it, so no seabed);
    // under 5 of water both, within its MaxWaterDepth of 25.
    CHECK(map_caps(kAmphibious3x3, *wet, 40, 10) == oc::kLand);
    CHECK(map_caps(kAmphibious3x3, *wet, 10, 10) == (oc::kLand | oc::kSeabed));
    // A ship needs its water: on land none.
    CHECK(map_caps(kWater3x3, *wet, 10, 10) == oc::kWater);
    CHECK(map_caps(kWater3x3, *wet, 40, 10) == 0);
    // A hovercraft: 5 deep is past its MaxWaterDepth of 1 for LAND, but it
    // floats.
    CHECK(map_caps(kWaterLand1x1, *wet, 10, 10) == oc::kWater);
    CHECK(map_caps(kWaterLand1x1, *wet, 40, 10) == oc::kLand);
    // Across the shore (x = 32, a step of 10): too steep for the vehicle.
    CHECK(map_caps(kVehicle2x2, *wet, 31, 10) == 0);
    // Up the cliff at z = 48, the same.
    CHECK(map_caps(kVehicle2x2, *wet, 40, 46) == 0);
    CHECK(map_caps(kVehicle2x2, *wet, 40, 50) == oc::kLand);
    // The map's last row and column, and past them: nothing stands there.
    CHECK(map_caps(kVehicle2x2, *wet, 62, 10) == 0);
    CHECK(map_caps(kVehicle2x2, *wet, 61, 10) == oc::kLand);
    CHECK(map_caps(kVehicle2x2, *wet, -1, 10) == 0);

    // On a dry map there is no water, so the seabed is land.
    const auto dry = terrain(false);
    CHECK(map_caps(kVehicle2x2, *dry, 10, 10) == oc::kLand);
    CHECK(map_caps(kWater3x3, *dry, 10, 10) == 0);
}

TEST_CASE("Blocking terrain types take every cap", "[occupancy]") {
    auto t = terrain(true);
    std::vector<u8> types(64 * 64, 1);
    types[10 * 64 + 41] = 7; // one blocking cell under (40, 10)'s footprint
    t->set_terrain_types(std::move(types));
    std::array<bool, 256> blocking{};
    blocking[7] = true;
    t->set_blocking_types(blocking);
    CHECK(osc::sim::map_caps(kVehicle2x2, *t, 40, 10) == 0);
    CHECK(osc::sim::map_caps(kVehicle2x2, *t, 44, 10) == oc::kLand);
    // A single cell asks only its own.
    const Footprint one = fp(1, oc::kLand, 0.05f, 0, 0.75f);
    CHECK(osc::sim::map_caps(one, *t, 41, 10) == 0);
    CHECK(osc::sim::map_caps(one, *t, 40, 10) == oc::kLand);
}

TEST_CASE("Occupied ground and water take their caps, unless structures are ignored",
          "[occupancy]") {
    const auto t = terrain(true);
    OccupancyGrid grid(64, 64);
    using osc::sim::footprint_fits;
    CHECK(footprint_fits(kVehicle2x2, *t, grid, 40, 10) == oc::kLand);
    grid.fill(oc::kLand, {41, 11, 42, 12}, true);
    CHECK(footprint_fits(kVehicle2x2, *t, grid, 40, 10) == 0);
    CHECK(footprint_fits(kVehicle2x2, *t, grid, 42, 12) == oc::kLand);
    // Vehicle5x5 and the big amphibians path through structures.
    Footprint crusher = kAmphibious3x3;
    crusher.flags = osc::blueprints::kFootprintIgnoreStructures;
    CHECK(footprint_fits(crusher, *t, grid, 40, 10) == oc::kLand);
    // A floating structure takes the water only.
    grid.fill(oc::kWater, {10, 10, 13, 13}, true);
    CHECK(footprint_fits(kWater3x3, *t, grid, 10, 10) == 0);
    CHECK(footprint_fits(kAmphibious3x3, *t, grid, 10, 10) == (oc::kLand | oc::kSeabed));
    grid.fill(oc::kLand, {41, 11, 42, 12}, false);
    CHECK(footprint_fits(kVehicle2x2, *t, grid, 40, 10) == oc::kLand);
    // Off the grid counts as occupied.
    CHECK(grid.ground_at(-1, 0));
    CHECK(grid.water_at(64, 0));
}

TEST_CASE("A footprint's cells start where Moho's ToCellPos puts them", "[occupancy]") {
    // lrint(centre - size / 2): a 2 x 2 at (40, 10) covers cells 39-40, 9-10.
    const OccupancyRect r = osc::sim::footprint_rect(kVehicle2x2, 40.0f, 10.0f);
    CHECK(r.x0 == 39);
    CHECK(r.z0 == 9);
    CHECK(r.x1 == 41);
    CHECK(r.z1 == 11);
    // A 3 x 3 at (40.5, 10.5): lrint(39) and lrint(9).
    const OccupancyRect s = osc::sim::footprint_rect(kAmphibious3x3, 40.5f, 10.5f);
    CHECK(s.x0 == 39);
    CHECK(s.z0 == 9);
}

TEST_CASE("Claims on the ground come and go; a release clears an overlapping one's cells too, "
          "and a load rebuilds them",
          "[occupancy]") {
    LuaGuard g;
    osc::sim::SimState sim(g.L, nullptr);
    sim.set_terrain(terrain(true));
    sim.add_army("ARMY_1", "ARMY_1");
    osc::sim::GameSetup game;
    game.scenario = "/maps/test/test_scenario.lua";
    game.seed = 3;
    sim.set_game_setup(game);
    GroundOccupant a;
    a.caps = oc::kLand;
    a.rects.push_back({40, 10, 44, 14});
    GroundOccupant b;
    b.caps = oc::kLand;
    b.rects.push_back({42, 12, 46, 16}); // overlaps a's corner
    sim.occupy_ground(EntityId::of(101, 1), a);
    sim.occupy_ground(EntityId::of(102, 1), b);
    CHECK(sim.occupancy().ground_at(41, 11));
    CHECK(sim.occupancy().ground_at(43, 13));
    CHECK(sim.footprint_fits_at(kVehicle2x2, 43.0f, 13.0f) == 0);
    sim.release_ground(EntityId::of(101, 1));
    CHECK_FALSE(sim.occupancy().ground_at(41, 11));
    CHECK_FALSE(sim.occupancy().ground_at(43, 13));
    CHECK(sim.occupancy().ground_at(45, 15));

    // Saved and restored, the grid is made again from what stands on it.
    sim.set_recording(true);
    sim.tick();
    const osc::sim::SavedGame save = osc::sim::save_game(sim, "occupied");
    REQUIRE_FALSE(save.snapshot.empty());
    LuaGuard g2;
    osc::sim::SimState restored(g2.L, nullptr);
    restored.set_terrain(terrain(true));
    restored.add_army("ARMY_1", "ARMY_1");
    restored.set_game_setup(game);
    GroundOccupant boot; // a claim the boot made, which the save replaces
    boot.caps = oc::kLand;
    boot.rects.push_back({0, 0, 4, 4});
    restored.occupy_ground(EntityId::of(7, 1), boot);
    const std::string err = osc::sim::load_snapshot(restored, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    CHECK_FALSE(restored.occupancy().ground_at(1, 1));
    CHECK_FALSE(restored.occupancy().ground_at(41, 11));
    CHECK(restored.occupancy().ground_at(43, 13));
    CHECK(restored.occupancy().ground_at(45, 15));
}

namespace {

/// A sim on the test map with unit blueprints registered, as the kill
/// tests make theirs.
struct UnitWorld {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    UnitWorld() {
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        sim.set_terrain(terrain(true));
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        lua_State* L = state.raw();
        for (const char* bp : {
                 "{BlueprintId = 'mex1', Categories = {'STRUCTURE'}, Defense = {MaxHealth = 100},"
                 " Footprint = {SizeX = 2, SizeZ = 2}, General = {UpgradesTo = 'mex2'},"
                 " Economy = {BuildRate = 10, BuildableCategory = {'mex2'}},"
                 " Physics = {MotionType = 'RULEUMT_None', BuildOnLayerCaps = {LAYER_Land = "
                 "true}}}",
                 "{BlueprintId = 'mex2', Categories = {'STRUCTURE'}, Defense = {MaxHealth = 100},"
                 " Footprint = {SizeX = 2, SizeZ = 2}, General = {UpgradesFrom = 'mex1'},"
                 " Economy = {BuildTime = 10, BuildCostMass = 1, BuildCostEnergy = 1},"
                 " Physics = {MotionType = 'RULEUMT_None', BuildOnLayerCaps = {LAYER_Land = "
                 "true}}}",
                 "{BlueprintId = 'pgen', Categories = {'STRUCTURE'}, Defense = {MaxHealth = 100},"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Physics = {MotionType = 'RULEUMT_None', BuildOnLayerCaps = {LAYER_Land = "
                 "true}}}",
                 "{BlueprintId = 'gate', Categories = {'STRUCTURE'}, Defense = {MaxHealth = 100},"
                 " Footprint = {SizeX = 7, SizeZ = 7},"
                 " Physics = {MotionType = 'RULEUMT_None', BuildOnLayerCaps = {LAYER_Land = true},"
                 "  OccupyRects = {-2.5, 0, 1, 3, 2.5, 0, 1, 3}}}",
                 "{BlueprintId = 'beacon', Categories = {'STRUCTURE', 'FERRYBEACON'},"
                 " Defense = {MaxHealth = 100}, Footprint = {SizeX = 1, SizeZ = 1},"
                 " Physics = {MotionType = 'RULEUMT_None'}}",
                 "{BlueprintId = 'tank', Categories = {'LAND'}, Defense = {MaxHealth = 100},"
                 " Footprint = {SizeX = 1, SizeZ = 1}, Physics = {MotionType = 'RULEUMT_Land'}}",
                 "{BlueprintId = 'sbed', Categories = {'STRUCTURE'}, Defense = {MaxHealth = 100},"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Physics = {MotionType = 'RULEUMT_None', BuildOnLayerCaps = {LAYER_Seabed = "
                 "true}}}",
                 "{BlueprintId = 'naval', Categories = {'STRUCTURE'}, Defense = {MaxHealth = 100},"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Physics = {MotionType = 'RULEUMT_None', BuildOnLayerCaps = {LAYER_Water = "
                 "true}}}",
             }) {
            REQUIRE(state.do_string(std::string("return ") + bp).ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        }
        store.expose_to_lua(L);
        REQUIRE(state
                    .do_string("Plain = setmetatable({}, {__index = moho.unit_methods})"
                               " Plain.__index = Plain")
                    .ok());
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        for (const char* id : {"mex1", "mex2", "pgen", "gate", "beacon", "tank", "sbed", "naval"}) {
            lua_pushstring(L, id);
            lua_getglobal(L, "Plain");
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
    }
};

} // namespace

TEST_CASE("An immobile unit claims its ground as it is made, and frees it as it goes",
          "[occupancy]") {
    UnitWorld w;
    const auto& grid = w.sim.occupancy();
    REQUIRE(w.state.do_string("pgen = CreateUnit('pgen', 1, 40, 10, 10)").ok());
    // A 2 x 2 at (40, 10): cells 39-40, 9-10.
    CHECK(grid.ground_at(39, 9));
    CHECK(grid.ground_at(40, 10));
    CHECK_FALSE(grid.ground_at(41, 10));
    // A quantum gateway's two sides, not its 7 x 7 footprint: centre +- 2.5,
    // half sizes 1 and 3 -- cells 37-38 and 42-43 across, 27-32 deep.
    REQUIRE(w.state.do_string("gate = CreateUnit('gate', 1, 40, 10, 30)").ok());
    CHECK(grid.ground_at(37, 27));
    CHECK(grid.ground_at(43, 32));
    CHECK_FALSE(grid.ground_at(40, 30)); // the way through
    // A ferry beacon and a tank claim nothing.
    REQUIRE(w.state
                .do_string("CreateUnit('beacon', 1, 50, 10, 10)"
                           " CreateUnit('tank', 1, 55, 10, 10)")
                .ok());
    CHECK_FALSE(grid.ground_at(49, 9));
    CHECK_FALSE(grid.ground_at(54, 9));
    // Destroyed, the power generator's ground is free once it leaves the sim.
    REQUIRE(w.state.do_string("moho.entity_methods.Destroy(pgen)").ok());
    w.sim.tick();
    CHECK_FALSE(grid.ground_at(39, 9));
    CHECK(grid.ground_at(37, 27));
}

TEST_CASE("A structure's ground freed under another's: the cells they share go free on that grid "
          "whatever the other's caps, and the other grid's claims stand",
          "[occupancy]") {
    UnitWorld w;
    const auto& grid = w.sim.occupancy();
    // In the water west of x = 32: a seabed structure (SEABED), a land one
    // (LAND) over its corner -- other caps, the same ground grid -- and a
    // floating one (WATER) over both. Their cells: 19-20 x 9-10, 20-21 x
    // 10-11 and 20-21 x 9-10.
    REQUIRE(w.state
                .do_string("sbed = CreateUnit('sbed', 1, 20, 0, 10)"
                           " pgen = CreateUnit('pgen', 1, 21, 0, 11)"
                           " naval = CreateUnit('naval', 1, 21, 5, 10)")
                .ok());
    CHECK(grid.ground_at(19, 9));
    CHECK(grid.ground_at(20, 10));
    CHECK(grid.ground_at(21, 11));
    CHECK(grid.water_at(21, 9));
    CHECK_FALSE(grid.water_at(19, 9));
    // The seabed structure goes: its cells are free, the one the land
    // structure shares with it too; the land one's own stay, and the water
    // above is untouched.
    REQUIRE(w.state.do_string("moho.entity_methods.Destroy(sbed)").ok());
    w.sim.tick();
    CHECK_FALSE(grid.ground_at(19, 9));
    CHECK_FALSE(grid.ground_at(20, 9));
    CHECK_FALSE(grid.ground_at(20, 10));
    CHECK(grid.ground_at(21, 10));
    CHECK(grid.ground_at(21, 11));
    CHECK(grid.water_at(20, 9));
    CHECK(grid.water_at(21, 10));
    // The floating one goes: its water is free, the ground under it held.
    REQUIRE(w.state.do_string("moho.entity_methods.Destroy(naval)").ok());
    w.sim.tick();
    CHECK_FALSE(grid.water_at(20, 9));
    CHECK_FALSE(grid.water_at(21, 10));
    CHECK(grid.ground_at(21, 10));
    CHECK(grid.ground_at(20, 11));
    CHECK_FALSE(grid.ground_at(21, 9));
}

TEST_CASE("A structure frees its blueprint's footprint where it stands, not only its OccupyRects",
          "[occupancy]") {
    UnitWorld w;
    const auto& grid = w.sim.occupancy();
    // A power generator on a quantum gateway's way through: cells 39-40 x
    // 29-30, in the gateway's footprint, 37-43 x 27-33.
    REQUIRE(w.state
                .do_string("gate = CreateUnit('gate', 1, 40.5, 10, 30.5)"
                           " pgen = CreateUnit('pgen', 1, 40, 10, 30)")
                .ok());
    CHECK(grid.ground_at(37, 28));
    CHECK(grid.ground_at(39, 29));
    REQUIRE(w.state.do_string("moho.entity_methods.Destroy(gate)").ok());
    w.sim.tick();
    CHECK_FALSE(grid.ground_at(37, 28));
    CHECK_FALSE(grid.ground_at(43, 33));
    CHECK_FALSE(grid.ground_at(39, 29));
    CHECK_FALSE(grid.ground_at(40, 30));
}

TEST_CASE("An upgrade's unit keeps the ground its old one leaves; a cancelled one's goes, and the "
          "old one occupies its own again",
          "[occupancy][upgrade]") {
    UnitWorld w;
    const auto& grid = w.sim.occupancy();
    REQUIRE(w.state
                .do_string("old = CreateUnit('mex1', 1, 40, 10, 10)"
                           " function old:OnStopBuild(built, order)"
                           "   if order == 'Upgrade' and"
                           "       moho.entity_methods.GetFractionComplete(built) >= 1 then"
                           "     moho.entity_methods.Destroy(self)"
                           "   end"
                           " end"
                           " IssueUpgrade({old}, 'mex2')")
                .ok());
    osc::sim::Unit* old = nullptr;
    w.sim.entity_registry().for_each_unit(
        [&](osc::sim::Entity& e) { old = static_cast<osc::sim::Unit*>(&e); });
    REQUIRE(old);
    old->economy().production_mass = 100.0;
    old->economy().production_energy = 100.0;
    old->economy().production_active = true;
    old->economy().natural_producer = true;
    const EntityId old_id = old->entity_id();
    w.sim.tick();
    w.sim.tick();
    REQUIRE(old->is_building());
    const EntityId frame = old->build_target_id();
    const auto gone = [&](EntityId id) { return w.sim.entity_registry().find(id) == nullptr; };

    SECTION("finished") {
        for (int i = 0; i < 40 && !gone(old_id); ++i) {
            w.sim.tick();
        }
        REQUIRE(gone(old_id));
        REQUIRE_FALSE(gone(frame));
    }
    SECTION("cancelled") {
        REQUIRE(w.state.do_string("IssueClearCommands({old})").ok());
        w.sim.tick();
        REQUIRE(gone(frame));
        REQUIRE_FALSE(gone(old_id));
    }
    CHECK(grid.ground_at(39, 9));
    CHECK(grid.ground_at(40, 10));
}

TEST_CASE("An upgrade names its unit as its structure's successor, and a cancelled one none, as "
          "Moho's CUnitUpgradeTask",
          "[upgrade][selection]") {
    UnitWorld w;
    REQUIRE(w.state.do_string("old = CreateUnit('mex1', 1, 40, 10, 10) IssueUpgrade({old}, 'mex2')")
                .ok());
    osc::sim::Unit* old = nullptr;
    w.sim.entity_registry().for_each_unit(
        [&](osc::sim::Entity& e) { old = static_cast<osc::sim::Unit*>(&e); });
    REQUIRE(old);
    CHECK_FALSE(old->selection_inheritor());
    w.sim.tick();
    w.sim.tick();
    REQUIRE(old->is_building());
    CHECK(old->selection_inheritor() == old->build_target_id());
    REQUIRE(w.state.do_string("IssueClearCommands({old})").ok());
    w.sim.tick();
    CHECK_FALSE(old->is_building());
    CHECK_FALSE(old->selection_inheritor());
}

TEST_CASE("A structure given to another army keeps its ground under its replacement",
          "[occupancy]") {
    UnitWorld w;
    const auto& grid = w.sim.occupancy();
    REQUIRE(
        w.state.do_string("pgen = CreateUnit('pgen', 1, 40, 10, 10) ChangeUnitArmy(pgen, 2)").ok());
    w.sim.tick();
    int left = 0;
    w.sim.entity_registry().for_each_unit(
        [&](osc::sim::Entity& e) { left += static_cast<osc::sim::Unit&>(e).army() == 1 ? 1 : 0; });
    REQUIRE(left == 1);
    CHECK(grid.ground_at(39, 9));
    CHECK(grid.ground_at(40, 10));
}

TEST_CASE("A claim with no caps, a tree's or a wreck's, fills nothing, and its release clears "
          "nothing",
          "[occupancy]") {
    LuaGuard g;
    osc::sim::SimState sim(g.L, nullptr);
    sim.set_terrain(terrain(true));
    GroundOccupant land;
    land.caps = oc::kLand;
    land.rects.push_back({40, 10, 44, 14});
    GroundOccupant water;
    water.caps = oc::kWater;
    water.rects.push_back({10, 10, 14, 14});
    sim.occupy_ground(EntityId::of(101, 1), land);
    sim.occupy_ground(EntityId::of(102, 1), water);
    const auto cells = [&] {
        std::vector<bool> out;
        for (osc::i32 z = 0; z < 64; ++z) {
            for (osc::i32 x = 0; x < 64; ++x) {
                out.push_back(sim.occupancy().ground_at(x, z));
                out.push_back(sim.occupancy().water_at(x, z));
            }
        }
        return out;
    };
    const std::vector<bool> claimed = cells();
    // A wreck across both claims and the free ground between them.
    GroundOccupant wreck;
    wreck.rects.push_back({12, 12, 42, 13});
    sim.occupy_ground(EntityId::of(103, 1), wreck);
    CHECK(cells() == claimed);
    sim.release_ground(EntityId::of(103, 1));
    CHECK(cells() == claimed);
    CHECK(sim.ground_occupant_count() == 2);
    CHECK(sim.occupancy().ground_at(41, 12));
    CHECK(sim.occupancy().water_at(12, 12));
    CHECK_FALSE(sim.occupancy().ground_at(20, 12));
    CHECK_FALSE(sim.occupancy().water_at(20, 12));
}

TEST_CASE("The starting layer: air footprints fly, a beacon floats, the rest by the water",
          "[occupancy][layers]") {
    // Moho's Entity::GetStartingLayer with no layer asked for (faf-re), which
    // a unit's creation and Unit::Warp both read
    using osc::sim::starting_layer;
    const auto wet = terrain(true);
    const auto is = [](const char* got, const char* want) { return std::string(got) == want; };
    // An AIR footprint flies wherever it is; an experimental's starts on the ground
    CHECK(is(starting_layer(oc::kAir, false, *wet, 10.0f, 10.0f), "Air"));
    CHECK(is(starting_layer(oc::kAir, false, *wet, 40.0f, 10.0f), "Air"));
    CHECK(is(starting_layer(oc::kAir, true, *wet, 10.0f, 10.0f), "Land"));
    // Dry ground: Land, whatever else
    CHECK(is(starting_layer(oc::kLand | oc::kWater, false, *wet, 40.0f, 10.0f), "Land"));
    CHECK(is(starting_layer(oc::kLand, false, *wet, 40.0f, 10.0f, true), "Land"));
    // Under the water: a sub dives (not an experimental), a WATER footprint or a
    // FERRYBEACON floats, the rest stand on the seabed
    CHECK(is(starting_layer(oc::kSub | oc::kWater, false, *wet, 10.0f, 10.0f), "Sub"));
    CHECK(is(starting_layer(oc::kSub | oc::kWater, true, *wet, 10.0f, 10.0f), "Water"));
    CHECK(is(starting_layer(oc::kLand | oc::kWater, false, *wet, 10.0f, 10.0f), "Water"));
    CHECK(is(starting_layer(oc::kLand, false, *wet, 10.0f, 10.0f, true), "Water"));
    CHECK(is(starting_layer(oc::kLand | oc::kSeabed, false, *wet, 10.0f, 10.0f), "Seabed"));
    // No water on the map: Land
    const auto dry = terrain(false);
    CHECK(is(starting_layer(oc::kLand | oc::kSeabed, false, *dry, 10.0f, 10.0f), "Land"));
}

TEST_CASE("Stamps change with every write to the ground and water grids and every change to what "
          "footprints stand on",
          "[occupancy][prepare_move]") {
    OccupancyGrid grid(64, 64);
    const auto made = grid.stamp();
    const OccupancyGrid copy = grid;
    CHECK(copy.stamp() == made);
    grid.fill(oc::kLand, {1, 1, 2, 2}, true);
    CHECK(grid.stamp() != made);
    const auto filled = grid.stamp();
    grid.reserve({3, 3, 4, 4}, true); // what a footprint fits by is unchanged
    CHECK(grid.stamp() == filled);
    CHECK(OccupancyGrid(64, 64).stamp() != grid.stamp());

    auto t = terrain(true);
    auto stamp = t->stamp();
    const auto changed = [&] {
        const bool c = t->stamp() != stamp;
        stamp = t->stamp();
        return c;
    };
    REQUIRE(t->flatten(40, 10, 2, 2, 12.0f));
    CHECK(changed());
    t->set_flattenings({});
    CHECK(changed());
    t->set_terrain_types(std::vector<u8>(64 * 64, 1));
    CHECK(changed());
    t->set_blocking_types({});
    CHECK(changed());
    CHECK(terrain(true)->stamp() != t->stamp());
}

TEST_CASE("prepare_move's memo answers as a fresh search does, and searches again once the grid "
          "changes",
          "[occupancy][prepare_move]") {
    UnitWorld w;
    REQUIRE(w.state.do_string("CreateUnit('tank', 1, 50, 10, 20)").ok());
    osc::sim::Unit* tank = nullptr;
    w.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
        if (e.blueprint_id() == "tank") tank = static_cast<osc::sim::Unit*>(&e);
    });
    REQUIRE(tank);
    const OccupancyRect bounds = w.sim.move_bounds(0);
    osc::sim::PrepareMoveMemo memo;
    const auto ask = [&](osc::sim::Vector3 dest, osc::sim::PrepareMoveMemo* kept) {
        const bool ok = osc::sim::prepare_move(*tank, *w.sim.terrain(), w.sim.occupancy(), bounds,
                                               dest, 0, nullptr, {false}, kept);
        return std::pair{ok, dest};
    };
    // The memo's answer, checked against a search made afresh
    const auto same = [&](const osc::sim::Vector3& dest) {
        const auto fresh = ask(dest, nullptr);
        const auto kept = ask(dest, &memo);
        CHECK(kept.first == fresh.first);
        CHECK(kept.second.x == fresh.second.x);
        CHECK(kept.second.z == fresh.second.z);
        return fresh;
    };
    const osc::sim::Vector3 site{40.0f, 10.0f, 10.0f};
    // A place the tank fits: kept as asked, and asked again
    same(site);
    same(site);
    CHECK(memo.fits);
    // A power generator on it: the nearest place about it, as the memo keeps them
    REQUIRE(w.state.do_string("pgen = CreateUnit('pgen', 1, 40, 10, 10)").ok());
    const auto moved = same(site);
    CHECK(moved.first);
    CHECK((moved.second.x != site.x || moved.second.z != site.z));
    CHECK_FALSE(memo.fits);
    CHECK_FALSE(memo.found.empty());
    // Asked again with the tank elsewhere: the nearest of the kept places to where it is now
    same(site);
    tank->set_position({44.0f, 10.0f, 14.0f});
    same(site);
    tank->set_position({36.0f, 10.0f, 6.0f});
    same(site);
    // The generator gone, the grid changed: the memo searches again, and the place is free
    REQUIRE(w.state.do_string("moho.entity_methods.Destroy(pgen)").ok());
    w.sim.tick();
    const auto freed = same(site);
    CHECK(freed.second.x == site.x);
    CHECK(freed.second.z == site.z);
    CHECK(memo.fits);
    // A search with a test of its own is never kept
    memo = {};
    osc::sim::Vector3 dest = site;
    osc::sim::prepare_move(*tank, *w.sim.terrain(), w.sim.occupancy(), bounds, dest, 0, nullptr,
                           {true}, &memo);
    CHECK_FALSE(memo.set);
}

TEST_CASE("prepare_move takes the place nearest the unit as Moho measures it: in three "
          "dimensions, the place at height 0",
          "[occupancy][prepare_move]") {
    UnitWorld w;
    REQUIRE(w.state.do_string("CreateUnit('tank', 1, 40.500003814697265625, 20, 50.5)").ok());
    osc::sim::Unit* tank = nullptr;
    w.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
        if (e.blueprint_id() == "tank") {
            tank = static_cast<osc::sim::Unit*>(&e);
        }
    });
    REQUIRE(tank);
    REQUIRE(tank->position().x == std::nextafter(40.5f, 41.0f));
    REQUIRE(tank->position().y == 20.0f);
    const OccupancyRect bounds = w.sim.move_bounds(0);
    osc::sim::Vector3 dest{40.5f, 20.0f, 56.5f};
    REQUIRE(osc::sim::prepare_move(*tank, *w.sim.terrain(), w.sim.occupancy(), bounds, dest));
    CHECK(dest.x == 40.5f);
    CHECK(dest.y == 20.0f);
    CHECK(dest.z == 56.5f);
    // The places west and east of the kept-out column are a hair apart from the tank, the same
    // float once the height's 400 is added: the first tried, west, wins.
    const osc::sim::MoveExclusion column{40.25f, 50.25f, 40.75f, 62.75f};
    REQUIRE(osc::sim::prepare_move(*tank, *w.sim.terrain(), w.sim.occupancy(), bounds, dest, 1,
                                   &column));
    CHECK(dest.x == 39.5f);
    CHECK(dest.y == 0.0f);
    CHECK(dest.z == 55.5f);
}

TEST_CASE("A change log tells a region untouched only as far back as it remembers",
          "[occupancy][prepare_move]") {
    using osc::RectChangeLog;
    STATIC_REQUIRE(sizeof(RectChangeLog) <= 64);
    RectChangeLog log(10);
    CHECK_FALSE(log.unchanged_since(9, 0, 0, 4, 4)); // before the grid was made
    CHECK(log.unchanged_since(10, 0, 0, 4, 4));
    log.record(11, 4, 0, 6, 2);
    CHECK(log.unchanged_since(10, 0, 0, 4, 4)); // [0, 4) doesn't reach column 4
    CHECK_FALSE(log.unchanged_since(10, 0, 0, 5, 4));
    CHECK(log.unchanged_since(11, 0, 0, 5, 4)); // the change was seen
    log.record(12, 0, 0, 2, 2, OccupancyGrid::kGroundGrid);
    CHECK(log.unchanged_since(11, 0, 0, 1, 1, OccupancyGrid::kWaterGrid)); // another layer
    CHECK_FALSE(log.unchanged_since(11, 0, 0, 1, 1, OccupancyGrid::kGroundGrid));
    CHECK_FALSE(log.unchanged_since(11, 0, 0, 1, 1)); // any layer
    log.forget_all(20);
    CHECK_FALSE(log.unchanged_since(11, 100, 100, 101, 101));
    CHECK(log.unchanged_since(20, 0, 0, 5, 4));
    for (u64 s = 21; s < 21 + RectChangeLog::kSize; ++s) log.record(s, 100, 100, 101, 101);
    CHECK(log.unchanged_since(20, 0, 0, 5, 4));                // every change since is still kept
    log.record(21 + RectChangeLog::kSize, 100, 100, 101, 101); // the oldest, 21, is dropped
    CHECK_FALSE(log.unchanged_since(20, 0, 0, 5, 4));
    CHECK(log.unchanged_since(21, 0, 0, 5, 4));
}

TEST_CASE("prepare_move's memo stands through changes away from the cells it read, not near them",
          "[occupancy][prepare_move]") {
    UnitWorld w;
    REQUIRE(w.state.do_string("CreateUnit('tank', 1, 50, 10, 20)").ok());
    REQUIRE(w.state.do_string("CreateUnit('pgen', 1, 40, 10, 10)").ok());
    osc::sim::Unit* tank = nullptr;
    w.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
        if (e.blueprint_id() == "tank") tank = static_cast<osc::sim::Unit*>(&e);
    });
    REQUIRE(tank);
    const OccupancyRect bounds = w.sim.move_bounds(0);
    const osc::sim::Vector3 site{40.0f, 10.0f, 10.0f};
    osc::sim::PrepareMoveMemo memo;
    const auto ask = [&] {
        osc::sim::Vector3 dest = site;
        const bool ok = osc::sim::prepare_move(*tank, *w.sim.terrain(), w.sim.occupancy(), bounds,
                                               dest, 0, nullptr, {false}, &memo);
        return std::pair{ok, dest};
    };
    REQUIRE(ask().first);
    REQUIRE_FALSE(memo.fits);
    REQUIRE_FALSE(memo.found.empty());
    // A marker among the kept places, where the tank stands: an answer from the memo takes it
    // (the nearest), a search made afresh never finds it.
    const osc::sim::Vector3 marker{tank->position().x, 10.0f, tank->position().z};
    const auto from_memo = [&] {
        const auto [ok, dest] = ask();
        return ok && dest.x == marker.x && dest.z == marker.z;
    };
    memo.found.push_back(marker);
    CHECK(from_memo());
    // Away from the cells it read: the grid's stamp moves on, the memo stands and moves with it.
    const auto before = w.sim.occupancy().stamp();
    w.sim.occupy_cells(oc::kLand, {2, 50, 4, 52}, true);
    CHECK(w.sim.occupancy().stamp() != before);
    CHECK(from_memo());
    CHECK(memo.grid_stamp == w.sim.occupancy().stamp());
    REQUIRE(w.sim.terrain()->flatten(2, 40, 2, 2, 12.0f));
    CHECK(from_memo());
    CHECK(memo.terrain_stamp == w.sim.terrain()->stamp());
    // A reservation, which this search doesn't read, changes no stamp.
    const OccupancyRect inside{memo.read.x0 + 1, memo.read.z0 + 1, memo.read.x0 + 2,
                               memo.read.z0 + 2};
    const auto reserved = w.sim.occupancy().stamp();
    w.sim.reserve_ground(inside, true);
    CHECK(w.sim.occupancy().stamp() == reserved);
    CHECK(from_memo());
    // The water grid there, which a land unit's search doesn't read either: the memo stands.
    w.sim.occupy_cells(oc::kWater, inside, true);
    CHECK(w.sim.occupancy().stamp() != reserved);
    CHECK(from_memo());
    // The ground grid in the cells it read: a search afresh.
    w.sim.occupy_cells(oc::kLand, inside, true);
    CHECK_FALSE(from_memo());
    memo.found.push_back(marker);
    CHECK(from_memo());
    REQUIRE(w.sim.terrain()->flatten(inside.x0, inside.z0, 1, 1, 12.0f));
    CHECK_FALSE(from_memo());
    // At the edge of the cells it read: a write just past it leaves the memo, one just within
    // doesn't.
    memo.found.push_back(marker);
    CHECK(from_memo());
    REQUIRE(memo.read.x1 < 63);
    const auto row = (memo.read.z0 + memo.read.z1) / 2;
    w.sim.occupy_cells(oc::kLand, {memo.read.x1, row, memo.read.x1 + 1, row + 1}, true);
    CHECK(from_memo());
    w.sim.occupy_cells(oc::kLand, {memo.read.x1 - 1, row, memo.read.x1, row + 1}, true);
    CHECK_FALSE(from_memo());
    // A change everywhere at once (which terrain types block): a search afresh.
    memo.found.push_back(marker);
    CHECK(from_memo());
    w.sim.terrain()->set_blocking_types({});
    CHECK_FALSE(from_memo());
    // More changes since than the log keeps, however far away: a search afresh.
    memo.found.push_back(marker);
    CHECK(from_memo());
    for (size_t k = 0; k <= osc::RectChangeLog::kSize; ++k)
        w.sim.occupy_cells(oc::kLand, {2, 60, 3, 61}, k % 2 == 0);
    CHECK_FALSE(from_memo());
}

TEST_CASE(
    "PrepareMoveCache shares searches across units, normalizes step, and respects change logs",
    "[occupancy][prepare_move]") {
    UnitWorld w;
    REQUIRE(w.state.do_string("CreateUnit('tank', 1, 50, 10, 10)").ok());
    REQUIRE(w.state.do_string("CreateUnit('tank', 1, 30, 10, 10)").ok());
    REQUIRE(w.state.do_string("CreateUnit('pgen', 1, 40, 10, 10)").ok());
    std::vector<osc::sim::Unit*> tanks;
    w.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
        if (e.blueprint_id() == "tank") tanks.push_back(static_cast<osc::sim::Unit*>(&e));
    });
    REQUIRE(tanks.size() == 2);
    osc::sim::Unit* east = tanks[0]->position().x > tanks[1]->position().x ? tanks[0] : tanks[1];
    osc::sim::Unit* west = east == tanks[0] ? tanks[1] : tanks[0];

    const OccupancyRect bounds = w.sim.move_bounds(0);
    const osc::sim::Vector3 site{40.0f, 10.0f, 10.0f};
    osc::sim::PrepareMoveCache cache;

    // Uncached references for east and west units (different nearest passing positions).
    osc::sim::Vector3 ref_east = site;
    osc::sim::Vector3 ref_west = site;
    REQUIRE(osc::sim::prepare_move(*east, *w.sim.terrain(), w.sim.occupancy(), bounds, ref_east, 0,
                                   nullptr, {false}));
    REQUIRE(osc::sim::prepare_move(*west, *w.sim.terrain(), w.sim.occupancy(), bounds, ref_west, 0,
                                   nullptr, {false}));
    REQUIRE(ref_east.x != ref_west.x);

    // First query misses and populates cache; second unit hits the same entry and still picks
    // its own nearest place.
    osc::sim::Vector3 got_east = site;
    REQUIRE(osc::sim::prepare_move(*east, *w.sim.terrain(), w.sim.occupancy(), bounds, got_east, 0,
                                   nullptr, {false}, cache));
    CHECK(cache.misses() == 1);
    CHECK(cache.hits() == 0);
    CHECK(got_east.x == ref_east.x);
    CHECK(got_east.z == ref_east.z);

    osc::sim::Vector3 got_west = site;
    REQUIRE(osc::sim::prepare_move(*west, *w.sim.terrain(), w.sim.occupancy(), bounds, got_west, 0,
                                   nullptr, {false}, cache));
    CHECK(cache.misses() == 1);
    CHECK(cache.hits() == 1);
    CHECK(got_west.x == ref_west.x);
    CHECK(got_west.z == ref_west.z);

    // Explicit step == side * 2 normalizes to the same key as step == 0.
    const osc::i32 side =
        std::max<osc::i32>(std::max(east->footprint().size_x, east->footprint().size_z), 1);
    osc::sim::Vector3 got_norm = site;
    REQUIRE(osc::sim::prepare_move(*east, *w.sim.terrain(), w.sim.occupancy(), bounds, got_norm,
                                   side * 2, nullptr, {false}, cache));
    CHECK(cache.misses() == 1);
    CHECK(cache.hits() == 2);
    CHECK(got_norm.x == ref_east.x);
    CHECK(got_norm.z == ref_east.z);

    // Off-region ground change and in-region water change leave land cache entry valid.
    w.sim.occupy_cells(oc::kLand, {2, 50, 4, 52}, true);
    w.sim.occupy_cells(oc::kWater, {39, 9, 41, 11}, true);
    osc::sim::Vector3 got_after_far = site;
    REQUIRE(osc::sim::prepare_move(*east, *w.sim.terrain(), w.sim.occupancy(), bounds,
                                   got_after_far, 0, nullptr, {false}, cache));
    CHECK(cache.misses() == 1);
    CHECK(cache.hits() == 3);

    // In-region ground change invalidates the cached search and recomputes identically.
    w.sim.occupy_cells(oc::kLand, {40, 10, 44, 14}, true);
    osc::sim::Vector3 ref_after = site;
    osc::sim::Vector3 got_after = site;
    REQUIRE(osc::sim::prepare_move(*east, *w.sim.terrain(), w.sim.occupancy(), bounds, ref_after, 0,
                                   nullptr, {false}));
    REQUIRE(osc::sim::prepare_move(*east, *w.sim.terrain(), w.sim.occupancy(), bounds, got_after, 0,
                                   nullptr, {false}, cache));
    CHECK(cache.misses() == 2);
    CHECK(got_after.x == ref_after.x);
    CHECK(got_after.z == ref_after.z);

    // Tests/exclusions bypass cache without mutating stats.
    const u64 hits_before = cache.hits();
    const u64 misses_before = cache.misses();
    osc::sim::Vector3 dest_res = site;
    osc::sim::prepare_move(*east, *w.sim.terrain(), w.sim.occupancy(), bounds, dest_res, 0, nullptr,
                           {true}, cache);
    CHECK(cache.hits() == hits_before);
    CHECK(cache.misses() == misses_before);

    // clear() resets entries and counters.
    cache.clear();
    CHECK(cache.size() == 0);
    CHECK(cache.hits() == 0);
    CHECK(cache.misses() == 0);
}

TEST_CASE("Terrain 1x1 map_caps LUT and fused multi-cell map_caps match direct corners across "
          "deformations and non-pow2 scales",
          "[occupancy]") {
    // Reference matching Moho's unoptimized OCCUPY_MobileCheck corner scan (verbatim pre-LUT).
    const auto direct_ref = [](const Footprint& f, const osc::map::Terrain& t, int x0,
                               int z0) -> u8 {
        const auto& hm = t.heightmap();
        const int width = static_cast<int>(hm.grid_width());
        const int depth = static_cast<int>(hm.grid_height());
        const bool single = std::max(f.size_x, f.size_z) == 1;
        const int x1 = x0 + (single ? 1 : f.size_x);
        const int z1 = z0 + (single ? 1 : f.size_z);
        if (x0 < 0 || z0 < 0 || x1 > width - 1 || z1 > depth - 1) return 0;
        const auto height = [&](int x, int z) {
            return hm.get_height_at_grid(static_cast<osc::u32>(x), static_cast<osc::u32>(z));
        };
        f32 lowest = height(x0, z0);
        f32 highest = lowest;
        if (single && t.is_blocking_cell(x0, z0)) return 0;
        for (int z = z0; z <= z1; ++z) {
            for (int x = x0; x <= x1; ++x) {
                const f32 y = height(x, z);
                lowest = std::min(lowest, y);
                highest = std::max(highest, y);
                if (!single && t.is_blocking_cell(x, z)) return 0;
            }
        }
        const f32 water = t.has_water() ? t.water_elevation() : -10000.0f;
        u8 caps = f.caps;
        constexpr u8 kLandSeabed = oc::kLand | oc::kSeabed;
        constexpr u8 kWaterSubSeabed = oc::kWater | oc::kSub | oc::kSeabed;
        if (f.min_water_depth > water - highest) caps &= static_cast<u8>(~kWaterSubSeabed);
        if (water - lowest > f.max_water_depth) caps &= static_cast<u8>(~kLandSeabed);
        if ((caps & kLandSeabed) != 0 && f.max_slope != 0.0f) {
            f32 step = 0.0f;
            for (int z = z0; z <= z1; ++z)
                for (int x = x0 + 1; x <= x1; ++x)
                    step = std::max(step, std::fabs(height(x, z) - height(x - 1, z)));
            for (int x = x0; x <= x1; ++x)
                for (int z = z0 + 1; z <= z1; ++z)
                    step = std::max(step, std::fabs(height(x, z) - height(x, z - 1)));
            if (step > f.max_slope) caps &= static_cast<u8>(~kLandSeabed);
        }
        return caps;
    };

    const Footprint fp1_land = fp(1, oc::kLand, 0.05f, 0.0f, 0.75f);
    const Footprint fp4_amp = fp(4, oc::kLand | oc::kSeabed, 25.0f, 0.0f, 0.75f);
    const std::array<Footprint, 6> fps{fp1_land,       kWaterLand1x1, kVehicle2x2,
                                       kAmphibious3x3, kWater3x3,     fp4_amp};

    const auto verify_all = [&](const osc::map::Terrain& t) {
        const int w = static_cast<int>(t.map_width());
        const int h = static_cast<int>(t.map_height());
        for (const auto& f : fps) {
            for (int z = 0; z < h; ++z) {
                for (int x = 0; x < w; ++x) {
                    const u8 got = osc::sim::map_caps(f, t, x, z);
                    const u8 want = direct_ref(f, t, x, z);
                    REQUIRE(got == want);
                }
            }
        }
    };

    // Power-of-two heightmap (standard FA 1/128 scale) with gentle slope + cliff + water.
    auto t = terrain(true);
    REQUIRE(t->has_pow2_scale());
    verify_all(*t);

    // Flattened ground, and the cells at its edge.
    REQUIRE(t->flatten(38, 8, 4, 4, 13.5f));
    verify_all(*t);

    // Blocking terrain types.
    std::vector<u8> types(64 * 64, 1);
    types[12 * 64 + 42] = 9;
    types[20 * 64 + 15] = 9;
    t->set_terrain_types(std::move(types));
    std::array<bool, 256> blocking{};
    blocking[9] = true;
    t->set_blocking_types(blocking);
    verify_all(*t);

    // Ground copied over another terrain's.
    auto t2 = terrain(true);
    verify_all(*t2);
    t2->copy_deformations_from(*t);
    verify_all(*t2);

    // The ground reset.
    t->set_flattenings({});
    verify_all(*t);

    // A scale that is no power of two is compared in floats (CellCapsF32).
    std::vector<osc::u16> np2_heights(33 * 33);
    for (int z = 0; z <= 32; ++z) {
        for (int x = 0; x <= 32; ++x) {
            np2_heights[static_cast<size_t>(z) * 33 + static_cast<size_t>(x)] =
                static_cast<osc::u16>((x * 37 + z * 53) % 1500);
        }
    }
    osc::map::Terrain np2(osc::map::Heightmap(32, 32, 0.01f, std::move(np2_heights)), 5.0f, true);
    REQUIRE_FALSE(np2.has_pow2_scale());
    verify_all(np2);
    REQUIRE(np2.flatten(10, 10, 3, 3, 7.25f));
    verify_all(np2);
}

TEST_CASE("Bit-packed OccupancyGrid matches byte reference across narrow, word-boundary, and wide "
          "widths",
          "[occupancy]") {
    for (const osc::u32 width : {1u, 7u, 63u, 64u, 65u, 128u, 129u, 257u}) {
        const osc::u32 height = 10u;
        INFO("width=" << width);
        OccupancyGrid grid(width, height);
        std::vector<u8> ref_g(static_cast<size_t>(width) * height, 0);
        std::vector<u8> ref_w(static_cast<size_t>(width) * height, 0);
        std::vector<u8> ref_r(static_cast<size_t>(width) * height, 0);

        const auto ref_set = [&](std::vector<u8>& buf, const OccupancyRect& r, bool on) {
            const osc::i32 x0 = std::max(r.x0, 0);
            const osc::i32 z0 = std::max(r.z0, 0);
            const osc::i32 x1 = std::min(r.x1, static_cast<osc::i32>(width));
            const osc::i32 z1 = std::min(r.z1, static_cast<osc::i32>(height));
            for (osc::i32 z = z0; z < z1; ++z)
                for (osc::i32 x = x0; x < x1; ++x)
                    buf[static_cast<size_t>(z) * width + static_cast<size_t>(x)] = on ? 1 : 0;
        };
        const auto ref_any = [&](const std::vector<u8>& buf, const OccupancyRect& r) {
            if (r.x0 < 0 || r.z0 < 0 || r.x1 > static_cast<osc::i32>(width) ||
                r.z1 > static_cast<osc::i32>(height))
                return true;
            for (osc::i32 z = r.z0; z < r.z1; ++z)
                for (osc::i32 x = r.x0; x < r.x1; ++x)
                    if (buf[static_cast<size_t>(z) * width + static_cast<size_t>(x)] != 0)
                        return true;
            return false;
        };
        const auto ref_res = [&](const OccupancyRect& r, const OccupancyRect& own) {
            const osc::i32 x0 = std::max(r.x0, 0);
            const osc::i32 z0 = std::max(r.z0, 0);
            const osc::i32 x1 = std::min(r.x1, static_cast<osc::i32>(width));
            const osc::i32 z1 = std::min(r.z1, static_cast<osc::i32>(height));
            for (osc::i32 z = z0; z < z1; ++z) {
                for (osc::i32 x = x0; x < x1; ++x) {
                    if (x >= own.x0 && x < own.x1 && z >= own.z0 && z < own.z1) continue;
                    if (ref_r[static_cast<size_t>(z) * width + static_cast<size_t>(x)] != 0)
                        return true;
                }
            }
            return false;
        };

        const std::vector<OccupancyRect> ops = {
            {0, 0, 1, 1},
            {static_cast<osc::i32>(width) - 1, 1, static_cast<osc::i32>(width), 2},
            {0, 2, static_cast<osc::i32>(width), 3},
            {60, 3, 68, 5},
            {63, 4, 65, 6},
            {64, 5, 128, 7},
            {10, 6, 150, 8},
            {-2, 7, 3, 9},
            {static_cast<osc::i32>(width) - 2, 8, static_cast<osc::i32>(width) + 3, 10},
        };
        for (size_t i = 0; i < ops.size(); ++i) {
            const u8 caps =
                (i % 3 == 0) ? oc::kLand : (i % 3 == 1 ? oc::kWater : (oc::kLand | oc::kWater));
            grid.fill(caps, ops[i], true);
            if ((caps & oc::kLand) != 0) ref_set(ref_g, ops[i], true);
            if ((caps & oc::kWater) != 0) ref_set(ref_w, ops[i], true);
            grid.reserve(ops[i], true);
            ref_set(ref_r, ops[i], true);
        }
        // Clear a straddling sub-rect across word boundary.
        const OccupancyRect clear_r{62, 2, 66, 7};
        grid.fill(oc::kLand | oc::kWater, clear_r, false);
        ref_set(ref_g, clear_r, false);
        ref_set(ref_w, clear_r, false);
        grid.reserve(clear_r, false);
        ref_set(ref_r, clear_r, false);

        const std::vector<OccupancyRect> queries = {
            {0, 0, 0, 0},
            {-1, 0, 1, 1},
            {0, 0, static_cast<osc::i32>(width) + 1, 1},
            {0, 0, 1, 1},
            {0, 2, static_cast<osc::i32>(width), 3},
            {60, 2, 68, 7},
            {62, 2, 66, 7},
            {63, 3, 65, 5},
            {64, 5, 128, 7},
            {0, 0, static_cast<osc::i32>(width), static_cast<osc::i32>(height)},
        };
        for (const OccupancyRect& q : queries) {
            REQUIRE(grid.ground_any(q) == ref_any(ref_g, q));
            REQUIRE(grid.water_any(q) == ref_any(ref_w, q));
            REQUIRE(grid.reserved_any(q) == ref_res(q, {}));
            for (const OccupancyRect& own :
                 {OccupancyRect{60, 2, 68, 6}, OccupancyRect{0, 0, 64, 5},
                  OccupancyRect{64, 5, 129, 8}}) {
                REQUIRE(grid.reserved_any(q, own) == ref_res(q, own));
            }
        }
        for (osc::i32 z = 0; z < static_cast<osc::i32>(height); ++z) {
            for (osc::i32 x = 0; x < static_cast<osc::i32>(width); ++x) {
                const size_t idx = static_cast<size_t>(z) * width + static_cast<size_t>(x);
                REQUIRE(grid.ground_at(x, z) == (ref_g[idx] != 0));
                REQUIRE(grid.water_at(x, z) == (ref_w[idx] != 0));
            }
        }
    }
}
