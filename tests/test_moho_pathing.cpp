// Units moving as Moho's do (roadmap item 4c-2c): with the sim's switch on,
// a ground unit's move asks its army's path queue, and its navigator
// follows the cells (faf-re CAiNavigatorLand, CAiPathNavigator), driving at
// each target and refused ground it won't fit.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "blueprints/footprint.hpp"
#include "core/worker_pool.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/session_manager.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/category_expr.hpp"
#include "sim/collision_cells.hpp"
#include "sim/fnv.hpp"
#include "sim/manipulator.hpp"
#include "sim/occupancy.hpp"
#include "sim/path_navigator.hpp"
#include "sim/path_tables.hpp"
#include "sim/prepare_move.hpp"
#include "sim/saved_game.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/state_io.hpp"
#include "sim/steering.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using osc::f32;
using osc::f64;
using osc::i32;
using osc::u32;
using osc::u8;
using osc::blueprints::NamedFootprint;
using osc::sim::EntityId;
using osc::sim::Unit;
using osc::test::tick_until;
namespace oc = osc::blueprints::occupancy;

namespace {

constexpr u32 kMap = 128;

std::unique_ptr<osc::map::Terrain> flat_terrain() {
    std::vector<osc::u16> heights(static_cast<size_t>(kMap + 1) * (kMap + 1), 1280);
    osc::map::Heightmap hm(kMap, kMap, 1.0f / 128.0f, std::move(heights));
    return std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false);
}

NamedFootprint land_class(int size, const char* name) {
    NamedFootprint f;
    f.name = name;
    f.size_x = static_cast<u8>(size);
    f.size_z = static_cast<u8>(size);
    f.caps = oc::kLand;
    f.max_water_depth = 0.05f;
    f.max_slope = 0.75f;
    return f;
}

/// A sim on a flat 128 x 128 map with land classes 1x1 and 3x3, a 1x1 and a
/// 3x3 tank, and Moho pathing as `moho` says.
struct World {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    explicit World(bool moho) {
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 3;
        store.add_footprint_class(land_class(1, "Vehicle1x1"));
        store.add_footprint_class(land_class(3, "Vehicle3x3"));
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        sim.set_terrain(flat_terrain());
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_game_setup(game);
        sim.set_moho_pathing(moho);
        lua_State* L = state.raw();
        for (const char* bp : {
                 "{BlueprintId = 'tank', Categories = {'LAND', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 0.7, SizeY = 0.5, SizeZ = 0.9,"
                 " Footprint = {SizeX = 1, SizeZ = 1},"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 4, MaxAcceleration = 4,"
                 "  MaxBrake = 4, TurnRate = 180, TurnRadius = 0}}",
                 "{BlueprintId = 'bigtank', Categories = {'LAND', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, Footprint = {SizeX = 3, SizeZ = 3},"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 4, MaxAcceleration = 4,"
                 "  MaxBrake = 4, TurnRate = 180, TurnRadius = 0}}",
                 "{BlueprintId = 'pgen', Categories = {'STRUCTURE'}, Defense = {MaxHealth = 100},"
                 " SizeX = 1, SizeY = 1, SizeZ = 1, Footprint = {SizeX = 2, SizeZ = 2},"
                 " Physics = {MotionType = 'RULEUMT_None'}}",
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
        for (const char* id : {"tank", "bigtank", "pgen"}) {
            lua_pushstring(L, id);
            lua_getglobal(L, "Plain");
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0); // at rest, as a save wants it
    }

    Unit* make(const char* bp, f32 x, f32 z) {
        REQUIRE(state
                    .do_string("made = CreateUnit('" + std::string(bp) + "', 1, " +
                               std::to_string(x) + ", 10, " + std::to_string(z) + ")")
                    .ok());
        Unit* found = nullptr;
        sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
            const auto& u = static_cast<Unit&>(e);
            if (u.blueprint_id() == bp && u.position().x == x && u.position().z == z)
                found = static_cast<Unit*>(&e);
        });
        REQUIRE(found);
        return found;
    }

    void add_blueprint(const char* id, const char* bp) {
        lua_State* L = state.raw();
        REQUIRE(state.do_string(std::string("return ") + bp).ok());
        store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
        lua_pop(L, 1);
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_rawget(L, LUA_REGISTRYINDEX);
        lua_pushstring(L, id);
        lua_getglobal(L, "Plain");
        lua_rawset(L, -3);
        lua_pop(L, 1);
    }

    static void move(Unit& u, f32 x, f32 z) {
        osc::sim::UnitCommand cmd;
        cmd.type = osc::sim::CommandType::Move;
        cmd.target_pos = {x, 10.0f, z};
        u.push_command(cmd, true);
    }

    /// Ticks until `u` has no orders left, failing at `limit`; whether its
    /// footprint always fitted where it stood.
    bool run(Unit& u, std::string_view what, int limit, int& ticks) {
        bool fitted = true;
        ticks = tick_until(
            [&] {
                sim.tick();
                if (sim.footprint_fits_at(u.footprint(), u.position().x, u.position().z) == 0) {
                    fitted = false;
                }
            },
            what, limit, [&] { return u.command_queue().empty(); });
        return fitted;
    }
};

} // namespace

TEST_CASE("With Moho pathing a tank carried off its move runs its spline out aboard, and is set "
          "down where it is dropped",
          "[moho_pathing]") {
    World w(true);
    Unit& carrier = *w.make("bigtank", 40.5f, 40.5f);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    carrier.set_transport_capacity(1);
    carrier.set_immobile(true);
    World::move(tank, 60.5f, 20.5f);
    for (int i = 0; i < 10; ++i) {
        w.sim.tick();
    }
    REQUIRE(tank.navigator().has_motion_node());
    tank.attach_to_transport(&carrier, w.sim.entity_registry(), w.state.raw());
    carrier.set_position({80.5f, 30.0f, 80.5f});
    carrier.place_now();
    for (int i = 0; i < 30; ++i) {
        w.sim.tick();
    }
    CHECK_FALSE(tank.navigator().has_spline());
    CHECK_FALSE(tank.navigator().has_motion_node());
    osc::sim::UnitCommand unload;
    unload.type = osc::sim::CommandType::TransportUnload;
    unload.target_pos = carrier.position();
    carrier.push_command(unload, true);
    for (int i = 0; i < 3; ++i) {
        w.sim.tick();
    }
    REQUIRE_FALSE(tank.transport_id());
    CHECK(tank.position().x == Catch::Approx(80.5f).margin(1.0f));
    CHECK(tank.position().z == Catch::Approx(80.5f).margin(1.0f));
}

TEST_CASE("With Moho pathing a unit put above the ground drops onto it only if its motion type "
          "moves it and it isn't immobile",
          "[moho_pathing]") {
    const auto [bp, motion, immobile, drops] = GENERATE(
        table<const char*, const char*, bool, bool>({{"tank", "RULEUMT_Land", false, true},
                                                     {"tank", "RULEUMT_Land", true, false},
                                                     {"pgen", "RULEUMT_None", false, false},
                                                     {"tank", "RULEUMT_Special", false, false}}));
    World w(true);
    Unit& u = *w.make(bp, 20.5f, 20.5f);
    u.set_motion_type(motion);
    u.set_immobile(immobile);
    const osc::sim::Vector3 p = u.position();
    u.set_position({p.x, p.y + 3.0f, p.z});
    u.note_snap();
    u.place_now();
    for (int i = 0; i < 3; ++i) {
        w.sim.tick();
    }
    INFO(bp << " " << motion << " immobile " << immobile);
    CHECK(u.position().y == Catch::Approx(drops ? 10.0f : 13.0f));
}

TEST_CASE("With Moho pathing a unit's searches take the pathcap its scenario sets for its motion "
          "type (ScenarioInfo.pathcap_land, _sea, _both), else the map's",
          "[moho_pathing]") {
    const auto [key, motion, expected] = GENERATE(
        table<const char*, const char*, i32>({{"", "RULEUMT_Land", 500},
                                              {"pathcap_land", "RULEUMT_Land", 300},
                                              {"pathcap_sea", "RULEUMT_Land", 500},
                                              {"pathcap_both", "RULEUMT_Land", 500},
                                              {"pathcap_sea", "RULEUMT_Water", 300},
                                              {"pathcap_both", "RULEUMT_Amphibious", 300},
                                              {"pathcap_land", "RULEUMT_Amphibious", 500}}));
    World w(true);
    REQUIRE(w.state.do_string(std::string("ScenarioInfo = {") + (*key ? key : "unused") + " = 300}")
                .ok());
    osc::lua::apply_path_capacity_scenario(w.state.raw(), w.sim);
    lua_settop(w.state.raw(), 0);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    tank.set_motion_type(motion);
    World::move(tank, 100.5f, 90.5f);
    w.sim.tick();
    w.sim.tick();
    INFO(key << " " << motion);
    REQUIRE(tank.navigator().moho_active());
    CHECK(tank.navigator().moho_path().finder().pathcap() == expected);
}

