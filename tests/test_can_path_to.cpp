// cfunc_UnitCanPathToL with Moho's pathing.

#include <catch2/catch_test_macros.hpp>

#include "blueprints/blueprint_store.hpp"
#include "blueprints/footprint.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/game_setup.hpp"
#include "sim/path_search.hpp"
#include "sim/path_tables.hpp"
#include "sim/sim_state.hpp"

extern "C" {
#include <lua.h>
}

#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using osc::f32;
using osc::u16;
using osc::u32;
using osc::sim::Vector3;
namespace oc = osc::blueprints::occupancy;

namespace {

constexpr u32 kMap = 128;
constexpr f32 kScale = 1.0f / 128.0f;

using Ground = std::function<f32(u32, u32)>;

f32 level(u32 /*x*/, u32 /*z*/) {
    return 10.0f;
}

/// Level but for a ridge 20 high from end to end of the map: a land unit stands on none of
/// cells 63 and 65, its sides.
f32 ridge(u32 x, u32 /*z*/) {
    return x == 64 || x == 65 ? 30.0f : 10.0f;
}

osc::blueprints::NamedFootprint footprint_class(const char* name, osc::u8 caps, f32 min_depth,
                                                f32 max_depth) {
    osc::blueprints::NamedFootprint f;
    f.name = name;
    f.size_x = 1;
    f.size_z = 1;
    f.caps = caps;
    f.min_water_depth = min_depth;
    f.max_water_depth = max_depth;
    f.max_slope = 0.75f;
    return f;
}

struct World {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    explicit World(const Ground& ground = level, f32 water = 0.0f, bool moho = true) {
        store.add_footprint_class(footprint_class("Vehicle1x1", oc::kLand, 0.0f, 0.05f));
        store.add_footprint_class(footprint_class("Water1x1", oc::kWater, 1.5f, 0.0f));
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        std::vector<u16> heights;
        for (u32 z = 0; z <= kMap; ++z) {
            for (u32 x = 0; x <= kMap; ++x) {
                heights.push_back(static_cast<u16>(ground(x, z) / kScale));
            }
        }
        sim.set_terrain(std::make_unique<osc::map::Terrain>(
            osc::map::Heightmap(kMap, kMap, kScale, std::move(heights)), water, water > 0.0f));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_moho_pathing(moho);
        lua_State* L = state.raw();
        REQUIRE(state
                    .do_string("Plain = setmetatable({}, {__index = moho.unit_methods})"
                               " Plain.__index = Plain")
                    .ok());
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        for (const auto& [id, motion] :
             {std::pair{"tank", "RULEUMT_Land"}, std::pair{"ship", "RULEUMT_Water"},
              std::pair{"plane", "RULEUMT_Air"}, std::pair{"wall", "RULEUMT_None"}}) {
            const std::string bp =
                std::string("return {BlueprintId = '") + id +
                "', Categories = {}, Defense = {MaxHealth = 100}, SizeX = 0.7, SizeY = 0.5,"
                " SizeZ = 0.9, Footprint = {SizeX = 1, SizeZ = 1}, Physics = {MotionType = '" +
                motion + "', MaxSpeed = 4, MaxAcceleration = 4, TurnRate = 180}}";
            REQUIRE(state.do_string(bp).ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
            lua_pushstring(L, id);
            lua_getglobal(L, "Plain");
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
        store.expose_to_lua(L);
        lua_settop(L, 0);
    }

    /// Every cluster built, so a search's budget goes to its cells alone.
    void build_clusters() { sim.path_tables()->update_background(1 << 28); }

    void make(const char* name, const char* bp, f32 x, f32 z) {
        const auto made = state.do_string(std::string(name) + " = CreateUnit('" + bp + "', 1, " +
                                          std::to_string(x) + ", 10, " + std::to_string(z) + ")");
        INFO((made.ok() ? std::string{} : made.error().message));
        REQUIRE(made.ok());
    }

    struct Answer {
        bool reached = false;
        Vector3 at;
    };
    Answer ask(const std::string& call) {
        lua_State* L = state.raw();
        const auto asked =
            state.do_string("ok, at = " + call + " kind = type(ok) x, y, z = at[1], at[2], at[3]");
        INFO((asked.ok() ? std::string{} : asked.error().message));
        REQUIRE(asked.ok());
        lua_getglobal(L, "ok");
        REQUIRE(lua_isboolean(L, -1));
        Answer a;
        a.reached = lua_toboolean(L, -1) != 0;
        lua_getglobal(L, "x");
        lua_getglobal(L, "y");
        lua_getglobal(L, "z");
        a.at = {static_cast<f32>(lua_tonumber(L, -3)), static_cast<f32>(lua_tonumber(L, -2)),
                static_cast<f32>(lua_tonumber(L, -1))};
        lua_settop(L, 0);
        return a;
    }

    void wall(int x) { sim.occupy_cells(oc::kLand, {x, 0, x + 1, static_cast<int>(kMap)}, true); }
};

void check(const World::Answer& got, bool reached, const Vector3& at) {
    CHECK(got.reached == reached);
    CHECK(got.at.x == at.x);
    CHECK(got.at.y == at.y);
    CHECK(got.at.z == at.z);
}

bool is_nan(const Vector3& v) {
    return std::isnan(v.x) && std::isnan(v.y) && std::isnan(v.z);
}

} // namespace

TEST_CASE("CanPathTo a place in reach is true, and gives the centre of the cell there",
          "[can_path_to]") {
    World w;
    w.build_clusters();
    w.make("tank", "tank", 20.5f, 60.5f);
    check(w.ask("tank:CanPathTo({100.2, 0, 60.9})"), true, {100.5f, 10.0f, 60.5f});
    CHECK(w.sim.get_army(0)->path_queue().searches_done() == 0);
    CHECK(w.sim.get_army(0)->path_queue().pending().empty());
}

TEST_CASE("CanPathTo a place the footprint doesn't fit is false, and gives the unit's own",
          "[can_path_to]") {
    World w(ridge);
    w.build_clusters();
    w.make("tank", "tank", 60.25f, 60.75f);
    check(w.ask("tank:CanPathTo({63.5, 0, 60.5})"), false, {60.25f, 10.0f, 60.75f});
    check(w.ask("tank:CanPathTo({-20, 0, 60.5})"), false, {60.25f, 10.0f, 60.75f});
}

TEST_CASE("CanPathTo a place walled off by the ground is false, and gives where the search ended",
          "[can_path_to]") {
    World w(ridge);
    w.build_clusters();
    w.make("tank", "tank", 60.5f, 60.5f);
    check(w.ask("tank:CanPathTo({70.5, 0, 60.5})"), false, {62.5f, 10.0f, 60.5f});
    check(w.ask("tank:CanPathTo({50.5, 0, 60.5})"), true, {50.5f, 10.0f, 60.5f});
}

TEST_CASE(
    "CanPathTo a place that fits, its goal's border nowhere, is false at the map's first cell",
    "[can_path_to]") {
    World w;
    w.build_clusters();
    w.make("tank", "tank", 60.5f, 60.5f);
    check(w.ask("tank:CanPathTo({127.5, 0, 60.5})"), false, {0.5f, 10.0f, 0.5f});
}

TEST_CASE("CanPathTo minds no structure where it searches cell by cell, nor on its goal",
          "[can_path_to]") {
    World w;
    w.wall(64);
    w.build_clusters();
    w.make("tank", "tank", 60.5f, 60.5f);
    check(w.ask("tank:CanPathTo({70.5, 0, 60.5})"), true, {70.5f, 10.0f, 60.5f});
    check(w.ask("tank:CanPathTo({64.5, 0, 60.5})"), true, {64.5f, 10.0f, 60.5f});
    // Between, it goes by the class's clusters, which have the structures in them.
    w.make("far", "tank", 10.5f, 60.5f);
    CHECK_FALSE(w.ask("far:CanPathTo({120.5, 0, 60.5})").reached);
}

TEST_CASE("CanPathTo is false past path_MaxInstantWorkUnits, clusters it builds on the way "
          "included",
          "[can_path_to]") {
    World w;
    w.make("tank", "tank", 4.5f, 4.5f);
    const auto spent = w.ask("tank:CanPathTo({120.5, 0, 120.5})");
    CHECK_FALSE(spent.reached);
    CHECK(spent.at.x < 100.0f);
    CHECK(spent.at.y == 10.0f);
    w.build_clusters();
    check(w.ask("tank:CanPathTo({120.5, 0, 120.5})"), true, {120.5f, 10.0f, 120.5f});
}

TEST_CASE("CanPathTo of an aircraft is true, with no place", "[can_path_to]") {
    World w(ridge);
    w.make("plane", "plane", 60.5f, 60.5f);
    const auto to = w.ask("plane:CanPathTo({70.5, 0, 60.5})");
    CHECK(to.reached);
    CHECK(is_nan(to.at));
}

TEST_CASE("A ship's CanPathTo gives a place on the water's surface", "[can_path_to]") {
    World w([](u32, u32) { return 0.0f; }, 4.0f);
    w.build_clusters();
    w.make("ship", "ship", 20.5f, 60.5f);
    check(w.ask("ship:CanPathTo({40.5, 0, 60.5})"), true, {40.5f, 4.0f, 60.5f});
}

TEST_CASE("With the grid pathing CanPathTo answers from the grid, as before", "[can_path_to]") {
    World w(level, 0.0f, false);
    w.make("tank", "tank", 20.5f, 60.5f);
    check(w.ask("tank:CanPathTo({100.25, 7, 60.75})"), true, {100.25f, 7.0f, 60.75f});
    check(w.ask("tank:CanPathToCell({100.25, 7, 60.75})"), true, {100.25f, 7.0f, 60.75f});
}
