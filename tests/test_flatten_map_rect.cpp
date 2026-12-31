#include <catch2/catch_test_macros.hpp>

#include "blueprints/blueprint_store.hpp"
#include "blueprints/footprint.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/pathfinding_grid.hpp"
#include "map/terrain.hpp"
#include "sim/game_setup.hpp"
#include "sim/path_finder.hpp"
#include "sim/path_search.hpp"
#include "sim/path_tables.hpp"
#include "sim/saved_game.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

extern "C" {
#include <lua.h>
}

#include <memory>
#include <string>
#include <vector>

using osc::f32;

namespace {

constexpr f32 kScale = 1.0f / 128.0f;

/// A map sloping up eastwards, a unit of height each grid point.
std::unique_ptr<osc::map::Terrain> slope(osc::u32 width = 64, osc::u32 height = 64) {
    std::vector<osc::u16> heights(static_cast<size_t>(width + 1) * (height + 1));
    for (osc::u32 z = 0; z <= height; ++z) {
        for (osc::u32 x = 0; x <= width; ++x) {
            heights[static_cast<size_t>(z) * (width + 1) + x] =
                static_cast<osc::u16>(static_cast<f32>(x) / kScale);
        }
    }
    return std::make_unique<osc::map::Terrain>(osc::map::Heightmap(width, height, kScale, heights),
                                               0.0f, false);
}

/// A flat 64 x 64 seabed at height 0 under water 4 deep.
std::unique_ptr<osc::map::Terrain> sea() {
    std::vector<osc::u16> heights(65 * 65, 0);
    return std::make_unique<osc::map::Terrain>(osc::map::Heightmap(64, 64, kScale, heights), 4.0f,
                                               true);
}

/// Level at height 10 but for a pit at (20, 20), 2 high, and a peak at (40, 40), 30 high.
osc::map::Heightmap pit_and_peak() {
    std::vector<osc::u16> heights(65 * 65, static_cast<osc::u16>(10.0f / kScale));
    heights[20 * 65 + 20] = static_cast<osc::u16>(2.0f / kScale);
    heights[40 * 65 + 40] = static_cast<osc::u16>(30.0f / kScale);
    return {64, 64, kScale, heights};
}

/// Level at 7900 units but for the corners of cell (x, 10): SCMP_013's of cell (223, 126), under
/// the first factory of 0908222118_Winter_Duel.
std::unique_ptr<osc::map::Terrain> winter_duel_cell(osc::u32 x = 10, osc::u32 width = 64,
                                                    osc::u32 height = 64) {
    const size_t row = width + 1;
    std::vector<osc::u16> heights(row * (height + 1), 7900);
    heights[10 * row + x] = 7909;
    heights[10 * row + x + 1] = 7915;
    heights[11 * row + x] = 7902;
    heights[11 * row + x + 1] = 7911;
    return std::make_unique<osc::map::Terrain>(osc::map::Heightmap(width, height, kScale, heights),
                                               0.0f, false);
}

struct World {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    explicit World(std::unique_ptr<osc::map::Terrain> terrain = slope()) {
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        sim.set_terrain(std::move(terrain));
        sim.add_army("ARMY_1", "ARMY_1");
    }

    /// The default pathing's grid cell (gx, gz), for a land unit
    bool land_passes(osc::u32 gx, osc::u32 gz) const {
        return sim.pathfinding_grid()->is_passable_for(gx, gz, "Land");
    }

    f32 height(int x, int z) const {
        return sim.terrain()->heightmap().get_height_at_grid(static_cast<osc::u32>(x),
                                                             static_cast<osc::u32>(z));
    }
};

/// Unit blueprint `bp` (a Lua table with its BlueprintId), its units made by the script class
/// `script` (a Lua expression).
void add_unit_type(World& w, const std::string& bp, const std::string& script) {
    lua_State* L = w.state.raw();
    REQUIRE(w.state.do_string("return " + bp).ok());
    lua_pushstring(L, "BlueprintId");
    lua_rawget(L, -2);
    const std::string id = lua_tostring(L, -1);
    lua_pop(L, 1);
    w.store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
    lua_pop(L, 1);
    w.store.expose_to_lua(L);
    REQUIRE(w.state.do_string("UnitClass = " + script + " UnitClass.__index = UnitClass").ok());
    lua_pushstring(L, "__osc_unit_script_classes");
    lua_newtable(L);
    lua_pushstring(L, id.c_str());
    lua_getglobal(L, "UnitClass");
    lua_rawset(L, -3);
    lua_rawset(L, LUA_REGISTRYINDEX);
}

const char* const kPlain = "setmetatable({}, {__index = moho.unit_methods})";

f32 unit_y(World& w) {
    f32 y = -1.0f;
    w.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) { y = e.pending_position().y; });
    return y;
}