TEST_CASE("With Moho pathing an army's pathcaps from its scenario survive a save and load",
          "[moho_pathing]") {
    using Layer = osc::sim::ArmyBrain::PathLayer;
    World a(true);
    REQUIRE(a.state.do_string("ScenarioInfo = {pathcap_sea = 700, pathcap_both = 1200.5}").ok());
    osc::lua::apply_path_capacity_scenario(a.state.raw(), a.sim);
    lua_settop(a.state.raw(), 0);
    const osc::sim::SavedGame save = osc::sim::save_game(a.sim, "pathcaps");
    REQUIRE_FALSE(save.snapshot.empty());

    World b(true);
    const std::string err = osc::sim::load_snapshot(b.sim, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    const osc::sim::ArmyBrain& army = *b.sim.get_army(0);
    CHECK_FALSE(army.pathcap(Layer::Land).has_value());
    CHECK(army.pathcap(Layer::Sea).value_or(-1) == 700);
    CHECK(army.pathcap(Layer::Both).value_or(-1) == 1200);
}

TEST_CASE("With Moho pathing a tank's move asks its army, follows the cells and stops in its "
          "goal cell",
          "[moho_pathing]") {
    World w(true);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    CHECK(tank.footprint_class() == 0);
    World::move(tank, 100.5f, 90.5f);
    w.sim.tick();
    CHECK(tank.navigator().moho_active());
    int ticks = 0;
    CHECK(w.run(tank, "the tank's move ends", 600, ticks));
    const auto at =
        osc::sim::footprint_rect(tank.footprint(), tank.position().x, tank.position().z);
    CHECK(at.x0 == 100);
    CHECK(at.z0 == 90);
    CHECK_FALSE(tank.navigator().moho_active());
    CHECK(ticks < 400); // ~106 units at 4 a second
}

TEST_CASE("With Moho pathing tanks go round a wall through its gap, never standing in it",
          "[moho_pathing]") {
    for (const char* bp : {"tank", "bigtank"}) {
        INFO(bp);
        World w(true);
        osc::sim::GroundOccupant wall;
        wall.caps = oc::kLand;
        wall.rects = {{60, 0, 62, 70}, {60, 76, 62, static_cast<i32>(kMap)}};
        w.sim.occupy_ground(EntityId::of(9999, 1), wall);
        Unit& tank = *w.make(bp, 30.5f, 20.5f);
        World::move(tank, 100.5f, 20.5f);
        int ticks = 0;
        CHECK(w.run(tank, "the tank's move round the wall ends", 1200, ticks));
        CHECK(tank.position().x > 95.0f);
        CHECK(std::abs(tank.position().z - 20.5f) < 4.0f);
    }
}

TEST_CASE("With Moho pathing an attack's first look ends at once on a unit whose footprint stands "
          "in its weapon's square, and the unit heads for the target from where it stands",
          "[moho_pathing]") {
    World w(true);
    Unit& big = *w.make("bigtank", 30.5f, 20.5f);
    Unit& target = *w.make("tank", 20.5f, 20.5f);
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 20.0f;
    gun->fire_target_layer_caps = 0x01 | 0x02 | 0x04;
    gun->heading_arc_range = 30.0f;
    gun->damage = 10.0f;
    big.add_weapon(std::move(gun));
    osc::sim::UnitCommand attack;
    attack.type = osc::sim::CommandType::Attack;
    attack.target_id = target.entity_id();
    attack.target_pos = target.position();
    big.push_command(attack, true);
    w.sim.tick();
    REQUIRE(big.navigator().goal().x == 30.0f);
    tick_until(
        [&] {
            CHECK(big.position().x == 30.5f);
            CHECK(big.position().z == 20.5f);
            w.sim.tick();
        },
        "it heads for the target", 10,
        [&] { return big.navigator().goal().x == target.position().x; });
}

TEST_CASE("With Moho pathing off, a tank moves by the grid pathfinder as before",
          "[moho_pathing]") {
    World w(false);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    World::move(tank, 100.5f, 90.5f);
    int ticks = 0;
    w.run(tank, "the tank's move ends", 600, ticks);
    CHECK_FALSE(tank.navigator().moho_active());
    CHECK(std::abs(tank.position().x - 100.5f) < 1.0f);
}

namespace {

/// Where the save test's tank `i` starts: six to a row, twelve apart.
osc::sim::Vector3 start_of(int i) {
    const int col = i % 6;
    const int row = i / 6;
    return {10.5f + static_cast<f32>(col) * 6.0f, 10.0f, 10.5f + static_cast<f32>(row) * 12.0f};
}

} // namespace

TEST_CASE("With Moho pathing a game saved with searches waiting and one in flight loads and "
          "goes on exactly as the original",
          "[moho_pathing]") {
    const auto setup = [](World& w) {
        osc::sim::GroundOccupant wall;
        wall.caps = oc::kLand;
        wall.rects = {{60, 0, 62, 70}, {60, 76, 62, static_cast<i32>(kMap)}};
        w.sim.occupy_ground(EntityId::of(9999, 1), wall);
    };
    World a(true);
    setup(a);
    std::vector<Unit*> tanks;
    tanks.reserve(24);
    for (int i = 0; i < 24; ++i)
        tanks.push_back(a.make(i % 3 == 0 ? "bigtank" : "tank", start_of(i).x, start_of(i).z));
    a.sim.set_recording(true);
    a.sim.tick();
    for (size_t i = 0; i < tanks.size(); ++i)
        World::move(*tanks[i], 110.5f - static_cast<f32>(i % 4) * 5.0f,
                    15.5f + static_cast<f32>(i) * 4.0f);
    tick_until([&] { a.sim.tick(); }, "searches wait and one is in flight", 10,
               [&] {
                   const auto& q = a.sim.get_army(0)->path_queue();
                   return !q.pending().empty() && q.search().traveler() != nullptr;
               });
    const osc::sim::SavedGame save = osc::sim::save_game(a.sim, "paths");
    REQUIRE_FALSE(save.snapshot.empty());

    World b(true);
    setup(b);
    for (int i = 0; i < 24; ++i)
        b.make(i % 3 == 0 ? "bigtank" : "tank", start_of(i).x, start_of(i).z);
    const std::string err = osc::sim::load_snapshot(b.sim, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    CHECK(b.sim.moho_pathing());
    CHECK(b.sim.compute_sync_checksum() == a.sim.compute_sync_checksum());
    // Moho's motion pushes units that overlap apart (Sim::DoCollisionsFor), so the jam at
    // the gap takes longer to clear than the engine's old separation did.
    for (int t = 0; t < 600; ++t) {
        a.sim.tick();
        b.sim.tick();
        INFO("tick " << t);
        REQUIRE(b.sim.compute_sync_checksum() == a.sim.compute_sync_checksum());
    }
    // And every one got through the gap. (Counting the moves that ended
    // would count one given up short of it.)
    int through = 0;
    for (Unit* u : tanks) through += u->position().x > 62.0f ? 1 : 0;
    CHECK(through == 24);
}

TEST_CASE("With Moho pathing a destination the unit won't fit moves to the nearest place it "
          "will (Unit::PrepareMove), so the move ends beside a structure, not round and round",
          "[moho_pathing]") {
    World w(true);
    osc::sim::GroundOccupant site;
    site.caps = oc::kLand;
    site.rects = {{60, 60, 64, 64}};
    w.sim.occupy_ground(EntityId::of(9999, 1), site);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    World::move(tank, 62.0f, 62.0f); // inside it
    int ticks = 0;
    CHECK(w.run(tank, "the move into the structure ends", 600, ticks));
    CHECK(std::abs(tank.position().x - 62.0f) < 5.0f);
    CHECK(std::abs(tank.position().z - 62.0f) < 5.0f);

    // On a cell edge beside it: z = 65.0 rounds to cell 64 (free), where
    // truncating 64.5 would also say 64; z = 64.0 rounds to cell 64 too,
    // where truncating 63.5 says 63, inside.
    Unit& other = *w.make("tank", 30.5f, 80.5f);
    World::move(other, 62.5f, 64.0f);
    CHECK(w.run(other, "the move beside the structure ends", 600, ticks));
    const auto at =
        osc::sim::footprint_rect(other.footprint(), other.position().x, other.position().z);
    CHECK(at.z0 == 64);
    CHECK(ticks < 300);
}

namespace {

void arm_for_ground(Unit& u, f32 max_range, f32 min_range = 0.0f) {
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = max_range;
    gun->min_range = min_range;
    gun->fire_clock = 1000000;
    u.add_weapon(std::move(gun));
}

void attack_ground(Unit& u, f32 x, f32 y, f32 z) {
    osc::sim::UnitCommand cmd;
    cmd.type = osc::sim::CommandType::Attack;
    cmd.target_pos = {x, y, z};
    u.push_command(cmd, true);
}

} // namespace

TEST_CASE("With Moho pathing an attack on the ground out of reach gives the navigator its weapon's "
          "square about the point",
          "[moho_pathing][ground-attack]") {
    World w(true);
    Unit& tank = *w.make("tank", 20.5f, 60.5f);
    arm_for_ground(tank, 10.0f);
    attack_ground(tank, 90.0f, 10.0f, 60.0f);
    w.sim.tick();
    REQUIRE(tank.navigator().square());
    CHECK(*tank.navigator().square() == osc::sim::OccupancyRect{85, 55, 95, 65});
}

TEST_CASE("With Moho pathing a unit too close to a point it attacks backs off GuardScanRadius "
          "through PrepareMove, measured in three axes, and looks again 9 ticks on",
          "[moho_pathing][ground-attack]") {
    const std::string scene = GENERATE("plain", "a unit there", "a point above");
    INFO(scene);
    World w(true);
    Unit& tank = *w.make("tank", 60.5f, 60.5f);
    arm_for_ground(tank, 30.0f, 10.0f);
    tank.set_guard_scan_radius(12.0f);
    if (scene == "a unit there") {
        w.make("tank", 50.5f, 60.5f);
    }
    const f32 y = scene == "a point above" ? 15.0f : 10.0f;
    attack_ground(tank, 62.5f, y, 60.5f);
    tick_until([&] { w.sim.tick(); }, "it backs off", 5,
               [&] { return tank.command_queue().front().backoff_wait == 9; });
    const osc::sim::Vector3 goal = tank.navigator().goal();
    const f32 from_point = std::hypot(goal.x - 62.5f, goal.z - 60.5f);
    const auto cell = osc::sim::footprint_rect(tank.footprint(), goal.x, goal.z);
    const bool on_line = cell.x0 == 50 && cell.z0 == 60;
    if (scene == "plain") {
        CHECK(from_point == Catch::Approx(12.0f));
        CHECK(on_line);
    } else if (scene == "a unit there") {
        CHECK_FALSE(on_line);
    } else {
        CHECK(from_point < 11.0f);
    }
    const osc::sim::Vector3 was = tank.position();
    for (int t = 0; t < 8; ++t) {
        w.sim.tick();
        CAPTURE(t);
        CHECK(tank.navigator().goal().x == goal.x);
        CHECK(tank.navigator().goal().z == goal.z);
    }
    CHECK(std::hypot(tank.position().x - was.x, tank.position().z - was.z) > 0.5f);
    w.sim.tick();
    CHECK(tank.command_queue().front().backoff_wait == 9);
}

TEST_CASE("With Moho pathing a move keeps its goal cell when a structure takes it on the way: "
          "waiting for the way on, the unit stops beside it, not at another cell",
          "[moho_pathing]") {
    const bool taken = GENERATE(false, true);
    INFO((taken ? "the goal cell taken" : "the goal cell free"));
    World w(true);
    Unit& tank = *w.make("tank", 20.5f, 100.5f);
    World::move(tank, 20.5f, 60.5f);
    for (int t = 0; t < 10; ++t) {
        w.sim.tick();
    }
    REQUIRE(tank.navigator().is_moving());
    const osc::sim::OccupancyRect goal = tank.navigator().moho_path().goal().outer;
    REQUIRE(goal == osc::sim::OccupancyRect{20, 60, 21, 61});
    if (taken) {
        osc::sim::GroundOccupant site;
        site.caps = oc::kLand;
        site.rects = {{20, 59, 22, 61}};
        w.sim.occupy_ground(EntityId::of(9999, 1), site);
    }
    bool kept = true;
    bool waited = false;
    tick_until(
        [&] {
            w.sim.tick();
            const osc::sim::Navigator& nav = tank.navigator();
            if (nav.moho_active()) {
                kept = kept && nav.moho_path().goal().outer == goal;
                waited = waited || nav.moho_path().state() ==
                                       osc::sim::path::PathNavigator::State::Continuing;
            }
        },
        "the move ends", 600, [&] { return tank.command_queue().empty(); });
    CHECK(kept);
    CHECK(waited == taken);
    const auto at =
        osc::sim::footprint_rect(tank.footprint(), tank.position().x, tank.position().z);
    INFO("ends at " << tank.position().x << ", " << tank.position().z);
    CHECK(at.x0 == 20);
    CHECK(at.z0 == (taken ? 61 : 60));
}

namespace {

/// The checksum's domains that differ between `a` and `b`, by name.
std::string changed_domains(const osc::sim::SimState::ChecksumParts& a,
                            const osc::sim::SimState::ChecksumParts& b) {
    std::string out;
    const auto before = a.values();
    const auto after = b.values();
    for (size_t i = 0; i < before.size(); ++i) {
        if (before[i] == after[i]) continue;
        if (!out.empty()) out += ' ';
        out += osc::sim::SimState::ChecksumParts::kNames[i];
    }
    return out;
}

} // namespace

TEST_CASE("With Moho pathing its state is in the sync checksum's navigation domain, and only "
          "there; with it off, not at all",
          "[moho_pathing][checksum]") {
    for (const bool moho : {true, false}) {
        INFO("moho pathing " << moho);
        World w(moho);
        osc::sim::PathTables& tables = *w.sim.path_tables();
        osc::sim::path::PathQueue& queue = w.sim.get_army(0)->path_queue();
        // Every cluster built first, so dirtying one is news.
        tick_until([&] { w.sim.tick(); }, "every cluster is built", 2000,
                   [&] { return tables.done(); });
        const auto check = [&](const char* what, const std::function<void()>& change) {
            const auto before = w.sim.checksum_parts();
            change();
            INFO(what);
            CHECK(changed_domains(before, w.sim.checksum_parts()) == (moho ? "navigation" : ""));
        };
        check("a cluster dirtied", [&] { tables.dirty({40, 40, 44, 44}); });

        // Tanks crossing the wall's gap: searches waiting and one in flight.
        osc::sim::GroundOccupant wall;
        wall.caps = oc::kLand;
        wall.rects = {{60, 0, 62, 70}, {60, 76, 62, static_cast<i32>(kMap)}};
        w.sim.occupy_ground(EntityId::of(9999, 1), wall);
        std::vector<Unit*> tanks;
        tanks.reserve(24);
        for (int i = 0; i < 24; ++i) {
            tanks.push_back(w.make(i % 3 == 0 ? "bigtank" : "tank", start_of(i).x, start_of(i).z));
        }
        for (size_t i = 0; i < tanks.size(); ++i)
            World::move(*tanks[i], 110.5f, 15.5f + static_cast<f32>(i) * 4.0f);
        if (moho) {
            tick_until([&] { w.sim.tick(); }, "searches past its army's budget wait", 10,
                       [&] { return !queue.pending().empty(); });
            REQUIRE(queue.pending().size() > 2);
            const auto work_once = [&] {
                osc::i32 budget = 1;
                queue.work(tables, budget);
            };
            check("a search begun", work_once);
            REQUIRE(queue.search().traveler());
            check("its progress", work_once);
            check("a search cancelled", [&] { queue.cancel(*queue.pending().back()); });
        }
        Unit* moving = nullptr;
        if (moho) {
            tick_until([&] { w.sim.tick(); }, "a tank follows its path", 20,
                       [&] {
                           for (Unit* u : tanks) {
                               if (!queue.queued(u->navigator().moho_path().finder()) &&
                                   u->navigator().moho_path().state() ==
                                       osc::sim::path::PathNavigator::State::HasPath) {
                                   moving = u;
                                   return true;
                               }
                           }
                           return false;
                       });
        }
        if (!moving) moving = tanks.front();
        osc::sim::path::PathNavigator& nav = moving->navigator().moho_path();
        check("a search queued", [&] { queue.queue(nav.finder()); });
        check("the next search's type",
              [&] { nav.finder().set_type(osc::sim::path::SearchType::Leader); });
        check("a repath asked", [&] { nav.request_repath(); });
        check("a new goal", [&] {
            nav.set_goal({{100, 100, 104, 104}, {}}, moving->position().x, moving->position().z);
        });
        check("its path dropped", [&] { nav.reset(); });
    }
}

// Roadmap P1: the cases a default-on switch must survive. Each runs on the
// flat map with walls of occupied ground, and checks no unit ever stands
// where its footprint doesn't fit.

namespace {

/// Ticks until none of `units` has orders left, failing at `limit`; whether every
/// footprint always fitted where it stood.
bool run_all(World& w, const std::vector<Unit*>& units, std::string_view what, int limit,
             int& ticks) {
    bool fitted = true;
    const auto busy = [&] {
        for (const Unit* u : units)
            if (!u->command_queue().empty()) return true;
        return false;
    };
    ticks = tick_until(
        [&] {
            w.sim.tick();
            for (const Unit* u : units) {
                if (w.sim.footprint_fits_at(u->footprint(), u->position().x, u->position().z) ==
                    0) {
                    fitted = false;
                }
            }
        },
        what, limit, [&] { return !busy(); });
    return fitted;
}

/// Spot `i` of a grid `per_row` wide from (x0, z0), `step_x` and `step_z` apart.
osc::sim::Vector3 grid_spot(int i, int per_row, f32 x0, f32 z0, f32 step_x, f32 step_z) {
    const int col = i % per_row;
    const int row = i / per_row;
    return {x0 + static_cast<f32>(col) * step_x, 10.0f, z0 + static_cast<f32>(row) * step_z};
}

/// A wall of occupied ground down x = 60..62, open at z = [gap0, gap1).
void wall_with_gap(World& w, i32 gap0, i32 gap1) {
    osc::sim::GroundOccupant wall;
    wall.caps = oc::kLand;
    wall.rects = {{60, 0, 62, gap0}, {60, gap1, 62, static_cast<i32>(kMap)}};
    w.sim.occupy_ground(EntityId::of(9999, 1), wall);
}

} // namespace

TEST_CASE("With Moho pathing a gap two cells wide lets a 1x1 tank through and not a 3x3 one, "
          "which gives up on the near side",
          "[moho_pathing][scenarios]") {
    World w(true);
    wall_with_gap(w, 70, 72);
    Unit& small = *w.make("tank", 30.5f, 70.5f);
    Unit& big = *w.make("bigtank", 30.5f, 40.5f);
    World::move(small, 100.5f, 70.5f);
    World::move(big, 100.5f, 70.5f);
    int ticks = 0;
    CHECK(run_all(w, {&small, &big}, "both tanks' moves end", 1500, ticks));
    INFO("ticks " << ticks);
    CHECK(small.position().x > 99.0f);
    CHECK(big.position().x < 60.0f); // never through
    CHECK(big.position().x > 50.0f); // but as near as it fits
    // Given up: no search of its still waiting or in flight.
    const auto& queue = w.sim.get_army(0)->path_queue();
    CHECK(queue.pending().empty());
    CHECK(queue.search().traveler() == nullptr);
}

TEST_CASE("With Moho pathing a goal walled in all round ends the move outside, beside it, "
          "without searching on",
          "[moho_pathing][scenarios]") {
    World w(true);
    osc::sim::GroundOccupant box;
    box.caps = oc::kLand;
    box.rects = {{90, 90, 110, 92}, {90, 108, 110, 110}, {90, 92, 92, 108}, {108, 92, 110, 108}};
    w.sim.occupy_ground(EntityId::of(9999, 1), box);
    Unit& tank = *w.make("tank", 30.5f, 30.5f);
    World::move(tank, 100.5f, 100.5f);
    w.sim.tick();
    CHECK(tank.navigator().moho_active());
    int ticks = 0;
    CHECK(w.run(tank, "the move to the walled-in goal ends", 1500, ticks));
    INFO("ticks " << ticks);
    const f32 dx = tank.position().x - 100.5f;
    const f32 dz = tank.position().z - 100.5f;
    CHECK(std::sqrt(dx * dx + dz * dz) < 16.0f); // at the box's wall
    const bool inside = tank.position().x > 90.0f && tank.position().x < 110.0f &&
                        tank.position().z > 90.0f && tank.position().z < 110.0f;
    CHECK_FALSE(inside);
    const auto& queue = w.sim.get_army(0)->path_queue();
    CHECK(queue.pending().empty());
    CHECK(queue.search().traveler() == nullptr);
    // And nothing more asked for it: a tick on, the army's queue stays idle.
    for (int t = 0; t < 30; ++t) w.sim.tick();
    CHECK(queue.pending().empty());
    CHECK(queue.search().traveler() == nullptr);
}

TEST_CASE("With Moho pathing a tank wedged at a wall's end stands still and gives its move up",
          "[moho_pathing][scenarios]") {
    // Retail (tools/moho_probes/corner): a Striker at the end of a wall two cells thick,
    // inside its width, ordered to a goal whose line clips the wall's end, moves 0.02 and
    // stands still; its order ends on tick 40. A step that won't fit leaves it where
    // it was (CalcMoveCommon), so its navigator sees it still and gives the move up after
    // 30 ticks. (A crowd through a gap is data.crowdgap-test, on retail's units.)
    World w(true);
    osc::sim::GroundOccupant wall;
    wall.caps = oc::kLand;
    wall.rects = {{60, 76, 62, static_cast<i32>(kMap)}};
    w.sim.occupy_ground(EntityId::of(9999, 1), wall);
    Unit& tank = *w.make("tank", 61.77f, 75.998f);
    World::move(tank, 90.5f, 78.5f);
    osc::sim::Vector3 last = tank.position();
    f32 moved_late = 0;
    int ended = -1;
    for (int t = 0; t < 120; ++t) {
        w.sim.tick();
        const osc::sim::Vector3 at = tank.position();
        if (t >= 10) moved_late += std::abs(at.x - last.x) + std::abs(at.z - last.z);
        last = at;
        if (ended < 0 && tank.command_queue().empty()) ended = t;
    }
    INFO("ended on tick " << ended << ", moved " << moved_late << " after tick 10, at "
                          << tank.position().x << ", " << tank.position().z);
    CHECK(moved_late < 0.05f);           // still, not rocking
    CHECK((ended >= 30 && ended <= 60)); // given up after 30 still ticks
    CHECK(tank.position().x < 62.5f);    // at the wall's end
}

TEST_CASE("With Moho pathing a formation of nine goes through the gap to its slots, and a game "
          "saved on the way goes on as the original",
          "[moho_pathing][scenarios]") {
    // Nine slots of one formation order (UnitCommand::formed, one command
    // id: one formation layer), three apart.
    const auto scene = [](World& w) {
        wall_with_gap(w, 70, 76);
        std::vector<Unit*> tanks;
        tanks.reserve(9);
        for (int i = 0; i < 9; ++i) {
            const osc::sim::Vector3 at = grid_spot(i, 3, 30.5f, 64.5f, 3.0f, 3.0f);
            tanks.push_back(w.make("tank", at.x, at.z));
        }
        return tanks;
    };
    const auto slot = [](size_t i) {
        return grid_spot(static_cast<int>(i), 3, 95.5f, 70.5f, 3.0f, 3.0f);
    };
    World a(true);
    const std::vector<Unit*> tanks = scene(a);
    a.sim.set_recording(true);
    a.sim.tick();
    for (size_t i = 0; i < tanks.size(); ++i) {
        osc::sim::UnitCommand cmd;
        cmd.type = osc::sim::CommandType::Move;
        cmd.target_pos = slot(i);
        cmd.command_id = 77;
        cmd.formed = true;
        cmd.speed_cap = 4.0f;
        tanks[i]->push_command(cmd, true);
    }
    for (int t = 0; t < 40; ++t) a.sim.tick();
    const osc::sim::SavedGame save = osc::sim::save_game(a.sim, "formation");
    REQUIRE_FALSE(save.snapshot.empty());

    World b(true);
    scene(b);
    const std::string err = osc::sim::load_snapshot(b.sim, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    CHECK(b.sim.compute_sync_checksum() == a.sim.compute_sync_checksum());
    bool fitted = true;
    for (int t = 0; t < 600; ++t) {
        a.sim.tick();
        b.sim.tick();
        INFO("tick " << t);
        REQUIRE(b.sim.compute_sync_checksum() == a.sim.compute_sync_checksum());
        for (const Unit* u : tanks)
            if (a.sim.footprint_fits_at(u->footprint(), u->position().x, u->position().z) == 0)
                fitted = false;
    }
    CHECK(fitted);
    for (size_t i = 0; i < tanks.size(); ++i) {
        INFO("slot " << i);
        CHECK(tanks[i]->command_queue().empty());
        const auto at = osc::sim::footprint_rect(tanks[i]->footprint(), tanks[i]->position().x,
                                                 tanks[i]->position().z);
        const auto want = osc::sim::footprint_rect(tanks[i]->footprint(), slot(i).x, slot(i).z);
        CHECK(at.x0 == want.x0);
        CHECK(at.z0 == want.z0);
    }
}

namespace {

void queue_move(Unit& u, f32 x, f32 z) {
    osc::sim::UnitCommand cmd;
    cmd.type = osc::sim::CommandType::Move;
    cmd.target_pos = {x, 10.0f, z};
    u.push_command(cmd, false);
}

f32 step_of(World& w, const Unit& u) {
    const osc::sim::Vector3 was = u.position();
    w.sim.tick();
    const f32 dx = u.position().x - was.x;
    const f32 dz = u.position().z - was.z;
    return std::sqrt(dx * dx + dz * dz);
}

i32 cell_z(const Unit& u) {
    return osc::sim::footprint_rect(u.footprint(), u.position().x, u.position().z).z0;
}

/// The thread runs in the next tick's Lua stage: that tick is T.
void move_from_thread(World& w, Unit& u) {
    u.add_command_cap("RULEUCC_Move");
    REQUIRE(w.state.do_string("function go() IssueMove({made}, {20.5, 10, 60.5}) end").ok());
    REQUIRE(w.state.do_string("ForkThread(go)").ok());
}

} // namespace

TEST_CASE("With Moho pathing an IssueMove from a Lua thread at tick T first steps along its path "
          "at T+3",
          "[moho_pathing][tick-phases]") {
    World w(true);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    move_from_thread(w, tank);
    for (int t = 0; t < 3; ++t) {
        INFO("T+" << t);
        CHECK(step_of(w, tank) == 0.0f);
    }
    CHECK(step_of(w, tank) > 0.0f);
    CHECK(tank.position().z > 20.5f);
}

TEST_CASE("With Moho pathing off, an IssueMove from a Lua thread at tick T first steps at T+1",
          "[moho_pathing][tick-phases]") {
    World w(false);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    move_from_thread(w, tank);
    CHECK(step_of(w, tank) == 0.0f);
    CHECK(step_of(w, tank) > 0.0f);
    CHECK(tank.position().z > 20.5f);
}

TEST_CASE("With Moho pathing a move given again to its cell the next tick, as its unit steers, "
          "searches again and sets it off a tick later; given a third time, as it thinks, no later",
          "[moho_pathing][tick-phases]") {
    const auto sets_off = [](int times) {
        World w(true);
        Unit& tank = *w.make("tank", 20.5f, 20.5f);
        for (int t = 0; t < 40; ++t) {
            if (t < times) {
                World::move(tank, 20.5f, 60.5f);
            }
            if (step_of(w, tank) > 0.0f) {
                return t;
            }
        }
        return -1;
    };
    const int once = sets_off(1);
    REQUIRE(once > 0);
    CHECK(sets_off(2) == once + 1);
    CHECK(sets_off(3) == once + 1);
}

TEST_CASE("With Moho pathing a moving unit given a move to its goal's cell again searches again, "
          "steering for its own cell, then ahead; an order asking again for its goal carries on",
          "[moho_pathing]") {
    const bool order = GENERATE(true, false);
    INFO((order ? "a move order" : "asked again"));
    World w(true);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    World::move(tank, 20.5f, 100.5f);
    for (int t = 0; t < 20; ++t) {
        w.sim.tick();
    }
    REQUIRE(tank.navigator().is_moving());
    if (order) {
        World::move(tank, 20.5f, 100.5f);
        w.sim.tick();
    } else {
        w.sim.tick();
        const osc::sim::SimContext ctx = w.sim.sim_context();
        tank.set_path_goal(tank.navigator().goal(), ctx);
    }
    const i32 at = cell_z(tank);
    w.sim.tick();
    REQUIRE(tank.navigator().waypoint());
    if (order) {
        CHECK(tank.navigator().waypoint()->z == static_cast<f32>(at) + 0.5f);
        w.sim.tick();
        REQUIRE(tank.navigator().waypoint());
        CHECK(tank.navigator().waypoint()->z > static_cast<f32>(at) + 2.0f);
    } else {
        CHECK(tank.navigator().waypoint()->z > static_cast<f32>(at) + 2.0f);
    }
}

TEST_CASE("With Moho pathing a navigator taking a new goal as its unit steers leaves its "
          "steering's expected meeting as it is",
          "[moho_pathing]") {
    const f32 to_x = GENERATE(20.5f, 24.5f);
    INFO("a move to " << to_x << ", 100.5");
    World w(true);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    const Unit& other = *w.make("tank", 100.5f, 100.5f);
    World::move(tank, 20.5f, 100.5f);
    for (int t = 0; t < 20; ++t) {
        w.sim.tick();
    }
    REQUIRE(tank.navigator().is_moving());
    World::move(tank, to_x, 100.5f);
    w.sim.tick();
    tank.navigator().set_collision(
        {other.entity_id(), static_cast<i32>(w.sim.tick_count()) + 50, other.position(), 1});
    tank.navigator().navigate(tank);
    CHECK(tank.navigator().collision().type == 1);
    CHECK(tank.navigator().collision().other == other.entity_id());
}

TEST_CASE("With Moho pathing an engineer walking up to a guard place it kept to the playable area "
          "searches again, steering for its own cell, each time its guard sets the place again",
          "[moho_pathing][guard]") {
    World w(true);
    const Unit& ward = *w.make("tank", 120.5f, 60.5f);
    Unit& eng = *w.make("tank", 10.5f, 60.5f);
    w.sim.set_playable_rect(0.0f, 0.0f, 64.0f, 128.0f);
    eng.add_category("ENGINEER");
    eng.set_max_build_distance(5.0f);
    osc::sim::UnitCommand guard;
    guard.type = osc::sim::CommandType::Guard;
    guard.target_id = ward.entity_id();
    guard.target_pos = ward.position();
    eng.push_command(guard, true);
    int own_cell = 0;
    for (int t = 0; t < 40; ++t) {
        const osc::sim::Vector3& pos = eng.position();
        const i32 at = osc::sim::footprint_rect(eng.footprint(), pos.x, pos.z).x0;
        w.sim.tick();
        const osc::sim::Vector3* waypoint = eng.navigator().waypoint();
        if (t >= 15 && waypoint && waypoint->x == static_cast<f32>(at) + 0.5f) {
            ++own_cell;
        }
    }
    REQUIRE(eng.navigator().is_moving());
    REQUIRE(eng.navigator().goal().x == 64.0f);
    CHECK(own_cell > 0);
}

TEST_CASE("With Moho pathing a two-point move chain slows for two ticks at the first point without "
          "stopping",
          "[moho_pathing][tick-phases]") {
    World w(true);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    queue_move(tank, 20.5f, 40.5f);
    queue_move(tank, 20.5f, 70.5f);
    f32 into = 0.0f;
    tick_until([&] { into = step_of(w, tank); }, "the tank reaches the first point's cell", 300,
               [&] { return cell_z(tank) == 40; });
    REQUIRE(tank.command_queue().size() == 2);
    const f32 first = step_of(w, tank);
    CHECK(tank.command_queue().size() == 1);
    const f32 second = step_of(w, tank);
    const f32 on = step_of(w, tank);
    CHECK(first < into);
    CHECK(second < first);
    CHECK(second > 0.0f);
    CHECK(on > second);
}

TEST_CASE(
    "With Moho pathing a move with a move or a patrol behind it, a formation's too, runs into its "
    "point at its top speed; with nothing or an aggressive move behind it, it brakes",
    "[moho_pathing]") {
    using osc::sim::CommandType;
    struct Case {
        const char* what;
        std::optional<CommandType> next;
        bool later;
        bool formed;
        bool through;
    };
    const Case c =
        GENERATE(Case{"nothing", std::nullopt, false, false, false},
                 Case{"a move", CommandType::Move, false, false, true},
                 Case{"a move queued on the way", CommandType::Move, true, false, true},
                 Case{"a patrol", CommandType::Patrol, false, false, true},
                 Case{"a formation's move after one", CommandType::Move, false, true, true},
                 Case{"an aggressive move", CommandType::AggressiveMove, false, false, false});
    CAPTURE(c.what);
    World w(true);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    const auto order = [&](CommandType type, f32 z, u32 id) {
        osc::sim::UnitCommand cmd;
        cmd.type = type;
        cmd.target_pos = {20.5f, 10.0f, z};
        cmd.command_id = id;
        cmd.formed = c.formed;
        cmd.speed_cap = c.formed ? 4.0f : 0.0f;
        tank.push_command(cmd, false);
    };
    order(CommandType::Move, 40.5f, 1);
    bool queued = false;
    const auto queue_next = [&] {
        order(*c.next, 70.5f, 2);
        queued = true;
    };
    if (c.next && !c.later) {
        queue_next();
    }
    f32 into = 0.0f;
    tick_until(
        [&] {
            into = step_of(w, tank);
            if (c.next && !queued && cell_z(tank) == 30) {
                queue_next();
            }
        },
        "the tank reaches the first point's cell", 300, [&] { return cell_z(tank) == 40; });
    INFO("into " << into);
    if (c.through) {
        CHECK(into > 0.39f);
    } else {
        CHECK(into < 0.3f);
    }
}

TEST_CASE("With Moho pathing a unit walled in where it stands gives its move up four ticks "
          "after it is set, never moving",
          "[moho_pathing][tick-phases]") {
    World w(true);
    osc::sim::GroundOccupant box;
    box.caps = oc::kLand;
    box.rects = {{19, 19, 22, 20}, {19, 21, 22, 22}, {19, 20, 20, 21}, {21, 20, 22, 21}};
    w.sim.occupy_ground(EntityId::of(9999, 1), box);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    World::move(tank, 60.5f, 60.5f);
    for (int t = 1; t <= 4; ++t) {
        INFO("tick " << t);
        CHECK(step_of(w, tank) == 0.0f);
        CHECK(tank.command_queue().size() == 1);
    }
    CHECK(tank.navigator().moho_path().state() == osc::sim::path::PathNavigator::State::Failed);
    CHECK(step_of(w, tank) == 0.0f);
    CHECK(tank.command_queue().empty());
}

namespace {

void patrol(Unit& u, osc::sim::CommandType type, f32 x, f32 z, bool clear) {
    osc::sim::UnitCommand cmd;
    cmd.type = type;
    cmd.target_pos = {x, 10.0f, z};
    u.push_command(cmd, clear);
}

} // namespace

TEST_CASE("A patrol leg ends on a run of its task within the unit's top speed in cells of its "
          "point",
          "[patrol][pathing]") {
    const bool moho = GENERATE(false, true);
    const int points = GENERATE(1, 2);
    INFO("moho " << moho << ", points " << points);
    World w(moho);
    Unit* tank = w.make("tank", 20.5f, 30.5f);
    patrol(*tank, osc::sim::CommandType::Patrol, 60.5f, 30.5f, true);
    if (points == 2) {
        patrol(*tank, osc::sim::CommandType::Patrol, 20.5f, 30.5f, false);
    }
    tick_until([&] { w.sim.tick(); }, "the first leg ends", 400,
               [&] {
                   return tank->command_queue().empty() ||
                          tank->command_queue().front().target_pos.x != 60.5f;
               });
    const f32 short_of = 60.5f - tank->position().x;
    CHECK(short_of > 1.0f);
    CHECK(short_of <= 4.5f);
    if (points == 1) {
        CHECK(tank->command_queue().empty());
    } else {
        REQUIRE(tank->command_queue().size() == 2);
        CHECK(tank->command_queue().back().target_pos.x == 60.5f);
    }
}

TEST_CASE("A patrol leg lasts to its task's fourth run", "[patrol][pathing]") {
    const bool moho = GENERATE(false, true);
    INFO("moho " << moho);
    World w(moho);
    Unit* tank = w.make("tank", 20.5f, 30.5f);
    patrol(*tank, osc::sim::CommandType::Patrol, 22.5f, 30.5f, true);
    for (int t = 0; t < 18; ++t) {
        w.sim.tick();
    }
    CHECK_FALSE(tank->command_queue().empty());
    w.sim.tick();
    CHECK(tank->command_queue().empty());
}

TEST_CASE("Clearing its orders leaves an attack-move that waits for its path to set off",
          "[patrol][attack-move][pathing][lua]") {
    // Moho's CUnitCommandQueue::ClearCommandQueue only ends the tasks: ~CUnitPatrolTask aborts the
    // move of a unit that is moving, ~CUnitMoveTask any.
    using osc::sim::CommandType;
    const auto [type, wait, goes] = GENERATE(table<CommandType, int, bool>({
        {CommandType::AggressiveMove, 1, true},
        {CommandType::Patrol, 1, true},
        {CommandType::Move, 1, false},
        {CommandType::AggressiveMove, 30, false},
    }));
    const std::string call = GENERATE("IssueClearCommands({made})", "platoon:Stop()");
    INFO("order " << static_cast<int>(type) << ", cleared after " << wait << " by " << call);
    World w(true);
    Unit* tank = w.make("tank", 20.5f, 30.5f);
    if (call != "IssueClearCommands({made})") {
        lua_State* L = w.state.raw();
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, w.sim.get_army(0));
        lua_rawset(L, -3);
        lua_pushvalue(L, -1);
        w.sim.get_army(0)->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        lua_setglobal(L, "brain");
        REQUIRE(w.state
                    .do_string("brain = setmetatable(brain, {__index = moho.aibrain_methods})"
                               " platoon = brain:MakePlatoon('', '')"
                               " brain:AssignUnitsToPlatoon(platoon, {made}, 'Attack', 'None')")
                    .ok());
    }
    patrol(*tank, type, 60.5f, 30.5f, true);
    for (int t = 0; t < wait; ++t) w.sim.tick();
    const f32 from = tank->position().x;
    CHECK((from == 20.5f) == (wait == 1));
    REQUIRE(w.state.do_string(call).ok());
    CHECK(tank->command_queue().empty());
    for (int t = 0; t < 60; ++t) w.sim.tick();
    if (goes) {
        CHECK(tank->position().x > from + 10.0f);
    } else {
        CHECK(tank->position().x < from + 3.0f);
    }
}

TEST_CASE("An attack-move ends as its patrol task's leg does, short of its point",
          "[patrol][attack-move][pathing]") {
    const bool moho = GENERATE(false, true);
    INFO("moho " << moho);
    World w(moho);
    Unit* tank = w.make("tank", 20.5f, 30.5f);
    patrol(*tank, osc::sim::CommandType::AggressiveMove, 60.5f, 30.5f, true);
    int ticks = 0;
    w.run(*tank, "the attack-move ends", 400, ticks);
    const f32 short_of = 60.5f - tank->position().x;
    CHECK(short_of > 1.0f);
    CHECK(short_of <= 4.5f);
}

TEST_CASE("With Moho pathing a patrol leg's end brakes its unit along its spline",
          "[patrol][pathing]") {
    World w(true);
    Unit* tank = w.make("tank", 20.5f, 30.5f);
    patrol(*tank, osc::sim::CommandType::Patrol, 60.5f, 30.5f, true);
    int ticks = 0;
    w.run(*tank, "the patrol ends", 400, ticks);
    const f32 ended = tank->position().x;
    for (int t = 0; t < 30; ++t) {
        w.sim.tick();
    }
    CHECK(tank->position().x - ended > 1.2f);
}

TEST_CASE("With Moho pathing a moving tank whose orders are cleared brakes along its spline",
          "[pathing]") {
    World w(true);
    Unit* tank = w.make("tank", 20.5f, 30.5f);
    World::move(*tank, 60.5f, 30.5f);
    for (int t = 0; t < 60; ++t) {
        w.sim.tick();
    }
    REQUIRE(tank->navigator().busy());
    const f32 cleared = tank->position().x;
    tank->clear_commands();
    for (int t = 0; t < 30; ++t) {
        w.sim.tick();
    }
    CHECK(tank->position().x - cleared > 1.2f);
}

TEST_CASE("With Moho pathing a held tank's steering makes a new move's spline but hands its motion "
          "no node till let go",
          "[pathing]") {
    const bool stun = GENERATE(true, false);
    INFO((stun ? "stunned" : "immobile"));
    World w(true);
    Unit* tank = w.make("tank", 20.5f, 30.5f);
    World::move(*tank, 60.5f, 30.5f);
    for (int t = 0; t < 10; ++t) {
        w.sim.tick();
    }
    REQUIRE(tank->navigator().has_motion_node());
    if (stun) {
        tank->set_stunned(2.0);
    } else {
        tank->set_immobile(true);
    }
    w.sim.tick();
    World::move(*tank, 20.5f, 70.5f);
    bool spline = false;
    for (int t = 0; t < 15; ++t) {
        w.sim.tick();
        spline = spline || tank->navigator().has_spline();
        CHECK_FALSE(tank->navigator().has_motion_node());
    }
    CHECK(spline);
    tank->set_immobile(false);
    for (int t = 0; t < 5; ++t) {
        w.sim.tick();
    }
    const f32 let_go = tank->position().z;
    for (int t = 0; t < 20; ++t) {
        w.sim.tick();
    }
    CHECK(tank->position().z - let_go > 1.0f);
}

TEST_CASE("A stunned tank braking where it stands is Stopping near its motion's target, else "
          "Cruising, till Stopped",
          "[pathing]") {
    const bool near = GENERATE(true, false);
    INFO((near ? "near" : "far"));
    World w(true);
    Unit* tank = w.make("tank", 20.5f, 30.5f);
    for (int t = 0; t < 3; ++t) {
        w.sim.tick();
    }
    tank->set_stunned(5.0);
    w.sim.tick();
    const osc::sim::Vector3 at = tank->position();
    tank->set_motion_target(near ? at : osc::sim::Vector3{at.x, at.y, at.z + 60.0f});
    tank->set_motion_velocity({0.0f, 0.0f, 0.3f});
    REQUIRE(
        w.state
            .do_string("events = {} rawset(made, 'OnMotionHorzEventChange', function(self, new, "
                       "old) table.insert(events, old .. '>' .. new) end)")
            .ok());
    for (int t = 0; t < 10; ++t) {
        w.sim.tick();
    }
    REQUIRE(w.state.do_string("joined = table.concat(events, ', ')").ok());
    lua_State* L = w.state.raw();
    lua_getglobal(L, "joined");
    const std::string events = lua_tostring(L, -1);
    lua_pop(L, 1);
    CHECK(events == (near ? "Stopped>Cruise, Cruise>Stopping, Stopping>Stopped"
                          : "Stopped>Cruise, Cruise>Stopped"));
    CHECK(tank->position().z == at.z);
}

TEST_CASE("With Moho pathing a tank's move is Cruising the tick its motion takes a node, and "
          "Stopping only once below 80% of its top speed",
          "[pathing]") {
    const f32 to = GENERATE(2.0f, 30.0f);
    INFO("a move of " << to);
    World w(true);
    Unit* tank = w.make("tank", 20.5f, 30.5f);
    w.sim.tick();
    World::move(*tank, 20.5f + to, 30.5f);
    using Horz = Unit::MotionHorz;
    std::vector<Horz> seen{Horz::Stopped};
    int first_node = -1;
    int first_event = -1;
    for (int t = 0; t < 150; ++t) {
        w.sim.tick();
        if (first_node < 0 && tank->navigator().has_motion_node()) {
            first_node = t;
        }
        const Horz now = tank->motion_horz();
        if (now != seen.back()) {
            if (first_event < 0) {
                first_event = t;
            }
            CHECK_FALSE((seen.back() == Horz::Stopped && now == Horz::Stopping));
            seen.push_back(now);
        }
        if (now == Horz::Stopping) {
            const osc::sim::Vector3& v = tank->motion_velocity();
            CHECK(std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z) <= 4.0f * 0.080000006f);
        }
    }
    REQUIRE(seen.size() >= 3);
    CHECK(seen[1] == Horz::Cruise);
    CHECK(first_event == first_node);
    CHECK(seen.back() == Horz::Stopped);
}

TEST_CASE("With Moho pathing a long move drives through its target from its second waypoint on, a "
          "short one not",
          "[pathing]") {
    const f32 to = GENERATE(60.0f, 4.0f);
    INFO("a move of " << to);
    World w(true);
    Unit* tank = w.make("tank", 20.5f, 30.5f);
    w.sim.tick();
    World::move(*tank, 20.5f + to, 30.5f);
    std::vector<bool> through;
    osc::sim::Vector3 last{-1, -1, -1};
    for (int t = 0; t < 30 && through.size() < 2; ++t) {
        w.sim.tick();
        const osc::sim::Vector3* wp = tank->navigator().waypoint();
        if (wp && (wp->x != last.x || wp->z != last.z)) {
            last = *wp;
            through.push_back(tank->navigator().through_target());
        }
    }
    REQUIRE_FALSE(through.empty());
    CHECK_FALSE(through[0]);
    if (to > 30.0f) {
        REQUIRE(through.size() == 2);
        CHECK(through[1]);
    } else {
        for (const bool b : through) {
            CHECK_FALSE(b);
        }
    }
}

TEST_CASE("A move aborted on its way to a waypoint short of its goal brakes and heads on at "
          "speed, one aborted at a waypoint in its goal stops at itself",
          "[pathing]") {
    const f32 to = GENERATE(60.0f, 4.0f);
    const bool short_of_goal = to > 30.0f;
    INFO("a move of " << to);
    World w(true);
    Unit* tank = w.make("tank", 20.5f, 30.5f);
    w.sim.tick();
    osc::sim::UnitCommand go;
    go.type = osc::sim::CommandType::Move;
    go.target_pos = {20.5f + to, 10.0f, 30.5f};
    go.command_id = 1;
    tank->push_command(go, true);
    const osc::sim::Navigator& nav = tank->navigator();
    for (int t = 0; t < 40 && tank->motion_horz() != Unit::MotionHorz::TopSpeed; ++t) {
        w.sim.tick();
    }
    REQUIRE(tank->motion_horz() == Unit::MotionHorz::TopSpeed);
    for (int t = 0; t < 5; ++t) {
        w.sim.tick();
    }
    REQUIRE(nav.through_target() == short_of_goal);
    tank->abort_move();
    CHECK(nav.through_target() == short_of_goal);
    {
        std::vector<osc::u8> bytes;
        osc::sim::StateWriter out(bytes);
        osc::sim::StateIO::save(out, *tank);
        Unit back;
        osc::sim::StateReader in(bytes);
        osc::sim::StateIO::load(in, back, w.sim);
        back.navigator().set_speed_through_goal(false);
        CHECK(back.navigator().through_target() == short_of_goal);
    }
    for (int t = 0; t < 60 && nav.has_spline(); ++t) {
        w.sim.tick();
    }
    REQUIRE_FALSE(nav.has_spline());
    const osc::sim::Vector3 p = tank->position();
    const osc::sim::Vector3 m = tank->motion_target();
    const f32 ahead = std::sqrt((m.x - p.x) * (m.x - p.x) + (m.z - p.z) * (m.z - p.z));
    CHECK((ahead > 50.0f) == short_of_goal);
    bool cruised = false;
    for (int t = 0; t < 20; ++t) {
        w.sim.tick();
        cruised = cruised || tank->motion_horz() == Unit::MotionHorz::Cruise;
    }
    CHECK(cruised == short_of_goal);
}

TEST_CASE("With Moho pathing a tank given a new move brakes at its new path's first point if more "
          "nodes of the continuation it ran along were left, and drives through it if it ran along "
          "a first path",
          "[moho_pathing]") {
    const bool continued = GENERATE(true, false);
    INFO("on a continuation " << continued);
    World w(true);
    if (continued) {
        osc::sim::GroundOccupant wall;
        wall.caps = oc::kLand;
        wall.rects = {{60, 0, 62, 70}, {60, 76, 62, static_cast<i32>(kMap)}};
        w.sim.occupy_ground(EntityId::of(9999, 1), wall);
    }
    Unit& tank = *w.make("tank", 30.5f, 20.5f);
    World::move(tank, 100.5f, 20.5f);
    const osc::sim::Navigator& nav = tank.navigator();
    tick_until([&] { w.sim.tick(); }, "the tank is on the path wanted", 400,
               [&] {
                   return tank.position().x > 32.0f &&
                          (nav.moho_path().last_node_index() >= 10) == continued;
               });
    w.sim.tick();
    World::move(tank, 100.5f, 100.5f);
    tick_until([&] { w.sim.tick(); }, "its navigator takes the new goal", 5,
               [&] { return nav.goal_pos(tank).z == 100.5f; });
    CHECK_FALSE(nav.through_target());
    const osc::sim::Vector3 own = *nav.waypoint();
    tick_until(
        [&] { w.sim.tick(); }, "the tank steers along its new path", 10,
        [&] { return std::hypot(nav.waypoint()->x - own.x, nav.waypoint()->z - own.z) > 2.0f; });
    REQUIRE(nav.waypoint()->z != 100.5f);
    CHECK(nav.through_target() == !continued);
}

TEST_CASE("An attack's end aborts its unit's move, whether it drives or already brakes",
          "[pathing]") {
    const bool braking = GENERATE(false, true);
    INFO("braking: " << braking);
    World w(true);
    Unit* tank = w.make("tank", 20.5f, 30.5f);
    Unit* other = w.make("tank", 60.5f, 60.5f);
    w.sim.tick();
    osc::sim::UnitCommand go;
    go.type = osc::sim::CommandType::Move;
    go.target_pos = {80.5f, 10.0f, 30.5f};
    go.command_id = 1;
    tank->push_command(go, true);
    const osc::sim::Navigator& nav = tank->navigator();
    for (int t = 0; t < 40 && tank->motion_horz() != Unit::MotionHorz::TopSpeed; ++t) {
        w.sim.tick();
    }
    REQUIRE(tank->motion_horz() == Unit::MotionHorz::TopSpeed);
    osc::u32 id = 1;
    const auto attack = [&] {
        osc::sim::UnitCommand c;
        c.type = osc::sim::CommandType::Attack;
        c.target_id = other->entity_id();
        c.target_pos = other->position();
        c.command_id = ++id;
        tank->push_command(c, true);
        w.sim.tick();
        REQUIRE(tank->command_queue().empty());
    };
    attack();
    REQUIRE_FALSE(nav.busy());
    REQUIRE(nav.has_spline());
    const size_t fresh = nav.spline().current();
    if (braking) {
        for (int t = 0; t < 3; ++t) {
            w.sim.tick();
        }
        REQUIRE(nav.has_spline());
        REQUIRE(nav.spline().current() > fresh);
        attack();
    }
    CHECK(nav.spline().current() == fresh);
}

TEST_CASE("A move whose navigator aborts ends as Moho's move task hears AINAVEVENT_Aborted",
          "[pathing]") {
    const bool moho = GENERATE(false, true);
    INFO("moho " << moho);
    World w(moho);
    Unit* tank = w.make("tank", 20.5f, 30.5f);
    osc::sim::UnitCommand go;
    go.type = osc::sim::CommandType::Move;
    go.target_pos = {60.5f, 10.0f, 30.5f};
    go.command_id = 1;
    tank->push_command(go, true);
    for (int t = 0; t < 30; ++t) {
        w.sim.tick();
    }
    REQUIRE_FALSE(tank->command_queue().empty());
    tank->abort_move();
    w.sim.tick();
    CHECK(tank->command_queue().empty());
}

TEST_CASE("With Moho pathing a navigator's goal position is its goal cell's centre while it moves, "
          "and its unit's place when it has no move",
          "[moho_pathing]") {
    World w(true);
    Unit& tank = *w.make("tank", 20.5f, 30.5f);
    Unit& big = *w.make("bigtank", 20.5f, 70.5f);
    CHECK(tank.navigator().goal_pos(tank).x == tank.position().x);
    CHECK(tank.navigator().goal_pos(tank).z == tank.position().z);
    World::move(tank, 60.95f, 30.05f);
    World::move(big, 60.95f, 70.05f);
    for (int t = 0; t < 3; ++t) {
        w.sim.tick();
    }
    REQUIRE(tank.navigator().busy());
    CHECK(tank.navigator().goal_pos(tank).x == 60.5f);
    CHECK(tank.navigator().goal_pos(tank).z == 30.5f);
    REQUIRE(big.navigator().busy());
    CHECK(big.navigator().goal_pos(big).x == 60.5f);
    CHECK(big.navigator().goal_pos(big).z == 70.5f);
    int ticks = 0;
    w.run(tank, "the tank arrives", 400, ticks);
    CHECK(tank.navigator().goal_pos(tank).x == tank.position().x);
    CHECK(tank.navigator().goal_pos(tank).z == tank.position().z);
}

TEST_CASE("With Moho pathing a unit passing one pushed toward it steps aside only if they meet "
          "in 3D, as UnitsWillCollide measures",
          "[moho_pathing]") {
    const auto steps_aside = [](f32 rise) {
        World w(true);
        Unit& a = *w.make("tank", 64.75f, 65.75f);
        Unit& b = *w.make("tank", 64.5f, 64.5f);
        World::move(b, 64.5f, 120.5f);
        tick_until([&] { w.sim.tick(); }, "B on its spline", 10,
                   [&] { return b.navigator().has_spline(); });
        const osc::sim::Vector3 at = a.position();
        a.set_position({at.x, at.y + rise, at.z});
        a.advance_coords();
        a.set_motion_velocity({-0.005f, 0, -0.04f});
        b.set_motion_velocity({0, 0, 0.2f});
        const auto now = static_cast<i32>(w.sim.tick_count());
        b.navigator().set_collision({a.entity_id(), now, a.position(), 1});
        osc::sim::steer_units(w.sim, {b.entity_id()});
        return b.navigator().sidestepping();
    };
    CHECK(steps_aside(0.0f));
    CHECK_FALSE(steps_aside(3.0f));
}

TEST_CASE("navigate_units_parallel matches forced-serial bit-for-bit across 85 moving units, "
          "may_stop barriers, and mid-run re-orders",
          "[moho_pathing]") {
    const auto setup_world = [](World& w, std::vector<EntityId>& ids) {
        w.sim.entity_registry().init_spatial_grid(kMap, kMap);
        osc::sim::GroundOccupant wall;
        wall.caps = oc::kLand;
        wall.rects = {{60, 0, 62, 54}, {60, 74, 62, static_cast<i32>(kMap)}};
        w.sim.occupy_ground(EntityId::of(9999, 1), wall);
        ids.reserve(85);
        for (int i = 0; i < 85; ++i) {
            const int col = i % 10;
            const int row = i / 10;
            const f32 x = 10.5f + static_cast<f32>(col) * 4.5f;
            const f32 z = 10.5f + static_cast<f32>(row) * 11.0f;
            Unit* u = w.make(i % 4 == 0 ? "bigtank" : "tank", x, z);
            ids.push_back(u->entity_id());
        }
        w.sim.tick();
        for (int i = 0; i < 85; ++i) {
            auto* u = static_cast<Unit*>(w.sim.entity_registry().find(ids[static_cast<size_t>(i)]));
            // Put a few units on short moves near the middle of `ids` so they hit may_stop()
            // barriers while >64 active units remain in parallel runs.
            if (i == 42 || i == 80) {
                World::move(*u, u->position().x + 2.5f, u->position().z);
            } else {
                World::move(*u, 112.5f - static_cast<f32>(i % 5) * 4.0f,
                            12.5f + static_cast<f32>((i * 7) % 100));
            }
        }
        // Advance a few ticks so searches complete and units are actively navigating paths.
        for (int t = 0; t < 6; ++t) w.sim.tick();
    };

    World w_par(true);
    World w_ser(true);
    std::vector<EntityId> ids_par;
    std::vector<EntityId> ids_ser;
    setup_world(w_par, ids_par);
    setup_world(w_ser, ids_ser);
    REQUIRE(ids_par == ids_ser);
    REQUIRE(w_par.sim.compute_sync_checksum() == w_ser.sim.compute_sync_checksum());

    osc::sim::PrepareMoveCache cache_par;
    osc::sim::PrepareMoveCache cache_ser;
    const auto queue_fp = [](osc::sim::SimState& sim) {
        osc::sim::Fnv h;
        sim.get_army(0)->path_queue().fingerprint(h);
        return h.h;
    };

    for (int step = 0; step < 40; ++step) {
        if (step == 15) {
            // Re-order a subset mid-run to mix moho_pending barriers with active parallel runs.
            for (size_t i = 0; i < 85; i += 25) {
                auto* up = static_cast<Unit*>(w_par.sim.entity_registry().find(ids_par[i]));
                auto* us = static_cast<Unit*>(w_ser.sim.entity_registry().find(ids_ser[i]));
                World::move(*up, 115.5f, 95.5f);
                World::move(*us, 115.5f, 95.5f);
            }
        }
        osc::sim::navigate_units_parallel(w_par.sim, ids_par, cache_par,
                                          &osc::WorkerPool::instance());
        osc::sim::navigate_units_parallel(w_ser.sim, ids_ser, cache_ser, nullptr);
        INFO("parallel navigate step " << step);
        REQUIRE(queue_fp(w_par.sim) == queue_fp(w_ser.sim));
        REQUIRE(w_par.sim.compute_sync_checksum() == w_ser.sim.compute_sync_checksum());

        w_par.sim.tick();
        w_ser.sim.tick();
        REQUIRE(w_par.sim.compute_sync_checksum() == w_ser.sim.compute_sync_checksum());
    }
}

namespace {

std::vector<u32> checksums(bool with_pool, int ticks, const std::function<void(World&)>& play) {
    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;
    osc::WorkerPool::instance().set_enabled(with_pool);
    World w(true);
    w.sim.build_spatial_grid();
    play(w);
    std::vector<u32> sums;
    sums.reserve(static_cast<size_t>(ticks));
    for (int t = 0; t < ticks; ++t) {
        w.sim.tick();
        sums.push_back(w.sim.compute_sync_checksum());
    }
    return sums;
}

void same_with_and_without_the_pool(int ticks, const std::function<void(World&)>& play) {
    const std::vector<u32> pool = checksums(true, ticks, play);
    const std::vector<u32> serial = checksums(false, ticks, play);
    const auto parted = std::mismatch(pool.begin(), pool.end(), serial.begin());
    INFO("they part at tick " << (parted.first - pool.begin()) + 1);
    CHECK(parted.first == pool.end());
}

void cross_two_blocks(World& w) {
    for (int row = 0; row < 7; ++row) {
        for (int col = 0; col < 10; ++col) {
            const f32 x = static_cast<f32>(col) * 3.0f;
            const f32 z = static_cast<f32>(row) * 3.0f;
            World::move(*w.make("tank", 20.5f + x, 25.5f + z), 90.5f - x, 85.5f - z);
            World::move(*w.make("tank", 90.5f - x, 85.5f - z), 20.5f + x, 25.5f + z);
        }
    }
}

} // namespace

TEST_CASE("A crowd steers the same with the worker pool and without it",
          "[moho_pathing][parallel]") {
    same_with_and_without_the_pool(120, cross_two_blocks);
}

TEST_CASE("A crowd of moving, patrolling, attacking and guarding tanks, some of them stunned, "
          "steers the same with the worker pool and without it",
          "[moho_pathing][parallel][steering]") {
    same_with_and_without_the_pool(150, [](World& w) {
        const EntityId mark = w.make("pgen", 60.0f, 116.0f)->entity_id();
        EntityId last{};
        for (int i = 0; i < 160; ++i) {
            const bool east = i % 2 != 0;
            const auto across = static_cast<f32>(i / 2 % 10) * 3.0f;
            const int row = i / 20;
            const auto down = static_cast<f32>(row) * 3.0f;
            Unit& u = *w.make("tank", east ? 90.5f - across : 20.5f + across, 40.5f + down);
            u.add_category("DIRECTFIRE");
            osc::sim::UnitCommand cmd;
            cmd.target_pos = {east ? 20.5f : 90.5f, 10.0f, 60.5f - down};
            switch (i % 5) {
            case 0: cmd.type = osc::sim::CommandType::Patrol; break;
            case 1: cmd.type = osc::sim::CommandType::AggressiveMove; break;
            case 2:
                cmd.type = osc::sim::CommandType::Attack;
                cmd.target_id = mark;
                break;
            case 3:
                cmd.type = osc::sim::CommandType::Guard;
                cmd.target_id = last;
                break;
            default: cmd.type = osc::sim::CommandType::Move; break;
            }
            u.push_command(cmd, true);
            if (i % 11 == 0) {
                u.set_stunned(2.0 + 0.1 * i);
            }
            last = u.entity_id();
        }
    });
}

TEST_CASE("Floating units cross a shore the same with the worker pool and without it",
          "[moho_pathing][parallel]") {
    same_with_and_without_the_pool(200, [](World& w) {
        std::vector<osc::u16> heights(static_cast<size_t>(kMap + 1) * (kMap + 1), 1280);
        for (size_t z = 0; z <= kMap; ++z) {
            for (size_t x = 0; x < 64; ++x) {
                heights[z * (kMap + 1) + x] =
                    x < 40 ? 0 : static_cast<osc::u16>((x - 40) * 1280 / 24);
            }
        }
        osc::map::Heightmap hm(kMap, kMap, 1.0f / 128.0f, std::move(heights));
        w.sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 5.0f, true));
        NamedFootprint floats = land_class(1, "WaterLand1x1");
        floats.caps = oc::kLand | oc::kWater;
        floats.max_water_depth = 1000.0f;
        w.store.add_footprint_class(floats);
        w.sim.build_pathfinding_grid();
        w.add_blueprint("floater",
                        "{BlueprintId = 'floater', Categories = {'LAND', 'MOBILE'},"
                        " Defense = {MaxHealth = 100}, SizeX = 0.7, SizeY = 0.5, SizeZ = 0.9,"
                        " Footprint = {SizeX = 1, SizeZ = 1},"
                        " Physics = {MotionType = 'RULEUMT_AmphibiousFloating', MaxSpeed = 4,"
                        "  MaxAcceleration = 4, MaxBrake = 4, TurnRate = 180, TurnRadius = 0}}");
        for (int i = 0; i < 40; ++i) {
            const f32 z = 4.5f + static_cast<f32>(i) * 3.0f;
            World::move(*w.make("floater", i % 2 ? 70.5f : 36.5f, z), i % 2 ? 36.5f : 70.5f, z);
        }
    });
}