void tick(World& w) {
    lua_settop(w.state.raw(), 0);
    w.sim.tick();
}

} // namespace

TEST_CASE("FlattenMapRect sets the grid points from (x, z) to (x + sx, z + sz)", "[terrain]") {
    World w;
    REQUIRE(w.state.do_string("FlattenMapRect(10, 20, 3, 2, 7.5)").ok());
    for (int z = 20; z <= 22; ++z) {
        for (int x = 10; x <= 13; ++x) {
            INFO(x << ", " << z);
            CHECK(w.height(x, z) == 7.5f);
        }
    }
    CHECK(w.height(9, 21) == 9.0f);
    CHECK(w.height(14, 21) == 14.0f);
    CHECK(w.height(11, 19) == 11.0f);
    CHECK(w.height(11, 23) == 11.0f);
    CHECK(w.sim.terrain()->get_terrain_height(11.5f, 21.5f) == 7.5f);
}

TEST_CASE("FlattenMapRect stops short of the map's last points and truncates to its units",
          "[terrain]") {
    World w;
    REQUIRE(w.state.do_string("FlattenMapRect(62, 62, 4, 4, 3.0039)").ok());
    CHECK(w.height(62, 62) == 3.0f);
    CHECK(w.height(63, 63) == 3.0f);
    CHECK(w.height(64, 63) == 64.0f);
    CHECK(w.height(63, 64) == 63.0f);
    REQUIRE(w.state.do_string("FlattenMapRect(64, 10, 1, 1, 3)").ok());
    CHECK(w.height(64, 10) == 64.0f);
    CHECK(w.sim.terrain()->flattenings().size() == 1);
}

TEST_CASE("On a map wider than tall FlattenMapRect sets no point at or past the field's height",
          "[terrain]") {
    World w(slope(64, 32));
    REQUIRE(w.state.do_string("FlattenMapRect(30, 10, 4, 2, 7.5)").ok());
    for (int z = 10; z <= 12; ++z) {
        for (int x = 30; x <= 34; ++x) {
            INFO(x << ", " << z);
            CHECK(w.height(x, z) == (x <= 32 ? 7.5f : static_cast<f32>(x)));
        }
    }
    REQUIRE(w.state.do_string("FlattenMapRect(40, 10, 2, 2, 7.5)").ok());
    for (int z = 10; z <= 12; ++z) {
        for (int x = 40; x <= 42; ++x) {
            INFO(x << ", " << z);
            CHECK(w.height(x, z) == static_cast<f32>(x));
        }
    }
    CHECK(w.sim.terrain()->get_terrain_height(41.5f, 11.5f) == 41.5f);
    CHECK(w.sim.terrain()->flattenings().size() == 2);
}

TEST_CASE("On a map taller than wide FlattenMapRect stops short of the last column as on a square",
          "[terrain]") {
    World w(slope(32, 64));
    REQUIRE(w.state.do_string("FlattenMapRect(30, 40, 4, 4, 3)").ok());
    CHECK(w.height(30, 40) == 3.0f);
    CHECK(w.height(31, 44) == 3.0f);
    CHECK(w.height(32, 44) == 32.0f);
    CHECK(w.height(31, 45) == 31.0f);
}

TEST_CASE("FlattenMapRect filling the lowest point raises the floor a fall past the ground ends on",
          "[terrain]") {
    World w(std::make_unique<osc::map::Terrain>(pit_and_peak(), 0.0f, false));
    const osc::map::Terrain& terrain = *w.sim.terrain();
    REQUIRE(terrain.heightmap().min_height() == 2.0f);
    REQUIRE(w.state.do_string("FlattenMapRect(19, 19, 2, 2, 10)").ok());
    CHECK(terrain.heightmap().min_height() == 10.0f);
    const auto t = terrain.surface_intersect(-5.0f, 30.0f, 10.0f, 0.0f, -1.0f, 0.0f, 100.0f);
    REQUIRE(t);
    CHECK(*t == 20.0f);
}

TEST_CASE("FlattenMapRect levelling the highest point lowers the ground's top", "[terrain]") {
    World w(std::make_unique<osc::map::Terrain>(pit_and_peak(), 0.0f, false));
    const osc::map::Heightmap& ground = w.sim.terrain()->heightmap();
    REQUIRE(ground.max_height() == 30.0f);
    REQUIRE(w.state.do_string("FlattenMapRect(39, 39, 2, 2, 10)").ok());
    CHECK(ground.max_height() == 10.0f);
    CHECK(ground.min_height() == 2.0f);
}

TEST_CASE("Ground copied over other ground takes its lowest and highest points", "[terrain]") {
    osc::map::Heightmap flattened = pit_and_peak();
    flattened.set_rect(19, 19, 22, 22, 10.0f);
    flattened.set_rect(39, 39, 42, 42, 10.0f);
    osc::map::Heightmap drawn = pit_and_peak();
    drawn.copy_rect(flattened, 0, 0, 65, 65);
    CHECK(drawn.min_height() == 10.0f);
    CHECK(drawn.max_height() == 10.0f);
}

TEST_CASE("FlattenMapRect sets a land unit about the rect on the new ground on its next move",
          "[terrain]") {
    osc::sim::GameSetup game;
    game.scenario = "/maps/test/test_scenario.lua";
    game.seed = 3;
    World w;
    w.sim.set_game_setup(game);
    add_unit_type(w,
                  "{BlueprintId = 'tank', Categories = {'LAND'}, Defense = {MaxHealth = 100},"
                  " Footprint = {SizeX = 1, SizeZ = 1}, SizeX = 1, SizeY = 1, SizeZ = 1,"
                  " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 1}}",
                  kPlain);
    REQUIRE(w.state.do_string("CreateUnit('tank', 1, 30.5, 30, 30.5)").ok());
    tick(w);
    const f32 on_slope = unit_y(w);
    REQUIRE(on_slope > 29.0f);
    REQUIRE(w.state.do_string("FlattenMapRect(28, 28, 4, 4, 12)").ok());
    CHECK(unit_y(w) == on_slope);
    tick(w);
    CHECK(unit_y(w) == 12.0f);
}

TEST_CASE("With the default pathing FlattenMapRect sets a land unit on the new ground at once",
          "[terrain]") {
    World w;
    w.sim.set_moho_pathing(false);
    add_unit_type(w,
                  "{BlueprintId = 'tank', Categories = {'LAND'}, Defense = {MaxHealth = 100},"
                  " Footprint = {SizeX = 1, SizeZ = 1}, SizeX = 1, SizeY = 1, SizeZ = 1,"
                  " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 1}}",
                  kPlain);
    REQUIRE(w.state.do_string("CreateUnit('tank', 1, 30.5, 30, 30.5)").ok());
    REQUIRE(w.state.do_string("FlattenMapRect(28, 28, 4, 4, 12)").ok());
    CHECK(unit_y(w) == 12.0f);
}

TEST_CASE("FlattenMapRect warps a structure about the rect onto the new ground at once",
          "[terrain]") {
    World w;
    add_unit_type(w,
                  "{BlueprintId = 'wall', Categories = {'STRUCTURE'}, Defense = {MaxHealth = 100},"
                  " Footprint = {SizeX = 1, SizeZ = 1}, SizeX = 1, SizeY = 1, SizeZ = 1,"
                  " Physics = {MotionType = 'RULEUMT_None'}}",
                  kPlain);
    REQUIRE(w.state.do_string("CreateUnit('wall', 1, 30.5, 30, 30.5)").ok());
    REQUIRE(unit_y(w) == 30.5f);
    REQUIRE(w.state.do_string("FlattenMapRect(28, 28, 4, 4, 12)").ok());
    CHECK(unit_y(w) == 12.0f);
}