TEST_CASE("A spline made ahead for a goal its unit stands on leaves the next the same start",
          "[moho_pathing][parallel]") {
    const auto nodes = [](bool ahead) {
        World w(true);
        Unit& tank = *w.make("tank", 20.5f, 20.5f);
        osc::sim::Navigator& nav = tank.navigator();
        const auto go = [&](const osc::sim::Vector3& to, bool carry_on) {
            const auto type = osc::sim::path::PathType::Normal;
            if (ahead) {
                nav.adopt_spline(nav.compute_spline_readonly(tank, to, type, carry_on));
            } else {
                nav.spline_generate(tank, to, type, carry_on);
            }
        };
        go({90.5f, 10.0f, 20.5f}, false);
        go(tank.position(), false);
        go({90.5f, 10.0f, 60.5f}, true);
        std::vector<osc::sim::Vector3> at;
        for (const osc::sim::path::Node& n : nav.spline().nodes()) {
            at.push_back(n.position);
        }
        return at;
    };
    const auto want = nodes(false);
    const auto got = nodes(true);
    REQUIRE_FALSE(want.empty());
    REQUIRE(got.size() == want.size());
    for (size_t i = 0; i < want.size(); ++i) {
        CAPTURE(i);
        CHECK(got[i].x == want[i].x);
        CHECK(got[i].z == want[i].z);
    }
}

TEST_CASE("A tank outside the playable area drives from where it stands, not from the area's edge",
          "[moho_pathing][playable]") {
    const bool moho = GENERATE(true, false);
    INFO((moho ? "Moho pathing" : "grid pathing"));
    World w(moho);
    w.sim.set_playable_rect(0.0f, 0.0f, 64.0f, 64.0f);
    Unit& tank = *w.make("tank", 32.5f, 64.5f);
    World::move(tank, 32.5f, 40.5f);
    const osc::sim::Vector3 start = tank.position();
    tick_until([&] { w.sim.tick(); }, "the tank moves", 60,
               [&] { return tank.position().x != start.x || tank.position().z != start.z; });
    CHECK(tank.position().z > 64.0f);
}

TEST_CASE("With Moho pathing off, a held tank outside the playable area brakes where it is",
          "[moho_pathing][playable]") {
    World w(false);
    w.sim.set_playable_rect(0.0f, 0.0f, 64.0f, 64.0f);
    Unit& tank = *w.make("tank", 32.5f, 60.5f);
    World::move(tank, 32.5f, 20.5f);
    for (int t = 0; t < 10; ++t) {
        w.sim.tick();
    }
    REQUIRE(tank.navigator().is_moving());
    const osc::sim::Vector3 at = tank.position();
    tank.set_position({at.x, at.y, 70.5f});
    tank.navigator().hold(5, EntityId());
    w.sim.tick();
    CHECK(tank.position().z > 64.0f);
}