TEST_CASE("A structure flattening its skirt stands at its height cut to the heightfield's unit",
          "[terrain]") {
    World w(winter_duel_cell());
    add_unit_type(w,
                  "{BlueprintId = 'factory', Categories = {'STRUCTURE'},"
                  " Defense = {MaxHealth = 100}, Footprint = {SizeX = 1, SizeZ = 1},"
                  " SizeX = 1, SizeY = 1, SizeZ = 1, Physics = {MotionType = 'RULEUMT_None'}}",
                  "setmetatable({OnCreate = function(self)"
                  " FlattenMapRect(8, 8, 5, 5, moho.entity_methods.GetPosition(self)[2]) end},"
                  " {__index = moho.unit_methods})");
    REQUIRE(w.sim.terrain()->get_terrain_height(10.5f, 10.5f) == 61.791015625f);
    REQUIRE(w.state.do_string("CreateUnit('factory', 1, 10.5, 0, 10.5)").ok());
    CHECK(unit_y(w) == 61.7890625f); // retail's, 0x42772800
}

TEST_CASE("A structure past a wide map's height flattens nothing and stands on the ground there",
          "[terrain]") {
    World w(winter_duel_cell(40, 64, 32));
    add_unit_type(w,
                  "{BlueprintId = 'factory', Categories = {'STRUCTURE'},"
                  " Defense = {MaxHealth = 100}, Footprint = {SizeX = 1, SizeZ = 1},"
                  " SizeX = 1, SizeY = 1, SizeZ = 1, Physics = {MotionType = 'RULEUMT_None'}}",
                  "setmetatable({OnCreate = function(self)"
                  " FlattenMapRect(38, 8, 5, 5, moho.entity_methods.GetPosition(self)[2]) end},"
                  " {__index = moho.unit_methods})");
    REQUIRE(w.state.do_string("CreateUnit('factory', 1, 40.5, 0, 10.5)").ok());
    CHECK(unit_y(w) == 61.791015625f);
    CHECK(w.height(40, 10) == 7909.0f * kScale);
    CHECK(w.height(41, 11) == 7911.0f * kScale);
}