TEST_CASE("With Moho pathing off, tanks pushed apart outside the playable area stay outside it",
          "[moho_pathing][playable]") {
    World w(false);
    w.sim.set_playable_rect(0.0f, 0.0f, 64.0f, 64.0f);
    Unit& a = *w.make("tank", 32.5f, 64.5f);
    Unit& b = *w.make("tank", 32.75f, 64.5f);
    w.sim.tick();
    REQUIRE(b.position().x - a.position().x > 0.25f);
    CHECK(a.position().z == 64.5f);
    CHECK(b.position().z == 64.5f);
}

TEST_CASE("A unit's motion target is kept to the playable area, or to the map for an army that "
          "ignores it",
          "[moho_pathing][playable]") {
    const bool whole_map = GENERATE(true, false);
    INFO((whole_map ? "whole map" : "playable area"));
    World w(true);
    Unit& tank = *w.make("tank", 20.5f, 30.5f);
    w.sim.get_army(0)->set_use_whole_map(whole_map);
    tank.set_motion_target({-5.0f, 10.0f, 300.0f});
    CHECK(tank.motion_target().x == 0.0f);
    CHECK(tank.motion_target().z == 128.0f);
    w.sim.set_playable_rect(8.0f, 8.0f, 64.0f, 64.0f);
    tank.set_motion_target({-5.0f, 10.0f, 90.0f});
    CHECK(tank.motion_target().x == (whole_map ? 0.0f : 8.0f));
    CHECK(tank.motion_target().z == (whole_map ? 90.0f : 64.0f));
    CHECK(tank.motion_target().y == 10.0f);
}

TEST_CASE("With Moho pathing a unit checking whom it meets yields to a smaller one that attacks, "
          "not to one on a move, in a crowd too",
          "[moho_pathing][steering]") {
    const bool crowd = GENERATE(false, true);
    const bool attacks = GENERATE(false, true);
    CAPTURE(crowd, attacks);
    World w(true);
    w.sim.build_spatial_grid();
    w.add_blueprint("wide",
                    "{BlueprintId = 'wide', Categories = {'LAND', 'MOBILE'},"
                    " Defense = {MaxHealth = 100}, SizeX = 2.4, SizeY = 1, SizeZ = 2.4,"
                    " Footprint = {SizeX = 3, SizeZ = 3},"
                    " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 4, MaxAcceleration = 4,"
                    "  MaxBrake = 4, TurnRate = 180, TurnRadius = 0}}");
    if (crowd) {
        for (int i = 0; i < 128; ++i) {
            const osc::sim::Vector3 at = grid_spot(i, 32, 10.5f, 100.5f, 3.0f, 3.0f);
            w.make("tank", at.x, at.z);
        }
    }
    Unit& wide = *w.make("wide", 60.5f, 60.5f);
    Unit& tank = *w.make("tank", 60.5f, 56.5f);
    World::move(wide, 60.5f, 90.5f);
    osc::sim::UnitCommand order;
    order.type = osc::sim::CommandType::Move;
    order.target_pos = {60.5f, 10.0f, 90.5f};
    order.command_id = 77;
    tank.push_command(order, true);
    tick_until([&] { w.sim.tick(); }, "both on their splines", 10,
               [&] { return wide.navigator().has_spline() && tank.navigator().has_spline(); });
    if (attacks) {
        tank.commands_with_id(77).front()->type = osc::sim::CommandType::Attack;
    }
    wide.navigator().clear_collision();
    tank.navigator().clear_collision();
    osc::sim::steer_stop(w.sim, wide);
    CHECK((wide.navigator().collision().other == tank.entity_id()) == attacks);
    CHECK((tank.navigator().collision().other == wide.entity_id()) == !attacks);
}

namespace {

constexpr f32 kLong = 0.9f;
constexpr f32 kAccel = 4.0f;

/// Moho's ComputeBrakingLeadDistance of a velocity a tick.
f32 lead_a_tick(const osc::sim::Vector3& v) {
    const f32 speed = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z) * 10.0f;
    return speed * speed / (kAccel * 2.0f);
}

f32 lead_a_second(const osc::sim::Vector3& v) {
    return (v.x * v.x + v.y * v.y + v.z * v.z) / (kAccel * 2.0f);
}

bool boxes_touch(f32 at, f32 lead, f32 other) {
    const f32 apart = other - (lead + at);
    return !(std::abs(apart) > static_cast<f32>(static_cast<f64>((kLong + lead) * 0.5f) +
                                                static_cast<f64>(kLong * 0.5f)));
}

std::optional<f32> edge_of(f32 at, f32 lead, f32 other_lead, bool meets) {
    f32 z = at + lead * 1.5f + kLong;
    for (int k = 0; k < 4; ++k) {
        z = std::nextafter(z, 0.0f);
    }
    for (int k = 0; k < 8; ++k) {
        z = std::nextafter(z, 1000.0f);
        if (boxes_touch(at, lead, z) == meets && boxes_touch(at, other_lead, z) != meets) {
            return z;
        }
    }
    return std::nullopt;
}

struct Edge {
    osc::sim::Vector3 v;
    f32 z = 0;
};

std::optional<Edge> edge_from(f32 at, bool meets) {
    osc::sim::Vector3 v{0.12f, 0.0f, 0.28f};
    for (int i = 0; i < 100000; ++i) {
        v.x = std::nextafter(v.x, 1.0f);
        const f32 second = lead_a_second({v.x * 10.0f, v.y * 10.0f, v.z * 10.0f});
        if (const auto z = edge_of(at, lead_a_tick(v), second, meets)) {
            return Edge{v, *z};
        }
    }
    return std::nullopt;
}

void drives_at(Unit& u, const osc::sim::Vector3& v) {
    u.set_velocity({v.x * 10.0f, v.y * 10.0f, v.z * 10.0f});
    u.set_motion_velocity(v);
}

struct Meeting {
    World w{true};
    Unit& a = *w.make("tank", 64.5f, 4.5f);
    Unit& b = *w.make("tank", 64.5f, 8.5f);

    Meeting(const osc::sim::Vector3& a_at, const osc::sim::Vector3& b_at) {
        World::move(a, 64.5f, 60.5f);
        tick_until([&] { w.sim.tick(); }, "the first on its spline", 10,
                   [&] { return a.navigator().has_spline(); });
        a.navigator().spline_stop();
        a.set_orientation({0.0f, 0.0f, 0.0f, 1.0f});
        a.set_position(a_at);
        b.set_position(b_at);
        a.advance_coords();
        b.advance_coords();
    }

    bool avoids() {
        const auto now = static_cast<i32>(w.sim.tick_count());
        a.navigator().set_collision({b.entity_id(), now, b.position(), 1});
        osc::sim::steer_units(w.sim, {a.entity_id()});
        REQUIRE(a.navigator().has_spline());
        const auto type = a.navigator().spline().type();
        return type == osc::sim::path::PathType::Brake ||
               type == osc::sim::path::PathType::Sidestep;
    }
};

} // namespace

TEST_CASE(
    "With Moho pathing a unit at a meeting leads its box by a tick's velocity ten times over, "
    "to the last bit",
    "[moho_pathing][steering]") {
    const bool meets = GENERATE(true, false);
    constexpr f32 kAt = 2.5f;
    const std::optional<Edge> edge = edge_from(kAt, meets);
    REQUIRE(edge);
    CAPTURE(meets, edge->v.x, edge->z);
    Meeting m({64.5f, 10.0f, kAt}, {64.5f, 10.0f, edge->z});
    drives_at(m.a, edge->v);
    m.b.set_drive({});
    drives_at(m.b, {0.02f, 0.0f, 0.0f});
    CHECK(m.avoids() == meets);
}

TEST_CASE("With Moho pathing a unit looking along its path leads its box by its velocity a tick at "
          "first, then by its raw steps between nodes, to the last bit",
          "[moho_pathing][steering]") {
    struct Row {
        int step;
        bool meets;
    };
    const Row row = GENERATE(Row{0, true}, Row{0, false}, Row{3, true}, Row{3, false});
    CAPTURE(row.step, row.meets);
    World w(true);
    Unit& runner = *w.make("tank", 64.5f, 4.5f);
    Unit& still = *w.make("tank", 64.5f, 40.5f);
    World::move(runner, 64.5f, 90.5f);
    tick_until([&] { w.sim.tick(); }, "it is on its spline", 10,
               [&] { return runner.navigator().has_spline(); });
    runner.set_position({64.5f, 10.0f, 4.5f});
    const auto node = [&](int i) {
        const osc::sim::path::Spline& spline = runner.navigator().spline();
        return spline.nodes()[spline.current() + static_cast<size_t>(i)].position;
    };
    std::optional<f32> at;
    for (int i = 0; i < 1000 && !at; ++i) {
        runner.set_orientation(osc::sim::euler_to_quat(0.6f, 0.0f, 0.0f));
        runner.advance_coords();
        runner.set_motion_velocity({});
        const f32 far = 84.5f + static_cast<f32>(i) * 0.01f;
        runner.navigator().spline_generate(runner, {far, 10.0f, 34.5f},
                                           osc::sim::path::PathType::Normal, false);
        if (row.step == 0) {
            if (const auto edge = edge_from(node(0).z, row.meets)) {
                at = edge->z;
                drives_at(runner, edge->v);
            }
        } else {
            const osc::sim::Vector3 raw{node(row.step).x - node(row.step - 3).x, 0.0f,
                                        node(row.step).z - node(row.step - 3).z};
            at = edge_of(node(row.step).z, lead_a_tick(raw),
                         lead_a_second({raw.x / 0.1f, 0.0f, raw.z / 0.1f}), row.meets);
        }
    }
    REQUIRE(at);
    runner.set_orientation({0.0f, 0.0f, 0.0f, 1.0f});
    runner.advance_coords();
    still.set_position({node(row.step).x, node(0).y, *at});
    still.advance_coords();
    osc::sim::UnitCommand guard;
    guard.type = osc::sim::CommandType::Guard;
    guard.target_id = runner.entity_id();
    still.push_command(guard, true);
    const auto now = static_cast<i32>(w.sim.tick_count());
    runner.navigator().set_collision({still.entity_id(), now, still.position(), 1});
    osc::sim::steer_units(w.sim, {runner.entity_id()});
    const osc::sim::Navigator::Collision& met = still.navigator().collision();
    CHECK((met.other == runner.entity_id() && met.tick == now + row.step) == row.meets);
}

TEST_CASE("With Moho pathing two units closing at a thousandth a tick or less don't meet, their "
          "speeds a tick squared and summed z, x, y",
          "[moho_pathing][steering]") {
    const auto closing = [](f32 speed) {
        return osc::sim::Vector3{speed * 0.86602540f, 0.0f, speed * -0.5f};
    };
    const auto avoids = [&](const osc::sim::Vector3& v) {
        Meeting m({64.5f, 10.0f, 4.5f}, {64.5f, 10.0f, 5.1f});
        drives_at(m.a, {});
        drives_at(m.b, v);
        return m.avoids();
    };
    CHECK(avoids(closing(0.00101f)));
    CHECK_FALSE(avoids(closing(0.00099f)));

    const auto closes = [](const osc::sim::Vector3& v) {
        return v.z * v.z + v.x * v.x + v.y * v.y > 1.0e-6f;
    };
    const auto closes_a_second = [](const osc::sim::Vector3& v) {
        const f32 x = v.x * 10.0f;
        const f32 z = v.z * 10.0f;
        return z * z + x * x > 1.0e-4f;
    };
    for (const bool above : {true, false}) {
        CAPTURE(above);
        std::optional<osc::sim::Vector3> v;
        for (int i = 0; i < 10000 && !v; ++i) {
            osc::sim::Vector3 at = closing(0.001f);
            at.x += static_cast<f32>(i) * 1.0e-9f;
            at.z = -std::sqrt(1.0e-6f - at.x * at.x);
            for (int k = 0; k < 4; ++k) {
                at.z = std::nextafter(at.z, -1.0f);
            }
            for (int k = 0; k < 8 && !v; ++k) {
                if (closes(at) == above && closes_a_second(at) != above) {
                    v = at;
                }
                at.z = std::nextafter(at.z, 0.0f);
            }
        }
        REQUIRE(v);
        CHECK(avoids(*v) == above);
    }
}

TEST_CASE("With Moho pathing a meeting reads a push a unit took since its last step",
          "[moho_pathing][steering]") {
    const bool pushed = GENERATE(true, false);
    CAPTURE(pushed);
    Meeting m({64.5f, 10.0f, 4.5f}, {64.5f, 10.0f, 5.1f});
    drives_at(m.a, {});
    drives_at(m.b, {});
    if (pushed) {
        m.b.set_motion_velocity({0.05f, 0.0f, -0.03f});
    }
    CHECK(m.avoids() == pushed);
}