TEST_CASE("A load restores the saved game's flattened ground over the boot's", "[terrain]") {
    osc::sim::GameSetup game;
    game.scenario = "/maps/test/test_scenario.lua";
    game.seed = 3;
    World saved;
    saved.sim.set_game_setup(game);
    REQUIRE(saved.state.do_string("FlattenMapRect(10, 10, 2, 2, 4)").ok());
    lua_settop(saved.state.raw(), 0);
    saved.sim.set_recording(true);
    saved.sim.tick();
    const osc::sim::SavedGame save = osc::sim::save_game(saved.sim, "flattened");
    REQUIRE_FALSE(save.snapshot.empty());

    World loaded;
    loaded.sim.set_game_setup(game);
    REQUIRE(loaded.state.do_string("FlattenMapRect(40, 40, 2, 2, 1)").ok());
    lua_settop(loaded.state.raw(), 0);
    const std::string err = osc::sim::load_snapshot(loaded.sim, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    CHECK(loaded.height(11, 11) == 4.0f);
    CHECK(loaded.height(41, 41) == 41.0f);
    CHECK(loaded.sim.terrain()->flattenings().size() == 1);
}

TEST_CASE("Flattened ground is the look-ahead's highest ground, until it is reset", "[terrain]") {
    World w;
    const auto& hm = w.sim.terrain()->heightmap();
    const f32 before = hm.look_ahead_max(11.0f, 11.0f, 8.0f);
    REQUIRE(before < 100.0f);
    REQUIRE(w.state.do_string("FlattenMapRect(10, 10, 2, 2, 100)").ok());
    CHECK(hm.look_ahead_max(11.0f, 11.0f, 8.0f) == 100.0f);
    CHECK(hm.look_ahead_max(11.0f, 11.0f, 64.0f) == 100.0f);
    w.sim.terrain()->set_flattenings({});
    CHECK(hm.look_ahead_max(11.0f, 11.0f, 8.0f) == before);
}

TEST_CASE("Ground flattened again and again resets to the map's own", "[terrain]") {
    const auto terrain = slope();
    osc::map::Heightmap ground = terrain->heightmap();
    const osc::map::Heightmap own = ground;
    ground.set_rect(5, 5, 20, 20, 3.0f);
    ground.set_rect(10, 0, 30, 15, 60.0f); // over part of the first
    ground.set_rect(-4, 60, 90, 90, 1.0f); // past the map's edges
    ground.copy_rect(own, 12, 2, 14, 12);
    ground.set_rect(5, 5, 20, 20, 9.0f);
    CHECK(ground.digest() != own.digest());
    ground.reset();
    CHECK(ground.digest() == own.digest());
    CHECK(ground.min_height() == own.min_height());
    CHECK(ground.max_height() == own.max_height());
    for (osc::u32 z = 0; z < own.grid_height(); ++z) {
        for (osc::u32 x = 0; x < own.grid_width(); ++x) {
            REQUIRE(ground.get_height_at_grid(x, z) == own.get_height_at_grid(x, z));
        }
    }
    ground.reset(); // nothing left to put back
    CHECK(ground.digest() == own.digest());
}

TEST_CASE("FlattenMapRect classes the default pathing's cells under it afresh", "[terrain]") {
    // The slope rises a unit a point, too steep for a cell 2 points across
    // (0.75 a unit); flattened, cell (5, 5), points 10-12, is level.
    World w;
    w.sim.build_pathfinding_grid();
    REQUIRE_FALSE(w.land_passes(5, 5));
    const auto before = w.sim.pathfinding_grid()->version();
    REQUIRE(w.state.do_string("FlattenMapRect(10, 10, 2, 2, 11)").ok());
    CHECK(w.land_passes(5, 5));
    CHECK(w.sim.pathfinding_grid()->version() != before); // the pathfinder's labels go stale
    CHECK_FALSE(w.land_passes(8, 5));                     // away from it, as it was
}

TEST_CASE("FlattenMapRect's raised seabed shuts a ship whose draft it no longer has", "[terrain]") {
    World w(sea());
    w.sim.build_pathfinding_grid();
    const auto& grid = *w.sim.pathfinding_grid();
    REQUIRE(grid.water_depth(5, 5) == 4.0f);
    REQUIRE(grid.is_passable_for(5, 5, "Water", 2.0f, false));
    REQUIRE(w.sim.flatten_map_rect(10, 10, 2, 2, 3.0f));
    CHECK(grid.water_depth(5, 5) == 1.0f);
    CHECK_FALSE(grid.is_passable_for(5, 5, "Water", 2.0f, false));
    CHECK(grid.is_passable_for(5, 5, "Water", 0.5f, false));
}

TEST_CASE("A structure on flattened ground still blocks it, and leaves the new ground",
          "[terrain]") {
    World w;
    w.sim.build_pathfinding_grid();
    auto& grid = *w.sim.pathfinding_grid();
    grid.mark_obstacle(11.0f, 11.0f, 2.0f, 2.0f);
    REQUIRE(w.state.do_string("FlattenMapRect(10, 10, 2, 2, 11)").ok());
    CHECK_FALSE(w.land_passes(5, 5));
    CHECK(grid.terrain_passable_for(5, 5, "Land", 0.0f, false));
    grid.clear_obstacle(11.0f, 11.0f, 2.0f, 2.0f);
    CHECK(w.land_passes(5, 5));
}

TEST_CASE("A load's ground is the default pathing's, not the boot's", "[terrain]") {
    osc::sim::GameSetup game;
    game.scenario = "/maps/test/test_scenario.lua";
    game.seed = 3;
    World saved;
    saved.sim.build_pathfinding_grid();
    saved.sim.set_game_setup(game);
    REQUIRE(saved.state.do_string("FlattenMapRect(10, 10, 2, 2, 11)").ok());
    lua_settop(saved.state.raw(), 0);
    saved.sim.set_recording(true);
    saved.sim.tick();
    const osc::sim::SavedGame save = osc::sim::save_game(saved.sim, "flattened");

    World loaded;
    loaded.sim.build_pathfinding_grid();
    loaded.sim.set_game_setup(game);
    REQUIRE(loaded.state.do_string("FlattenMapRect(40, 40, 2, 2, 41)").ok());
    lua_settop(loaded.state.raw(), 0);
    REQUIRE(loaded.land_passes(20, 20));
    const std::string err = osc::sim::load_snapshot(loaded.sim, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    CHECK(loaded.land_passes(5, 5));         // the saved game's flattening
    CHECK_FALSE(loaded.land_passes(20, 20)); // the boot's, undone
}

TEST_CASE("Ground alone changes the sync checksum, in its domain, and a load restores it",
          "[terrain][checksum]") {
    World a;
    World b;
    const auto before = a.sim.checksum_parts();
    REQUIRE(before.values() == b.sim.checksum_parts().values());
    // Far from anything: only the ground changes.
    REQUIRE(a.state.do_string("FlattenMapRect(50, 50, 2, 2, 3)").ok());
    lua_settop(a.state.raw(), 0);
    const auto after = a.sim.checksum_parts();
    for (size_t i = 0; i < osc::sim::SimState::ChecksumParts::kCount; ++i) {
        INFO(osc::sim::SimState::ChecksumParts::kNames[i]);
        const bool terrain = std::string(osc::sim::SimState::ChecksumParts::kNames[i]) == "terrain";
        CHECK((after.values()[i] != before.values()[i]) == terrain);
    }
    // Another flattening is other ground.
    REQUIRE(b.state.do_string("FlattenMapRect(50, 50, 2, 2, 4)").ok());
    lua_settop(b.state.raw(), 0);
    CHECK(b.sim.checksum_parts().terrain != after.terrain);
    // The ground reset is the map's again.
    b.sim.terrain()->set_flattenings({});
    CHECK(b.sim.checksum_parts().terrain == before.terrain);

    // A saved game's ground, loaded over other ground, checksums as it did.
    osc::sim::GameSetup game;
    game.scenario = "/maps/test/test_scenario.lua";
    game.seed = 3;
    a.sim.set_game_setup(game);
    a.sim.set_recording(true);
    a.sim.tick();
    const auto saved_terrain = a.sim.checksum_parts().terrain;
    const osc::sim::SavedGame save = osc::sim::save_game(a.sim, "ground");
    World c;
    c.sim.set_game_setup(game);
    REQUIRE(c.state.do_string("FlattenMapRect(20, 20, 3, 3, 9)").ok());
    lua_settop(c.state.raw(), 0);
    REQUIRE(c.sim.checksum_parts().terrain != saved_terrain);
    const std::string err = osc::sim::load_snapshot(c.sim, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    CHECK(c.sim.checksum_parts().terrain == saved_terrain);
}

TEST_CASE("Published terrain changes remain independent until the next settled copy", "[terrain]") {
    auto source = slope();
    osc::map::Terrain published = *source;
    REQUIRE(source->flatten(10, 10, 2, 2, 4));
    CHECK(published.get_terrain_height(11, 11) == 11);
    CHECK(published.flattenings().empty());
    published.copy_deformations_from(*source);
    CHECK(published.get_terrain_height(11, 11) == 4);
    CHECK(published.flattenings().size() == 1);
    source->set_flattenings({});
    CHECK(published.get_terrain_height(11, 11) == 4);
    published.copy_deformations_from(*source);
    CHECK(published.get_terrain_height(11, 11) == 11);
    CHECK(published.flattenings().empty());
    CHECK(published.flattenings_resets() == source->flattenings_resets());
}

namespace {

std::unique_ptr<osc::map::Terrain> plain() {
    std::vector<osc::u16> heights(129 * 129, static_cast<osc::u16>(10.0f / kScale));
    return std::make_unique<osc::map::Terrain>(osc::map::Heightmap(128, 128, kScale, heights), 0.0f,
                                               false);
}

struct PathWorld : World {
    PathWorld() : World(plain()) {
        osc::blueprints::NamedFootprint land;
        land.name = "Vehicle1x1";
        land.size_x = 1;
        land.size_z = 1;
        land.caps = osc::blueprints::occupancy::kLand;
        land.max_water_depth = 0.05f;
        land.max_slope = 0.75f;
        store.add_footprint_class(land);
        sim.build_pathfinding_grid();
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 3;
        sim.set_game_setup(game);
        sim.path_tables()->update_background(1 << 28);
        lua_settop(state.raw(), 0);
    }

    std::vector<osc::sim::path::Cell> path() {
        namespace path = osc::sim::path;
        const osc::blueprints::Footprint& land = store.footprint_classes()[0];
        path::PathFinder finder;
        finder.set_unit(land, 0, false);
        finder.prepare({sim.terrain(), &sim.occupancy(), {0, 0, 128, 128}, false, 100000},
                       path::SearchType::None, {4, 60}, 4.5f, 60.5f);
        finder.set_goal({{120, 60, 121, 61}, {}});
        path::PathSearch search;
        search.begin(finder);
        osc::i32 budget = 1 << 28;
        const auto step = search.run(*sim.path_tables(), budget);
        search.finish(step == path::PathSearch::Step::GoalReached);
        REQUIRE(finder.reached());
        return finder.path();
    }

    int marked() const {
        const auto& map = sim.path_tables()->map(0);
        int count = 0;
        for (osc::u32 level = 1; level <= osc::sim::path::kClusterLevels; ++level) {
            for (int cz = 0; cz < map.clusters_z(level); ++cz) {
                for (int cx = 0; cx < map.clusters_x(level); ++cx) {
                    count += map.dirty(level, cx, cz) ? 1 : 0;
                }
            }
        }
        return count;
    }
};

bool straight_over(const std::vector<osc::sim::path::Cell>& cells) {
    for (const auto& c : cells) {
        if (c.x >= 48 && c.x <= 72 && (c.z < 48 || c.z > 72)) {
            return false;
        }
    }
    return true;
}

/// A ridge 20 high across the way, no land unit's slope, with room past either end.
const char* const kRidge = "FlattenMapRect(60, 24, 2, 72, 30)";

} // namespace

TEST_CASE("FlattenMapRect leaves the path tables' clusters as they were built, till a structure "
          "marks them",
          "[terrain][pathing]") {
    PathWorld w;
    REQUIRE(w.marked() == 0);
    const auto before = w.path();
    REQUIRE(straight_over(before));
    const auto stamp = w.sim.terrain()->stamp();

    REQUIRE(w.state.do_string(kRidge).ok());
    CHECK(w.marked() == 0);
    CHECK(w.sim.path_tables()->done());
    CHECK(w.path() == before);
    CHECK(w.sim.terrain()->stamp() != stamp); // what a search run ahead is kept by

    // Claimed, the ground there is classed again, as it lies now.
    w.sim.occupy_cells(osc::blueprints::occupancy::kLand, {60, 24, 63, 97}, true);
    w.sim.occupy_cells(osc::blueprints::occupancy::kLand, {60, 24, 63, 97}, false);
    CHECK(w.marked() > 0);
    CHECK_FALSE(straight_over(w.path()));
}

TEST_CASE("A load keeps the path clusters a flatten left as their old ground made them",
          "[terrain][pathing]") {
    PathWorld saved;
    REQUIRE(saved.state.do_string(kRidge).ok());
    // One of them marked since and built on the new ground
    saved.sim.occupy_cells(osc::blueprints::occupancy::kLand, {60, 84, 63, 97}, true);
    saved.sim.occupy_cells(osc::blueprints::occupancy::kLand, {60, 84, 63, 97}, false);
    saved.sim.path_tables()->update_background(1 << 28);
    lua_settop(saved.state.raw(), 0);
    saved.sim.set_recording(true);
    saved.sim.tick();
    const osc::sim::SavedGame save = osc::sim::save_game(saved.sim, "ridge");
    REQUIRE_FALSE(save.snapshot.empty());

    PathWorld loaded;
    const std::string err = osc::sim::load_snapshot(loaded.sim, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    const auto& was = saved.sim.path_tables()->map(0);
    const auto& is = loaded.sim.path_tables()->map(0);
    for (osc::u32 level = 1; level <= osc::sim::path::kClusterLevels; ++level) {
        for (int cz = 0; cz < was.clusters_z(level); ++cz) {
            for (int cx = 0; cx < was.clusters_x(level); ++cx) {
                INFO("level " << level << " cluster " << cx << ", " << cz);
                REQUIRE(was.cluster(level, cx, cz));
                REQUIRE(is.cluster(level, cx, cz));
                CHECK(is.cluster(level, cx, cz)->same_content(*was.cluster(level, cx, cz)));
            }
        }
    }
    CHECK(loaded.path() == saved.path());
    CHECK(straight_over(loaded.path()));
}