TEST_CASE("With Moho pathing a unit let go after a stun or a hold sets off again only if it moves, "
          "patrols or attacks",
          "[moho_pathing][steering]") {
    struct Row {
        const char* order;
        bool sets_off;
    };
    const bool stun = GENERATE(true, false);
    const Row row = GENERATE(Row{"move", true}, Row{"patrol", true}, Row{"attack-move", true},
                             Row{"attack", true}, Row{"a guard's follow", false},
                             Row{"no order, stepping aside", false});
    CAPTURE(row.order, stun);
    const std::string_view kind = row.order;
    World w(true);
    const Unit& mark = *w.make("pgen", 90.0f, 30.0f);
    Unit& tank = *w.make("tank", 20.5f, 30.5f);
    tank.add_category("DIRECTFIRE");
    osc::sim::UnitCommand order;
    order.target_pos = {90.5f, 10.0f, 30.5f};
    if (kind == "move") {
        order.type = osc::sim::CommandType::Move;
    } else if (kind == "patrol") {
        order.type = osc::sim::CommandType::Patrol;
    } else if (kind == "attack-move") {
        order.type = osc::sim::CommandType::AggressiveMove;
    } else {
        order.type =
            kind == "attack" ? osc::sim::CommandType::Attack : osc::sim::CommandType::Guard;
        order.target_id = mark.entity_id();
    }
    if (kind == "no order, stepping aside") {
        tank.step_aside(order.target_pos, w.sim.sim_context());
    } else {
        tank.push_command(order, true);
    }
    tick_until([&] { w.sim.tick(); }, "it is under way", 30,
               [&] { return tank.position().x > 22.0f; });
    const f32 ahead = tank.navigator().spline().nodes().back().position.x;
    REQUIRE(ahead > tank.position().x + 2.0f);
    if (stun) {
        tank.set_stunned(2.0);
    } else {
        tank.set_immobile(true);
    }
    for (int t = 0; t < 15; ++t) {
        w.sim.tick();
        REQUIRE_FALSE(tank.navigator().has_spline());
    }
    REQUIRE(tank.navigator().busy());
    REQUIRE(tank.navigator().steer_destination());
    const f32 held_at = tank.position().x;
    tank.set_immobile(false);
    tick_until([&] { w.sim.tick(); }, "its steering is let go", 10,
               [&] { return !tank.navigator().steer_paused(); });
    CHECK(tank.navigator().has_spline() == row.sets_off);
    if (row.sets_off) {
        CHECK(std::abs(tank.navigator().spline().nodes().front().position.x - held_at) < 0.5f);
    } else {
        CHECK(tank.position().x == held_at);
    }
}

namespace {

/// The world's map as a lake: its bed at 0 west of x = 40, a ramp up to land at 10 from x = 64,
/// and its water at 5. A walker's class stands on both, whatever its motion type.
struct LakeWorld : World {
    LakeWorld() : World(true) {
        std::vector<osc::u16> heights(static_cast<size_t>(kMap + 1) * (kMap + 1), 1280);
        for (size_t z = 0; z <= kMap; ++z) {
            for (size_t x = 0; x < 64; ++x) {
                heights[z * (kMap + 1) + x] =
                    x < 40 ? 0 : static_cast<osc::u16>((x - 40) * 1280 / 24);
            }
        }
        osc::map::Heightmap hm(kMap, kMap, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 5.0f, true));
        NamedFootprint walks = land_class(1, "Amphibious1x1");
        walks.caps = oc::kLand | oc::kSeabed;
        walks.max_water_depth = 25.0f;
        store.add_footprint_class(walks);
        sim.build_pathfinding_grid();
        add_blueprint("walker", "{BlueprintId = 'walker', Categories = {'LAND', 'MOBILE'},"
                                " Defense = {MaxHealth = 100}, SizeX = 0.7, SizeY = 0.5,"
                                " SizeZ = 0.9, Footprint = {SizeX = 1, SizeZ = 1},"
                                " Physics = {MotionType = 'RULEUMT_Amphibious', MaxSpeed = 4,"
                                "  MaxAcceleration = 4, MaxBrake = 4, TurnRate = 180,"
                                "  TurnRadius = 0}}");
    }

    Unit& walking() {
        Unit& u = *make("walker", 10.5f, 20.5f);
        REQUIRE(u.layer() == "Seabed");
        move(u, 34.5f, 20.5f);
        for (int t = 0; t < 15; ++t) {
            sim.tick();
        }
        REQUIRE(u.position().x > 12.0f);
        REQUIRE(u.motion_horz() != Unit::MotionHorz::Stopped);
        return u;
    }
};

} // namespace

TEST_CASE("A unit on a layer its motion type can't be on stands and wears away, whatever its order",
          "[moho_pathing][layer]") {
    const bool valid = GENERATE(true, false);
    INFO((valid ? "amphibious" : "land") << " on the seabed");
    LakeWorld w;
    Unit& u = w.walking();
    if (!valid) {
        u.set_motion_type("RULEUMT_Land");
    }
    const osc::sim::Vector3 at = u.position();
    const osc::sim::Quaternion facing = u.orientation();
    for (int t = 1; t <= 20; ++t) {
        w.sim.tick();
        CAPTURE(t);
        CHECK(u.layer() == "Seabed");
        if (valid) {
            CHECK(u.health() == 100.0f);
            CHECK(u.motion_horz() != Unit::MotionHorz::Stopped);
        } else {
            CHECK(u.health() == Catch::Approx(100.0f - static_cast<f32>(t)));
            CHECK(u.motion_horz() == Unit::MotionHorz::Stopped);
            CHECK(u.position().x == at.x);
            CHECK(u.position().z == at.z);
        }
    }
    CHECK(u.command_queue().size() == 1);
    if (valid) {
        CHECK(u.position().x > at.x + 4.0f);
        return;
    }
    CHECK(u.orientation().y == Catch::Approx(facing.y));
    u.set_motion_type("RULEUMT_Amphibious");
    for (int t = 0; t < 40; ++t) {
        w.sim.tick();
    }
    CHECK(u.health() == Catch::Approx(80.0f));
    CHECK(u.position().x > at.x + 4.0f);
}

TEST_CASE("A unit off its layers dies where it stands, at its hundredth tick there",
          "[moho_pathing][layer]") {
    LakeWorld w;
    Unit& u = w.walking();
    u.set_motion_type("RULEUMT_Land");
    const osc::sim::Vector3 at = u.position();
    const osc::sim::EntityId id = u.entity_id();
    f32 last = 0.0f;
    const int ticks = tick_until(
        [&] {
            last = u.position().x;
            w.sim.tick();
        },
        "the unit dies", 110,
        [&] {
            const osc::sim::Entity* e = w.sim.entity_registry().find(id);
            return !e || e->destroyed() || static_cast<const Unit*>(e)->is_dying();
        });
    CHECK(ticks == 100);
    CHECK(last == at.x);
}

TEST_CASE("A unit turns its hull to a parked attack's facing only on a layer of its own, held or "
          "free",
          "[moho_pathing][layer]") {
    const bool valid = GENERATE(true, false);
    const bool held = GENERATE(true, false);
    INFO((valid ? "amphibious" : "land") << " on the seabed, " << (held ? "held" : "free"));
    LakeWorld w;
    Unit& u = *w.make("walker", 10.5f, 20.5f);
    if (!valid) {
        u.set_motion_type("RULEUMT_Land");
    }
    u.set_immobile(held);
    const osc::sim::Quaternion facing = u.orientation();
    u.set_attack_facing({1.0f, 0.0f, 0.0f});
    w.sim.tick();
    CHECK(u.turned_in_place() == valid);
    CHECK((u.motion_horz() != Unit::MotionHorz::Stopped) == valid);
    CHECK((u.orientation().y != facing.y) == (valid && !held));
    CHECK(u.health() == Catch::Approx(valid ? 100.0f : 99.0f));
}

TEST_CASE("A unit set down starts from rest, picked up on the move or standing",
          "[moho_pathing][transport]") {
    const bool moving = GENERATE(true, false);
    INFO("picked up " << (moving ? "moving" : "at rest"));
    World w(true);
    Unit& carrier = *w.make("bigtank", 40.5f, 40.5f);
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    carrier.set_transport_capacity(1);
    if (moving) {
        World::move(tank, 60.5f, 20.5f);
    }
    for (int t = 0; t < 10; ++t) {
        w.sim.tick();
    }
    REQUIRE((tank.motion_velocity().x > 0.1f) == moving);
    tank.clear_commands();
    tank.attach_to_transport(&carrier, w.sim.entity_registry(), w.state.raw());
    REQUIRE(tank.transport_id());
    w.sim.tick();
    for (int t = 0; t < 30; ++t) {
        w.sim.tick();
        CAPTURE(t);
        CHECK(tank.motion_velocity().x == 0.0f);
        CHECK(tank.motion_pos().x == tank.position().x);
        CHECK(tank.motion_pos().z == tank.position().z);
    }
    w.sim.transport_detach_unit(carrier, tank, w.sim.terrain());
    REQUIRE_FALSE(tank.transport_id());
    carrier.set_position({100.5f, carrier.position().y, 100.5f}); // off it, so they don't push
    carrier.place_now();
    const osc::sim::Vector3 at = tank.pending_position();
    for (int t = 0; t < 10; ++t) {
        w.sim.tick();
        CAPTURE(t);
        CHECK(tank.position().x == at.x);
        CHECK(tank.position().z == at.z);
    }
}

namespace {

osc::sim::UnitCommand order(osc::sim::CommandType type, f32 x, f32 z) {
    osc::sim::UnitCommand cmd;
    cmd.type = type;
    cmd.target_pos = {x, 10.0f, z};
    return cmd;
}

/// A tank or a carrier driving east, or standing, and then given a move it doesn't begin and
/// `next` in the same tick: the move, not begun, ends without a stop.
void give(World& w, Unit& u, bool moving, const osc::sim::UnitCommand& next) {
    if (moving) {
        World::move(u, 110.5f, u.position().z);
    }
    for (int t = 0; t < 15; ++t) {
        w.sim.tick();
    }
    REQUIRE((u.motion_velocity().x > 0.3f) == moving);
    if (moving) {
        World::move(u, 110.5f, u.position().z + 20.0f);
    }
    u.push_command(next, true);
}

/// From 4 a second at a MaxBrake of 4, a stop takes less than this.
constexpr f32 kBrakingRoom = 2.0f;

} // namespace

TEST_CASE("A unit told to teleport stands through its charge, moving before it or not",
          "[moho_pathing][orders]") {
    const bool moving = GENERATE(true, false);
    INFO((moving ? "moving" : "standing"));
    World w(true);
    REQUIRE(
        w.state.do_string("charges = 0 Plain.OnTeleportUnit = function() charges = charges + 1 end")
            .ok());
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    give(w, tank, moving, order(osc::sim::CommandType::Teleport, 100.5f, 100.5f));
    const osc::sim::Vector3 at = tank.position();
    for (int t = 0; t < 15; ++t) {
        w.sim.tick();
    }
    CHECK(tank.position().x < at.x + kBrakingRoom);
    CHECK((tank.position().x > at.x) == moving);
    CHECK_FALSE(tank.moved_last_tick());
    REQUIRE(tank.command_queue().size() == 1);
    CHECK(tank.command_queue().front().type == osc::sim::CommandType::Teleport);
    REQUIRE(w.state.do_string("return charges").ok());
    CHECK(lua_tonumber(w.state.raw(), -1) == 1);
}

TEST_CASE("A transport with cargo stops for its unload order, an empty one doesn't",
          "[moho_pathing][orders][transport]") {
    const auto [moving, laden] =
        GENERATE(table<bool, bool>({{true, true}, {true, false}, {false, true}}));
    INFO((moving ? "moving, " : "standing, ") << (laden ? "laden" : "empty"));
    World w(true);
    Unit& carrier = *w.make("bigtank", 20.5f, 20.5f);
    Unit& other = *w.make("bigtank", 20.5f, 90.5f);
    Unit& aboard = *w.make("tank", 20.5f, 60.5f);
    Unit& elsewhere = *w.make("tank", 40.5f, 90.5f);
    carrier.set_transport_capacity(1);
    other.set_transport_capacity(1);
    elsewhere.attach_to_transport(&other, w.sim.entity_registry(), w.state.raw());
    if (laden) {
        aboard.attach_to_transport(&carrier, w.sim.entity_registry(), w.state.raw());
    }
    // Cargo another transport holds: the order has nothing to set down here, and ends.
    osc::sim::UnitCommand unload = order(osc::sim::CommandType::TransportUnload, 20.5f, 100.5f);
    unload.unload_ids = {elsewhere.entity_id()};
    give(w, carrier, moving, unload);
    const osc::sim::Vector3 at = carrier.position();
    for (int t = 0; t < 15; ++t) {
        w.sim.tick();
    }
    CHECK(carrier.command_queue().empty());
    CHECK((carrier.position().x > at.x) == moving);
    CHECK((carrier.position().x > at.x + kBrakingRoom) == (moving && !laden));
    CHECK(static_cast<bool>(aboard.transport_id()) == laden);
}

TEST_CASE("A transport given an unload order on the move still goes to its point and unloads",
          "[moho_pathing][orders][transport]") {
    World w(true);
    Unit& carrier = *w.make("bigtank", 20.5f, 20.5f);
    Unit& tank = *w.make("tank", 20.5f, 60.5f);
    carrier.set_transport_capacity(1);
    tank.attach_to_transport(&carrier, w.sim.entity_registry(), w.state.raw());
    give(w, carrier, true, order(osc::sim::CommandType::TransportUnload, 24.5f, 60.5f));
    tick_until([&] { w.sim.tick(); }, "the cargo is set down", 300,
               [&] { return !tank.transport_id(); });
    CHECK(std::abs(tank.position().z - 60.5f) < 8.0f);
}

TEST_CASE("A ferry order that ends for want of a beacon stops its transport",
          "[moho_pathing][orders][transport]") {
    const bool moving = GENERATE(true, false);
    INFO((moving ? "moving" : "standing"));
    World w(true);
    Unit& carrier = *w.make("bigtank", 20.5f, 20.5f); // its blueprint names no beacon
    carrier.set_transport_capacity(1);
    give(w, carrier, moving, order(osc::sim::CommandType::Ferry, 20.5f, 100.5f));
    const osc::sim::Vector3 at = carrier.position();
    for (int t = 0; t < 15; ++t) {
        w.sim.tick();
    }
    CHECK(carrier.command_queue().empty());
    CHECK(carrier.position().x < at.x + kBrakingRoom);
    CHECK((carrier.position().x > at.x) == moving);
    CHECK_FALSE(carrier.moved_last_tick());
}

namespace {

/// Whether a tick's coasting takes `u`, put at (x, z) with a velocity of (dx, dz) a tick, off its
/// place.
bool steps(World& w, Unit& u, f32 x, f32 z, f32 dx, f32 dz) {
    u.set_position({x, u.position().y, z});
    u.place_now();
    u.set_motion_velocity({dx, 0.0f, dz});
    w.sim.tick();
    return u.position().x != x || u.position().z != z;
}

void add_two_cell_tank(World& w) {
    w.store.add_footprint_class(land_class(2, "Vehicle2x2"));
    w.add_blueprint("tank2", "{BlueprintId = 'tank2', Categories = {'LAND', 'MOBILE'},"
                             " Defense = {MaxHealth = 100}, Footprint = {SizeX = 2, SizeZ = 2},"
                             " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 4,"
                             "  MaxAcceleration = 4, MaxBrake = 4, TurnRate = 180,"
                             "  TurnRadius = 0}}");
}

} // namespace

TEST_CASE("No step takes a unit into the map's last row or column, one cell wide or two",
          "[moho_pathing][fit]") {
    World w(true);
    add_two_cell_tank(w);
    Unit& one = *w.make("tank", 60.5f, 20.5f);
    Unit& two = *w.make("tank2", 60.0f, 40.0f);
    // Its corners reach the last cell, 127, once its first cell is 127, or 126 for a two-cell one.
    CHECK(steps(w, one, 126.5f, 60.5f, 0.3f, 0.0f));
    CHECK_FALSE(steps(w, one, 126.9f, 60.5f, 0.3f, 0.0f));
    CHECK(steps(w, one, 60.5f, 126.5f, 0.0f, 0.3f));
    CHECK_FALSE(steps(w, one, 60.5f, 126.9f, 0.0f, 0.3f));
    CHECK(steps(w, two, 126.0f, 60.0f, 0.3f, 0.0f));
    CHECK_FALSE(steps(w, two, 126.4f, 60.0f, 0.3f, 0.0f));
    CHECK(steps(w, two, 90.0f, 126.0f, 0.0f, 0.3f));
    CHECK_FALSE(steps(w, two, 90.0f, 126.4f, 0.0f, 0.3f));
    // SFootprint::FitsAt still asks a single cell's own ground alone.
    CHECK(w.sim.footprint_fits_at(one.footprint(), 127.5f, 60.5f) != 0);
    CHECK(w.sim.footprint_fits_at(one.footprint(), 60.5f, 127.5f) != 0);
    CHECK(w.sim.footprint_fits_at(two.footprint(), 127.0f, 60.0f) == 0);
}

TEST_CASE("A step beside blocking ground is refused where a corner of the unit's cells touches it",
          "[moho_pathing][fit]") {
    World w(true);
    add_two_cell_tank(w);
    std::vector<u8> types(static_cast<size_t>(kMap) * kMap, 1);
    types[static_cast<size_t>(60) * kMap + 60] = 7;
    std::array<bool, 256> blocking{};
    blocking[7] = true;
    auto terrain = flat_terrain();
    terrain->set_terrain_types(std::move(types));
    terrain->set_blocking_types(blocking);
    w.sim.set_terrain(std::move(terrain));
    w.sim.build_pathfinding_grid();
    Unit& one = *w.make("tank", 20.5f, 20.5f);
    Unit& two = *w.make("tank2", 20.0f, 40.0f);
    const osc::blueprints::Footprint& cell = one.footprint();
    CHECK_FALSE(steps(w, one, 58.9f, 60.5f, 0.3f, 0.0f));
    CHECK_FALSE(steps(w, one, 60.5f, 58.9f, 0.0f, 0.3f));
    CHECK_FALSE(steps(w, one, 58.9f, 59.5f, 0.3f, 0.0f));
    CHECK(steps(w, one, 57.9f, 60.5f, 0.3f, 0.0f));
    CHECK(steps(w, one, 58.9f, 61.5f, 0.3f, 0.0f));
    CHECK_FALSE(steps(w, two, 58.4f, 60.0f, 0.3f, 0.0f));
    CHECK(steps(w, two, 57.4f, 60.0f, 0.3f, 0.0f));
    CHECK(w.sim.footprint_fits_at(cell, 59.5f, 60.5f) != 0);
    CHECK(w.sim.footprint_fits_at(cell, 60.5f, 60.5f) == 0);
}

TEST_CASE("A step out of the playable area is refused but for an army that ignores it",
          "[moho_pathing][fit][playable]") {
    const bool whole_map = GENERATE(true, false);
    INFO((whole_map ? "whole map" : "playable area"));
    World w(true);
    w.sim.set_playable_rect(8.0f, 8.0f, 64.0f, 64.0f);
    w.sim.get_army(0)->set_use_whole_map(whole_map);
    Unit& tank = *w.make("tank", 30.5f, 30.5f);
    CHECK(steps(w, tank, 63.7f, 30.5f, 0.3f, 0.0f));
    CHECK(steps(w, tank, 63.9f, 30.5f, 0.3f, 0.0f) == whole_map);
    CHECK(steps(w, tank, 30.5f, 63.9f, 0.0f, 0.3f) == whole_map);
    CHECK(steps(w, tank, 8.1f, 30.5f, -0.3f, 0.0f) == whole_map);
    CHECK(steps(w, tank, 30.5f, 8.1f, 0.0f, -0.3f) == whole_map);
    CHECK(steps(w, tank, 70.5f, 30.5f, 0.3f, 0.0f));
}

TEST_CASE("Water a structure holds stops a surfaced sub, not a submerged one",
          "[moho_pathing][fit]") {
    const auto [layer, held, goes] = GENERATE(table<const char*, bool, bool>(
        {{"Water", true, false}, {"Water", false, true}, {"Sub", true, true}}));
    INFO(layer << (held ? ", a held cell" : ", a free one"));
    World w(true);
    osc::map::Heightmap hm(kMap, kMap, 1.0f / 128.0f,
                           std::vector<osc::u16>(static_cast<size_t>(kMap + 1) * (kMap + 1), 1280));
    w.sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 20.0f, true));
    NamedFootprint dives = land_class(1, "Sub1x1");
    dives.caps = oc::kWater | oc::kSub;
    dives.min_water_depth = 1.5f;
    dives.max_slope = 0.0f;
    w.store.add_footprint_class(dives);
    w.sim.build_pathfinding_grid();
    w.add_blueprint("sub", "{BlueprintId = 'sub', Categories = {'NAVAL', 'MOBILE'},"
                           " Defense = {MaxHealth = 100}, Footprint = {SizeX = 1, SizeZ = 1},"
                           " Physics = {MotionType = 'RULEUMT_SurfacingSub', MaxSpeed = 4,"
                           "  MaxAcceleration = 4, MaxBrake = 4, TurnRate = 180,"
                           "  TurnRadius = 0}}");
    Unit& sub = *w.make("sub", 20.5f, 60.5f);
    REQUIRE(sub.footprint().caps == (oc::kWater | oc::kSub));
    sub.set_layer(layer);
    if (held) {
        w.sim.occupy_cells(oc::kWater, {31, 59, 33, 62}, true);
    }
    CHECK(steps(w, sub, 30.9f, 60.5f, 0.3f, 0.0f) == goes);
    CHECK(sub.layer() == layer);
}

TEST_CASE("A tank driving at the playable area's edge stops inside it",
          "[moho_pathing][fit][playable]") {
    const bool whole_map = GENERATE(true, false);
    INFO((whole_map ? "whole map" : "playable area"));
    World w(true);
    Unit& tank = *w.make("tank", 50.5f, 30.5f);
    World::move(tank, 90.5f, 30.5f);
    for (int t = 0; t < 10; ++t) {
        w.sim.tick();
    }
    // The area shrinks under the drive, whose spline runs out of it.
    w.sim.set_playable_rect(0.0f, 0.0f, 56.0f, 64.0f);
    w.sim.get_army(0)->set_use_whole_map(whole_map);
    REQUIRE(tank.position().x < 56.0f);
    f32 furthest = 0.0f;
    for (int t = 0; t < 40; ++t) {
        w.sim.tick();
        furthest = std::max(furthest, tank.position().x);
    }
    CHECK((furthest > 56.0f) == whole_map);
}

TEST_CASE("A tank braking after its orders are cleared stops inside the playable area's edge",
          "[moho_pathing][fit][playable]") {
    const bool whole_map = GENERATE(true, false);
    INFO((whole_map ? "whole map" : "playable area"));
    World w(true);
    Unit& tank = *w.make("tank", 20.5f, 30.5f);
    World::move(tank, 90.5f, 30.5f);
    const f32 edge = 40.0f;
    tick_until([&] { w.sim.tick(); }, "the tank comes up to the edge", 100,
               [&] { return tank.position().x > edge - 0.45f; });
    REQUIRE(tank.position().x < edge);
    w.sim.set_playable_rect(0.0f, 0.0f, edge, 64.0f);
    w.sim.get_army(0)->set_use_whole_map(whole_map);
    tank.clear_commands();
    f32 furthest = 0.0f;
    for (int t = 0; t < 20; ++t) {
        w.sim.tick();
        furthest = std::max(furthest, tank.position().x);
    }
    CHECK((furthest > edge) == whole_map);
}

TEST_CASE("Tanks refused at the playable area's edge step the same with the worker pool and "
          "without it, as a script lifts it and sets it",
          "[moho_pathing][fit][parallel]") {
    same_with_and_without_the_pool(60, [](World& w) {
        REQUIRE(w.state
                    .do_string("Plain.OnMotionHorzEventChange = function(self, new, old)"
                               " lifted = not lifted"
                               " SetIgnorePlayableRect('ARMY_1', lifted) end")
                    .ok());
        for (int i = 0; i < 80; ++i) {
            const f32 z = 10.5f + static_cast<f32>(i);
            World::move(*w.make("tank", 50.5f - static_cast<f32>(i % 7), z), 90.5f, z);
        }
        for (int t = 0; t < 5; ++t) {
            w.sim.tick();
        }
        w.sim.set_playable_rect(0.0f, 0.0f, 56.0f, 128.0f);
    });
}

namespace {

void block_cells(World& w, const std::function<bool(u32, u32)>& blocked) {
    std::vector<u8> types(static_cast<size_t>(kMap) * kMap, 1);
    for (u32 z = 0; z < kMap; ++z) {
        for (u32 x = 0; x < kMap; ++x) {
            if (blocked(x, z)) {
                types[static_cast<size_t>(z) * kMap + x] = 7;
            }
        }
    }
    std::array<bool, 256> blocking{};
    blocking[7] = true;
    auto terrain = flat_terrain();
    terrain->set_terrain_types(std::move(types));
    terrain->set_blocking_types(blocking);
    w.sim.set_terrain(std::move(terrain));
    w.sim.build_pathfinding_grid();
}

} // namespace

TEST_CASE("A one-cell tank goes round the end of a wall of blocking ground",
          "[moho_pathing][fit][path]") {
    World w(true);
    block_cells(w, [](u32 x, u32 z) { return x == 60 && z < 100; });
    Unit& tank = *w.make("tank", 40.5f, 50.5f);
    World::move(tank, 80.5f, 50.5f);
    int ticks = 0;
    w.run(tank, "the tank's move ends", 600, ticks);
    CHECK(tank.position().x == Catch::Approx(80.5f).margin(1.0f));
    CHECK(tank.position().z == Catch::Approx(50.5f).margin(1.0f));
}

TEST_CASE("A one-cell tank passes a gap in a wall of blocking ground two cells wide, not one",
          "[moho_pathing][fit][path]") {
    const u32 gap = GENERATE(1u, 2u);
    INFO("a gap " << gap << " wide");
    World w(true);
    block_cells(w, [gap](u32 x, u32 z) { return x == 60 && (z < 50 || z >= 50 + gap); });
    Unit& tank = *w.make("tank", 40.5f, 50.5f);
    World::move(tank, 80.5f, 50.5f);
    f32 furthest = 0.0f;
    for (int t = 0; t < 400 && !tank.command_queue().empty(); ++t) {
        w.sim.tick();
        furthest = std::max(furthest, tank.position().x);
    }
    CHECK((furthest > 61.0f) == (gap == 2));
}

TEST_CASE("With Moho pathing a waypoint is handed again when the ground under its target changes "
          "height, and the steering takes it at the new height",
          "[moho_pathing][parallel]") {
    const bool under_targets = GENERATE(false, true);
    const bool with_pool = GENERATE(false, true);
    CAPTURE(under_targets, with_pool);
    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;
    osc::WorkerPool::instance().set_enabled(with_pool);
    World w(true);
    w.sim.build_spatial_grid();
    std::vector<Unit*> tanks;
    for (int i = 0; i < 20; ++i) {
        const f32 x = 20.5f + static_cast<f32>(i) * 4.0f;
        tanks.push_back(w.make("tank", x, 20.5f));
        World::move(*tanks.back(), x, 40.5f);
    }
    const auto steering = [&] {
        return std::all_of(tanks.begin(), tanks.end(), [](const Unit* u) {
            const osc::sim::Vector3* wp = u->navigator().waypoint();
            return wp && wp->z == 40.5f;
        });
    };
    tick_until([&] { w.sim.tick(); }, "every tank steers for its goal", 60, steering);
    REQUIRE(w.sim.flatten_map_rect(18, under_targets ? 39 : 100, 82, 4, 10.25f));
    w.sim.tick();
    for (const Unit* u : tanks) {
        const osc::sim::Vector3* wp = u->navigator().waypoint();
        REQUIRE(wp);
        const f32 ground = w.sim.terrain()->get_terrain_height(wp->x, wp->z);
        CHECK(ground == (under_targets ? 10.25f : 10.0f));
        CHECK(wp->y == ground);
        REQUIRE(u->navigator().steer_destination());
        CHECK(u->navigator().steer_destination()->y == ground);
    }
}

TEST_CASE("A unit whose teleport is called off stands on the ground again",
          "[moho_pathing][orders]") {
    const bool teleported = GENERATE(true, false);
    INFO((teleported ? "teleport called off" : "no teleport"));
    World w(true);
    REQUIRE(w.state.do_string("Plain.OnTeleportUnit = function() end").ok());
    Unit& tank = *w.make("tank", 20.5f, 20.5f);
    for (int t = 0; t < 3; ++t) {
        w.sim.tick();
    }
    const f32 ground = tank.position().y;
    if (teleported) {
        tank.push_command(order(osc::sim::CommandType::Teleport, 100.5f, 100.5f), true);
        w.sim.tick();
        REQUIRE(tank.teleporting());
    }
    tank.set_position({20.5f, ground + 1.0f, 20.5f});
    tank.clear_commands();
    for (int t = 0; t < 3; ++t) {
        w.sim.tick();
    }
    CHECK_FALSE(tank.teleporting());
    CHECK((tank.position().y == ground) == teleported);
}
