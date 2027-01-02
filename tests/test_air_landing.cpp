// Idle aircraft landing (roadmap item 6): Moho's CUnitMotion landing phase.
// AutoLandTime after its orders run out, near its place, an aircraft finds a
// place (Unit::PrepareMove), reserves it, comes down and lands; an order
// takes it back up.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/bone_data.hpp"
#include "sim/occupancy.hpp"
#include "sim/saved_game.hpp"
#include "sim/script_class.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using osc::f32;
using osc::i32;
using osc::u32;
using osc::sim::Unit;
using osc::test::tick_until;
namespace oc = osc::blueprints::occupancy;

namespace {

std::unique_ptr<osc::map::Terrain> flat_terrain(u32 size, f32 water) {
    std::vector<osc::u16> heights(static_cast<size_t>(size + 1) * (size + 1), 1280);
    osc::map::Heightmap hm(size, size, 1.0f / 128.0f, std::move(heights));
    return std::make_unique<osc::map::Terrain>(std::move(hm), water, water > 0.0f);
}

/// A sim on a flat map with a 2x2 aircraft that lands a second after its
/// orders run out ('plane', winged 'fighter'), and one that never does
/// ('drone', winged 'flier').
struct World {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    explicit World(u32 size = 128, f32 water = 0.0f) {
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 3;
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        sim.set_terrain(flat_terrain(size, water));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_game_setup(game);
        lua_State* L = state.raw();
        for (const char* bp : {
                 "{BlueprintId = 'plane', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeZ = 2,"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Air = {CanFly = true, MaxAirspeed = 10, AutoLandTime = 1, StartTurnDistance = "
                 "5},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 10, Elevation = 10}}",
                 "{BlueprintId = 'giant', Categories = {'AIR', 'MOBILE', 'EXPERIMENTAL'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeZ = 2,"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Air = {CanFly = true, MaxAirspeed = 10, AutoLandTime = 1, StartTurnDistance = "
                 "5},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 10, Elevation = 10}}",
                 "{BlueprintId = 'drone', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeZ = 2,"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Air = {CanFly = true, MaxAirspeed = 10, AutoLandTime = 0},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 10, Elevation = 10}}",
                 "{BlueprintId = 'ferry', Categories = {'AIR', 'MOBILE', 'TRANSPORTATION'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeZ = 2,"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Air = {CanFly = true, MaxAirspeed = 10, AutoLandTime = 1, StartTurnDistance = 5,"
                 " TransportHoverHeight = 3}, AI = {BeaconName = 'beacon'},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 10, Elevation = 10}}",
                 "{BlueprintId = 'beacon', Categories = {'FERRYBEACON', 'STRUCTURE'},"
                 " Defense = {MaxHealth = 100}, Footprint = {SizeX = 1, SizeZ = 1},"
                 " Physics = {MotionType = 'RULEUMT_None'}}",
                 "{BlueprintId = 'pod', Categories = {'AIR', 'MOBILE', 'CANLANDONWATER'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeZ = 2,"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Air = {CanFly = true, MaxAirspeed = 10, AutoLandTime = 1, StartTurnDistance = "
                 "5},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 10, Elevation = 10}}",
                 "{BlueprintId = 'fighter', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeZ = 2,"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Air = {CanFly = true, Winged = true, MaxAirspeed = 15, KMove = 1,"
                 " KMoveDamping = 1, StartTurnDistance = 5, TurnSpeed = 1.5, AutoLandTime = 1},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 15, Elevation = 18}}",
                 "{BlueprintId = 'flier', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeZ = 2,"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Air = {CanFly = true, Winged = true, MaxAirspeed = 15, KMove = 1,"
                 " KMoveDamping = 1, StartTurnDistance = 5, TurnSpeed = 1.5, AutoLandTime = 0},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 15, Elevation = 18}}",
                 "{BlueprintId = 'tank', Categories = {'LAND', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1, SizeZ = 1,"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 1}}",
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
        for (const char* id :
             {"plane", "giant", "drone", "ferry", "beacon", "pod", "fighter", "flier", "tank"}) {
            lua_pushstring(L, id);
            lua_getglobal(L, "Plain");
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0);
    }

    Unit* make(const char* bp, f32 x, f32 z, int army = 1) {
        REQUIRE(state
                    .do_string("made = CreateUnit('" + std::string(bp) + "', " +
                               std::to_string(army) + ", " + std::to_string(x) + ", 10, " +
                               std::to_string(z) + ")")
                    .ok());
        Unit* found = nullptr;
        sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
            auto& u = static_cast<Unit&>(e);
            if (u.blueprint_id() == bp && u.position().x == x && u.position().z == z) found = &u;
        });
        REQUIRE(found);
        lua_settop(state.raw(), 0);
        return found;
    }

    Unit* build(const char* bp, f32 x, f32 z) {
        lua_State* L = state.raw();
        lua_pushstring(L, "__osc_create_building_unit");
        lua_rawget(L, LUA_REGISTRYINDEX);
        lua_pushstring(L, bp);
        lua_pushnumber(L, 1);
        lua_pushnumber(L, x);
        lua_pushnil(L);
        lua_pushnumber(L, z);
        REQUIRE(lua_pcall(L, 5, 2, 0) == 0);
        auto* u = static_cast<Unit*>(sim.entity_registry().find(osc::sim::to_entity_key(L, -2)));
        lua_settop(L, 0);
        REQUIRE(u);
        return u;
    }

    static void move(Unit& u, f32 x, f32 z, bool clear = true) {
        osc::sim::UnitCommand cmd;
        cmd.type = osc::sim::CommandType::Move;
        cmd.target_pos = {x, 20.0f, z};
        u.push_command(cmd, clear);
    }
};

} // namespace

TEST_CASE("An idle aircraft lands a second after its orders run out: it reserves its place, "
          "comes down onto it, and is on the land, still",
          "[air_landing]") {
    World w;
    Unit& plane = *w.make("plane", 30.0f, 30.0f);
    REQUIRE(plane.is_air_unit());
    World::move(plane, 60.0f, 60.0f);
    tick_until([&] { w.sim.tick(); }, "the plane finishes its move", 400,
               [&] { return plane.command_queue().empty(); });
    CHECK(plane.is_air_unit());
    // Within the second, still up.
    for (int i = 0; i < 5; ++i) w.sim.tick();
    CHECK(plane.is_air_unit());
    CHECK_FALSE(plane.idle_landing().descending);
    bool reserved_seen = false;
    bool moving_down_seen = false;
    tick_until([&] { w.sim.tick(); }, "the plane lands", 300,
               [&] {
                   if (plane.idle_landing().descending) {
                       const auto& r = plane.idle_landing().reserved;
                       reserved_seen = reserved_seen || w.sim.occupancy().reserved_any(r);
                   }
                   moving_down_seen = moving_down_seen || plane.has_unit_state("MovingDown");
                   return !plane.is_air_unit();
               });
    CHECK(reserved_seen);
    CHECK(moving_down_seen);
    CHECK(plane.layer() == "Land");
    CHECK(plane.vert_event() == "Bottom");
    CHECK_FALSE(plane.has_unit_state("MovingDown"));
    CHECK(plane.current_altitude() == 0.0f);
    CHECK(std::abs(plane.position().x - 60.0f) < 6.0f);
    CHECK(std::abs(plane.position().z - 60.0f) < 6.0f);
    // Its place is free again once it is down.
    const auto at =
        osc::sim::footprint_rect(plane.footprint(), plane.position().x, plane.position().z);
    CHECK_FALSE(w.sim.occupancy().reserved_any(at));
}

TEST_CASE("An idle aircraft's place to land is no place another unit stands on", "[air_landing]") {
    const bool stands = GENERATE(false, true);
    CAPTURE(stands);
    World w;
    Unit& plane = *w.make("plane", 30.0f, 30.0f);
    if (stands) {
        Unit* tank = w.make("tank", 30.5f, 30.5f);
        tank->set_collision_shape(
            {osc::sim::CollisionShapeType::BOX, 0.0f, 0.5f, 0.0f, 0.5f, 0.5f, 0.5f});
    }
    tick_until([&] { w.sim.tick(); }, "the plane comes down", 300,
               [&] { return plane.idle_landing().descending; });
    const osc::sim::OccupancyRect& at = plane.idle_landing().reserved;
    const bool on_tank = at.x0 <= 31 && at.x1 >= 30 && at.z0 <= 31 && at.z1 >= 30;
    CHECK(on_tank == !stands);
}

TEST_CASE("Two aircraft idle at one spot land apart: the second keeps off the first's place",
          "[air_landing]") {
    World w;
    Unit& a = *w.make("plane", 59.0f, 59.0f);
    Unit& b = *w.make("plane", 61.0f, 61.0f);
    const auto both_down = [&] { return !a.is_air_unit() && !b.is_air_unit(); };
    tick_until([&] { w.sim.tick(); }, "both planes land", 400, both_down);
    const f32 dx = a.position().x - b.position().x;
    const f32 dz = a.position().z - b.position().z;
    CHECK(std::sqrt(dx * dx + dz * dz) >= 2.0f); // their 2x2 places apart
}

TEST_CASE("Aircraft sent to one point all finish the move there and land", "[air_landing]") {
    World w;
    std::vector<Unit*> planes;
    for (int i = 0; i < 5; ++i) {
        planes.push_back(w.make("plane", 30.0f + 3.0f * static_cast<f32>(i), 30.0f));
        World::move(*planes.back(), 64.0f, 64.0f);
    }
    std::vector<int> finished(planes.size(), -1);
    int tick = 0;
    const int t = tick_until(
        [&] { w.sim.tick(); }, "all the planes land", 800,
        [&] {
            for (size_t i = 0; i < planes.size(); ++i) {
                if (finished[i] < 0 && planes[i]->command_queue().empty()) {
                    finished[i] = tick;
                }
            }
            ++tick;
            return std::all_of(planes.begin(), planes.end(),
                               [](const Unit* p) { return !p->is_air_unit(); });
        });
    INFO("ticks " << t);
    for (size_t i = 0; i < planes.size(); ++i) {
        INFO("plane " << i << " finished its move at tick " << finished[i]);
        CHECK(finished[i] >= 0);
    }
}

TEST_CASE("With nowhere to land an aircraft stays up, CannotFindPlaceToLand; one that never "
          "lands idles in the air",
          "[air_landing]") {
    World w(64);
    osc::sim::GroundOccupant everything;
    everything.caps = oc::kLand;
    everything.rects = {{0, 0, 64, 64}};
    w.sim.occupy_ground(osc::sim::EntityId::of(9999, 1), everything);
    Unit& plane = *w.make("plane", 32.0f, 32.0f);
    tick_until([&] { w.sim.tick(); }, "the plane finds no place to land", 80,
               [&] { return plane.has_unit_state("CannotFindPlaceToLand"); });
    CHECK(plane.is_air_unit());

    World w2;
    Unit& drone = *w2.make("drone", 32.0f, 32.0f);
    const Unit& lander = *w2.make("plane", 96.0f, 96.0f);
    for (int i = 0; i < 100; ++i) w2.sim.tick();
    CHECK(drone.is_air_unit());
    CHECK_FALSE(drone.idle_landing().descending);
    CHECK((lander.idle_landing().descending || !lander.is_air_unit()));
}

namespace {

struct Flight {
    f32 slowest = 1e9f;
    f32 farthest = 0.0f;
    int landing_tries = 0;
};

Flight watch(World& w, const Unit& u, const osc::sim::Vector3& from, int after, int ticks) {
    for (int t = 0; t < after; ++t) {
        w.sim.tick();
    }
    Flight seen;
    for (int t = 0; t < ticks; ++t) {
        const osc::sim::Vector3 was = u.position();
        const bool failed = u.has_unit_state("CannotFindPlaceToLand");
        w.sim.tick();
        if (!failed && u.has_unit_state("CannotFindPlaceToLand")) {
            ++seen.landing_tries;
        }
        const osc::sim::Vector3 at = u.position();
        seen.slowest = std::min(seen.slowest, std::hypot(at.x - was.x, at.z - was.z) * 10.0f);
        seen.farthest = std::max(seen.farthest, std::hypot(at.x - from.x, at.z - from.z));
    }
    return seen;
}

} // namespace

TEST_CASE("An idle aircraft that can't land, or is told to speed through, flies on round its "
          "place at speed; one that isn't comes to rest",
          "[air_landing]") {
    const osc::sim::Vector3 place{64.0f, 0.0f, 64.0f};
    SECTION("CannotFindPlaceToLand") {
        World w(128, 20.0f);
        Unit& fighter = *w.make("fighter", 30.0f, 64.0f);
        World::move(fighter, place.x, place.z);
        tick_until([&] { w.sim.tick(); }, "the fighter finds no place to land", 400,
                   [&] { return fighter.has_unit_state("CannotFindPlaceToLand"); });
        REQUIRE(fighter.command_queue().empty());
        const Flight seen = watch(w, fighter, place, 20, 300);
        CHECK(seen.slowest > 2.0f);
        CHECK(seen.farthest < 30.0f);
        CHECK(seen.landing_tries >= 2);
    }
    SECTION("ForceSpeedThrough") {
        World w;
        Unit& flier = *w.make("flier", 30.0f, 64.0f);
        World::move(flier, place.x, place.z);
        tick_until([&] { w.sim.tick(); }, "the flier finishes its move", 400,
                   [&] { return flier.command_queue().empty(); });
        flier.set_unit_state("ForceSpeedThrough", true);
        flier.navigator().set_speed_through_goal(true);
        const Flight seen = watch(w, flier, place, 20, 300);
        CHECK(seen.slowest > 2.0f);
        CHECK(seen.farthest < 30.0f);
    }
    SECTION("neither") {
        World w;
        Unit& flier = *w.make("flier", 30.0f, 64.0f);
        World::move(flier, place.x, place.z);
        tick_until([&] { w.sim.tick(); }, "the flier finishes its move", 400,
                   [&] { return flier.command_queue().empty(); });
        CHECK_FALSE(flier.navigator().speed_through_goal());
        CHECK(watch(w, flier, place, 100, 100).slowest < 0.1f);
    }
}

TEST_CASE("A winged aircraft guarding a unit that stands still flies round it, never hanging "
          "over it",
          "[air_landing]") {
    World w;
    const Unit& tank = *w.make("tank", 64.0f, 64.0f);
    Unit& fighter = *w.make("fighter", 30.0f, 64.0f);
    osc::sim::UnitCommand guard;
    guard.type = osc::sim::CommandType::Guard;
    guard.target_id = tank.entity_id();
    guard.target_pos = tank.position();
    fighter.push_command(guard, true);
    const Flight seen = watch(w, fighter, tank.position(), 200, 300);
    CHECK(seen.slowest > 2.0f);
    CHECK(seen.farthest < 30.0f);
}

TEST_CASE("An aircraft under construction neither lands nor takes off", "[air_landing]") {
    World w;
    Unit& plane = *w.make("plane", 40.0f, 40.0f);
    plane.set_is_being_built(true);
    const Unit& lander = *w.make("plane", 80.0f, 80.0f);
    const osc::sim::Vector3 at = plane.position();
    for (int i = 0; i < 60; ++i) w.sim.tick();
    CHECK(plane.is_air_unit());
    CHECK_FALSE(plane.idle_landing().descending);
    CHECK(plane.position().x == at.x);
    CHECK(plane.position().z == at.z);
    CHECK((lander.idle_landing().descending || !lander.is_air_unit()));
}

TEST_CASE("An EXPERIMENTAL aircraft is built on the ground and takes off once finished; another "
          "is built in the Air",
          "[air_landing]") {
    const bool experimental = GENERATE(false, true);
    World w;
    Unit& u = *w.build(experimental ? "giant" : "plane", 40.0f, 40.0f);
    if (experimental) {
        CHECK(u.layer() == "Land");
        CHECK(u.position().y == 10.0f);
    } else {
        CHECK(u.layer() == "Air");
    }
    const std::string layer = u.layer();
    for (int i = 0; i < 10; ++i) {
        w.sim.tick();
    }
    CHECK(u.layer() == layer);
    u.set_is_being_built(false);
    w.sim.tick();
    CHECK(u.is_air_unit());
}

TEST_CASE("A landed aircraft given an order takes off, climbs to its height and flies it",
          "[air_landing]") {
    World w;
    Unit& plane = *w.make("plane", 40.0f, 40.0f);
    tick_until([&] { w.sim.tick(); }, "the plane lands", 300, [&] { return !plane.is_air_unit(); });
    REQUIRE(plane.layer() == "Land");
    World::move(plane, 90.0f, 40.0f);
    w.sim.tick();
    CHECK(plane.is_air_unit());
    CHECK(plane.has_unit_state("MovingUp"));
    tick_until([&] { w.sim.tick(); }, "the plane climbs to its height", 200,
               [&] { return !plane.has_unit_state("MovingUp"); });
    CHECK(plane.vert_event() == "Top");
    tick_until([&] { w.sim.tick(); }, "the plane finishes its move", 400,
               [&] { return plane.command_queue().empty(); });
    CHECK(plane.position().x > 80.0f);
}

TEST_CASE("A landed aircraft holds its fire at an enemy beside it, and fires once it is up again",
          "[air_landing][weapon]") {
    // Moho's UnitWeapon::CanFire: an aircraft (Air.CanFly) off the Air layer
    // can't fire. Retail's gunships keep Land targets on every layer, so one
    // landed beside an enemy would otherwise shoot from the ground.
    World w;
    w.sim.add_army("ARMY_2", "ARMY_2");
    w.sim.set_fog_of_war("none");
    w.sim.set_victory_condition("sandbox");
    Unit& gunship = *w.make("plane", 40.0f, 40.0f);
    tick_until([&] { w.sim.tick(); }, "the gunship lands", 300,
               [&] { return !gunship.is_air_unit(); });
    REQUIRE(gunship.layer() == "Land");

    lua_State* L = w.state.raw();
    REQUIRE(w.state.do_string("fired = 0 gun = {OnFire = function() fired = fired + 1 end}").ok());
    auto weapon = std::make_unique<osc::sim::Weapon>();
    weapon->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    weapon->max_range = 30.0f;
    weapon->damage = 10.0f;
    weapon->rate_of_fire = 10.0f;
    weapon->target_check_period = 1;
    lua_getglobal(L, "gun");
    weapon->lua_table_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    weapon->script_class = true;
    gunship.add_weapon(std::move(weapon));
    const osc::sim::Weapon& gun = *gunship.weapons().back();
    const auto fired = [&] {
        lua_getglobal(L, "fired");
        const auto n = static_cast<int>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        return n;
    };

    const Unit& tank = *w.make("tank", 50.0f, 40.0f, 2);
    tick_until([&] { w.sim.tick(); }, "the gun takes the tank", 20,
               [&] { return gun.target_entity_id == tank.entity_id(); });
    // Three seconds, at ten shots a second, on the ground.
    for (int t = 0; t < 30; ++t) w.sim.tick();
    CHECK_FALSE(gunship.is_air_unit());
    CHECK(gun.target_entity_id == tank.entity_id());
    CHECK(fired() == 0);

    World::move(gunship, 40.0f, 50.0f);
    tick_until([&] { w.sim.tick(); }, "the gunship takes off", 20,
               [&] { return gunship.is_air_unit(); });
    tick_until([&] { w.sim.tick(); }, "the gun fires, airborne", 20, [&] { return fired() > 0; });
    CHECK(gunship.is_air_unit());
}

TEST_CASE("A game saved while an aircraft comes down loads and goes on as the original, its "
          "place still reserved",
          "[air_landing]") {
    World a;
    Unit& plane = *a.make("plane", 50.0f, 50.0f);
    a.sim.set_recording(true);
    tick_until([&] { a.sim.tick(); }, "the plane comes down", 200,
               [&] { return plane.idle_landing().descending; });
    a.sim.tick();
    const osc::sim::SavedGame save = osc::sim::save_game(a.sim, "landing");
    REQUIRE_FALSE(save.snapshot.empty());
    World b;
    b.make("plane", 50.0f, 50.0f);
    const std::string err = osc::sim::load_snapshot(b.sim, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    CHECK(b.sim.occupancy().reserved_any(plane.idle_landing().reserved));
    int t = 0;
    tick_until(
        [&] {
            a.sim.tick();
            b.sim.tick();
            INFO("tick " << t);
            REQUIRE(b.sim.compute_sync_checksum() == a.sim.compute_sync_checksum());
            ++t;
        },
        "the plane lands", 160, [&] { return plane.layer() == "Land"; });
}

TEST_CASE("A landed aircraft refuels by itself, FuelRechargeRate / FuelUseTime / 100 a tick; "
          "flying burns fuel",
          "[air_landing]") {
    World w;
    Unit& plane = *w.make("plane", 40.0f, 40.0f);
    plane.set_fuel_use_time(100.0f);
    plane.set_fuel_recharge_rate(5.0f);
    plane.set_fuel_ratio(0.2f);
    w.sim.tick();
    CHECK(plane.fuel_ratio() < 0.2f);
    tick_until([&] { w.sim.tick(); }, "the plane lands", 300, [&] { return !plane.is_air_unit(); });
    REQUIRE(plane.vert_event() == "Bottom");
    const f32 down = plane.fuel_ratio();
    for (int i = 0; i < 100; ++i) w.sim.tick();
    CHECK(std::abs(plane.fuel_ratio() - (down + 0.05f)) < 1e-4f);
}

TEST_CASE("An order while an aircraft comes down: it gives up its place, climbs back and flies "
          "the order",
          "[air_landing]") {
    World w;
    Unit& plane = *w.make("plane", 40.0f, 40.0f);
    tick_until([&] { w.sim.tick(); }, "the plane comes down", 200,
               [&] { return plane.idle_landing().descending; });
    w.sim.tick();
    const auto place = plane.idle_landing().reserved;
    REQUIRE(w.sim.occupancy().reserved_any(place));
    const f32 low = plane.current_altitude();
    World::move(plane, 100.0f, 40.0f);
    w.sim.tick();
    CHECK_FALSE(plane.idle_landing().descending);
    CHECK_FALSE(plane.has_unit_state("MovingDown"));
    CHECK_FALSE(w.sim.occupancy().reserved_any(place));
    CHECK(plane.is_air_unit());
    tick_until([&] { w.sim.tick(); }, "the plane finishes its move", 400,
               [&] { return plane.command_queue().empty(); });
    CHECK(plane.position().x > 90.0f);
    CHECK(plane.current_altitude() > low);
}

TEST_CASE("An idle empty transport lands as any aircraft does", "[air_landing][transport]") {
    World w;
    Unit& ferry = *w.make("ferry", 40.0f, 40.0f);
    tick_until([&] { w.sim.tick(); }, "the transport lands", 300,
               [&] { return ferry.vert_event() == "Bottom"; });
    CHECK(ferry.layer() == "Land");
}

TEST_CASE("Over deep water a TRANSPORTATION or CANLANDONWATER aircraft lands on the water; "
          "another finds no place",
          "[air_landing][transport]") {
    World w(64, 20.0f);
    Unit& ferry = *w.make("ferry", 20.0f, 20.0f);
    Unit& pod = *w.make("pod", 44.0f, 44.0f);
    Unit& plane = *w.make("plane", 20.0f, 44.0f);
    tick_until([&] { w.sim.tick(); }, "the transport and the pod come down", 300,
               [&] { return !ferry.is_air_unit() && !pod.is_air_unit(); });
    CHECK(ferry.layer() == "Water");
    CHECK(std::abs(ferry.position().x - 20.0f) < 1.0f);
    CHECK(std::abs(ferry.position().z - 20.0f) < 1.0f);
    CHECK(pod.layer() == "Water");
    CHECK(plane.is_air_unit());
    CHECK(plane.has_unit_state("CannotFindPlaceToLand"));
}

TEST_CASE("An idle transport with cargo comes down to its TransportHoverHeight and hovers there, "
          "refuelling",
          "[air_landing][transport]") {
    World w;
    Unit& ferry = *w.make("ferry", 40.0f, 40.0f);
    Unit& tank = *w.make("tank", 44.0f, 40.0f);
    tank.attach_to_transport(&ferry, w.sim.entity_registry(), w.state.raw());
    REQUIRE(ferry.cargo_ids().size() == 1);
    ferry.set_fuel_use_time(100.0f);
    ferry.set_fuel_recharge_rate(10.0f);
    ferry.set_fuel_ratio(0.5f);
    bool down_seen = false;
    tick_until([&] { w.sim.tick(); }, "the transport hovers", 300,
               [&] {
                   down_seen = down_seen ||
                               (ferry.vert_event() == "Down" && ferry.has_unit_state("MovingDown"));
                   return ferry.vert_event() == "Hover";
               });
    CHECK(down_seen);
    CHECK_FALSE(ferry.has_unit_state("MovingDown"));
    CHECK(ferry.is_air_unit());
    CHECK(std::abs(ferry.current_altitude() - 3.0f) < 1e-4f);
    const f32 low = ferry.fuel_ratio();
    for (int i = 0; i < 10; ++i) w.sim.tick();
    CHECK(ferry.fuel_ratio() > low);
    CHECK(ferry.vert_event() == "Hover");
}

TEST_CASE("A transport given an order out of its hover climbs away: Up, then Top",
          "[air_landing][transport]") {
    World w;
    Unit& ferry = *w.make("ferry", 40.0f, 40.0f);
    Unit& tank = *w.make("tank", 44.0f, 40.0f);
    tank.attach_to_transport(&ferry, w.sim.entity_registry(), w.state.raw());
    tick_until([&] { w.sim.tick(); }, "the transport hovers", 300,
               [&] { return ferry.vert_event() == "Hover"; });
    World::move(ferry, 100.0f, 40.0f);
    bool up_seen = false;
    tick_until([&] { w.sim.tick(); }, "the transport climbs to the top", 300,
               [&] {
                   up_seen =
                       up_seen || (ferry.vert_event() == "Up" && ferry.has_unit_state("MovingUp"));
                   return ferry.vert_event() == "Top";
               });
    CHECK(up_seen);
    CHECK_FALSE(ferry.has_unit_state("MovingUp"));
}

TEST_CASE("A transport unloading comes down to its hover height as to a landing: Down, then Hover",
          "[air_landing][transport]") {
    World w;
    Unit& ferry = *w.make("ferry", 40.0f, 40.0f);
    Unit& tank = *w.make("tank", 44.0f, 40.0f);
    tank.attach_to_transport(&ferry, w.sim.entity_registry(), w.state.raw());
    osc::sim::UnitCommand drop;
    drop.type = osc::sim::CommandType::TransportUnload;
    drop.target_pos = ferry.position();
    ferry.push_command(drop, true);
    bool down_seen = false;
    std::string at_drop;
    tick_until([&] { w.sim.tick(); }, "the transport drops its cargo", 300,
               [&] {
                   down_seen = down_seen || ferry.vert_event() == "Down";
                   if (ferry.cargo_ids().empty()) {
                       return true;
                   }
                   at_drop = ferry.vert_event();
                   return false;
               });
    CHECK(down_seen);
    CHECK(at_drop == "Hover");
}

TEST_CASE("An aircraft flies one step a tick as it passes from one move to the next",
          "[air_landing]") {
    World w;
    Unit& plane = *w.make("drone", 30.0f, 30.0f);
    World::move(plane, 60.0f, 30.0f);
    osc::sim::UnitCommand next;
    next.type = osc::sim::CommandType::Move;
    next.target_pos = {60.0f, 20.0f, 80.0f};
    plane.push_command(next, false);
    f32 longest = 0.0f;
    tick_until(
        [&] {
            const auto before = plane.position();
            w.sim.tick();
            const f32 dx = plane.position().x - before.x;
            const f32 dz = plane.position().z - before.z;
            longest = std::max(longest, std::sqrt(dx * dx + dz * dz));
        },
        "the plane finishes both moves", 400, [&] { return plane.command_queue().empty(); });
    CHECK(plane.position().z > 70.0f);
    CHECK(longest <= 10.0f * 0.1f + 1e-3f);
}

TEST_CASE("An aircraft flies one step when a move hands over to a guard", "[air_landing]") {
    World queued;
    World plain;
    Unit& plane = *queued.make("drone", 30.0f, 30.0f);
    Unit& reference = *plain.make("drone", 30.0f, 30.0f);
    World::move(plane, 60.0f, 30.0f);
    World::move(reference, 60.0f, 30.0f);
    osc::sim::UnitCommand guard;
    guard.type = osc::sim::CommandType::Guard;
    guard.target_pos = {60.0f, 20.0f, 80.0f};
    SECTION("a point") {}
    SECTION("a unit") {
        guard.target_id = queued.make("tank", 60.0f, 80.0f)->entity_id();
    }
    plane.push_command(guard, false);
    // Both queues fly through the first goal; the reference hands over to a
    // plain Move.
    osc::sim::UnitCommand next = guard;
    next.type = osc::sim::CommandType::Move;
    next.target_id = {};
    reference.push_command(next, false);
    bool handed_over = false;
    int tick = 0;
    tick_until(
        [&] {
            const auto before = plane.position();
            queued.sim.tick();
            plain.sim.tick();
            handed_over = plane.command_queue().front().type == osc::sim::CommandType::Guard;
            INFO("tick " << tick);
            if (handed_over) {
                const f32 dx = plane.position().x - before.x;
                const f32 dz = plane.position().z - before.z;
                CHECK(std::sqrt(dx * dx + dz * dz) <= 10.0f * 0.1f + 1e-3f);
            } else {
                CHECK(std::abs(plane.position().x - reference.position().x) <= 1e-5f);
                CHECK(std::abs(plane.position().y - reference.position().y) <= 1e-5f);
                CHECK(std::abs(plane.position().z - reference.position().z) <= 1e-5f);
            }
            ++tick;
        },
        "the move hands over to the guard", 400, [&] { return handed_over; });
}

TEST_CASE("An aircraft whose script slows it as its fuel runs out flies that tick slowed",
          "[air_landing]") {
    World by_script;
    World beforehand;
    World never;
    REQUIRE(by_script.state
                .do_string("Plain.OnRunOutOfFuel = function(self) self:SetSpeedMult(0.25) end")
                .ok());
    std::vector<Unit*> planes;
    for (World* w : {&by_script, &beforehand, &never}) {
        Unit& plane = *w->make("drone", 30.0f, 30.0f);
        World::move(plane, 120.0f, 30.0f);
        for (int i = 0; i < 20; ++i) {
            w->sim.tick();
        }
        plane.set_fuel_use_time(1.0f);
        plane.set_fuel_ratio(0.05f);
        planes.push_back(&plane);
    }
    planes[1]->set_speed_mult(0.25f);
    for (World* w : {&by_script, &beforehand, &never}) {
        w->sim.tick();
    }
    REQUIRE(planes[0]->fuel_ratio() == 0.0f);
    REQUIRE(planes[0]->speed_mult() == 0.25f);
    CHECK(planes[0]->position().x == planes[1]->position().x);
    CHECK(planes[0]->position().y == planes[1]->position().y);
    CHECK(planes[0]->position().z == planes[1]->position().z);
    CHECK(planes[1]->position().x != planes[2]->position().x);
}

TEST_CASE("A transport comes down over its pickup a step a tick, ready for its cargo on the tick "
          "after the step that brings it to its hover height",
          "[air_landing][transport]") {
    World w;
    Unit& ferry = *w.make("ferry", 40.0f, 40.0f);
    Unit& tank = *w.make("tank", 70.0f, 40.0f);
    osc::sim::UnitCommand load;
    load.type = osc::sim::CommandType::TransportLoad;
    load.target_id = ferry.entity_id();
    load.target_pos = ferry.position();
    tank.push_command(load, true);
    int low = -1;
    int ready = -1;
    int descending = 0;
    int t = 0;
    tick_until(
        [&] {
            const auto before = ferry.position();
            w.sim.tick();
            INFO("tick " << t);
            if (ferry.has_unit_state("MovingDown")) {
                ++descending;
                CHECK(ferry.position().x == before.x);
                CHECK(ferry.position().z == before.z);
                CHECK(before.y - ferry.position().y <= 0.5f + 1e-4f);
            }
            if (low < 0 && ferry.current_altitude() == 3.0f) {
                low = t;
            }
            if (ferry.pickup_ready()) {
                ready = t;
            }
            ++t;
        },
        "the transport is ready for its cargo", 400, [&] { return ready >= 0; });
    REQUIRE(low >= 0);
    CHECK(descending > 5);
    CHECK(ready == low + 1);
}

namespace {

bool through(const Unit& u) {
    return u.navigator().speed_through_goal();
}

void take_ground(World& w, i32 size, bool taken) {
    const auto id = osc::sim::EntityId::of(9999, 1);
    if (!taken) {
        w.sim.release_ground(id);
        return;
    }
    osc::sim::GroundOccupant everything;
    everything.caps = oc::kLand;
    everything.rects = {{0, 0, size, size}};
    w.sim.occupy_ground(id, everything);
}

} // namespace

TEST_CASE("An aircraft's speed-through flag holds from tick to tick; an order put in its queue "
          "works it out",
          "[air_landing][speed_through]") {
    const bool idle = GENERATE(false, true);
    CAPTURE(idle);
    World w;
    Unit& u = *w.make("flier", 20.0f, 64.0f);
    if (!idle) {
        World::move(u, 110.0f, 64.0f);
    }
    w.sim.tick();
    CHECK_FALSE(through(u));
    u.navigator().set_speed_through_goal(true);
    for (int t = 0; t < 5; ++t) {
        w.sim.tick();
        INFO("tick " << t);
        CHECK(through(u));
    }
    World::move(u, 100.0f, 64.0f);
    CHECK_FALSE(through(u));
    World::move(u, 100.0f, 90.0f, false);
    CHECK(through(u));
    w.sim.tick();
    CHECK(through(u));
    u.navigator().set_speed_through_goal(false);
    w.sim.tick();
    w.sim.tick();
    CHECK(u.command_queue().size() == 2);
    CHECK_FALSE(through(u));
}

TEST_CASE("An aircraft's aborted move turns its flag off", "[air_landing][speed_through]") {
    const bool aborted = GENERATE(false, true);
    CAPTURE(aborted);
    World w;
    Unit& u = *w.make("flier", 20.0f, 64.0f);
    World::move(u, 100.0f, 64.0f);
    World::move(u, 100.0f, 90.0f, false);
    w.sim.tick();
    REQUIRE(through(u));
    if (aborted) {
        u.abort_move();
    }
    CHECK(through(u) == !aborted);
}

TEST_CASE("An aircraft's flag is worked out as its Move begins: the last of two stops at its point",
          "[air_landing][speed_through]") {
    World w;
    Unit& u = *w.make("flier", 20.0f, 64.0f);
    World::move(u, 60.0f, 64.0f);
    World::move(u, 60.0f, 100.0f, false);
    CHECK(through(u));
    tick_until([&] { w.sim.tick(); }, "the first move ends", 200,
               [&] {
                   if (u.command_queue().size() == 2) {
                       CHECK(through(u));
                   }
                   return u.command_queue().size() == 1;
               });
    CHECK_FALSE(through(u));
}

TEST_CASE("A guarding aircraft gets the flag when its guard sets it a goal to follow, not when "
          "its guard begins",
          "[air_landing][speed_through]") {
    const f32 off = GENERATE(-34.0f, 0.0f, 1.0f);
    CAPTURE(off);
    World w;
    const osc::sim::Vector3 post{64.0f, 20.0f, 64.0f};
    Unit& u = *w.make("flier", post.x + off, post.z);
    osc::sim::UnitCommand guard;
    guard.type = osc::sim::CommandType::Guard;
    guard.target_pos = post;
    u.push_command(guard, true);
    CHECK_FALSE(u.guarding());
    CHECK_FALSE(through(u));
    for (int t = 0; t < 10; ++t) {
        w.sim.tick();
        INFO("tick " << t);
        CHECK(u.guarding());
        CHECK(through(u) == (off < -1.0f));
    }
}

TEST_CASE("A ferry flies through its route's waypoints and stops at its drop",
          "[air_landing][speed_through][transport]") {
    World w;
    Unit& ferry = *w.make("ferry", 20.0f, 64.0f);
    Unit& tank = *w.make("tank", 24.0f, 64.0f);
    tank.attach_to_transport(&ferry, w.sim.entity_registry(), w.state.raw());
    for (const f32 x : {20.0f, 60.0f, 100.0f}) {
        osc::sim::UnitCommand leg;
        leg.type = osc::sim::CommandType::Ferry;
        leg.target_pos = {x, 10.0f, 64.0f};
        ferry.push_command(leg, false);
    }
    bool out = false;
    tick_until([&] { w.sim.tick(); }, "the ferry heads for its waypoint", 50,
               [&] {
                   out = ferry.navigator().is_moving() &&
                         std::abs(ferry.navigator().goal().x - 60.0f) < 1.5f;
                   return out;
               });
    REQUIRE(out);
    tick_until([&] { w.sim.tick(); }, "the ferry heads for its drop", 200,
               [&] {
                   const bool on =
                       ferry.navigator().is_moving() && ferry.navigator().goal().x > 90.0f;
                   if (!on && ferry.navigator().is_moving()) {
                       CHECK(through(ferry));
                   }
                   return on;
               });
    CHECK_FALSE(through(ferry));
}

namespace {

Unit& laden_ferry(World& w, f32 x, Unit*& tank) {
    Unit& ferry = *w.make("ferry", x, 64.0f);
    tank = w.make("tank", x + 4.0f, 64.0f);
    tank->attach_to_transport(&ferry, w.sim.entity_registry(), w.state.raw());
    for (const f32 at : {20.0f, 60.0f, 100.0f}) {
        osc::sim::UnitCommand leg;
        leg.type = osc::sim::CommandType::Ferry;
        leg.target_pos = {at, 10.0f, 64.0f};
        ferry.push_command(leg, false);
    }
    return ferry;
}

void lose(World& w, Unit& ferry, Unit& tank, const std::string& how) {
    if (how == "destroyed") {
        w.sim.entity_registry().destroy(tank);
    } else {
        ferry.detach_cargo({tank.entity_id()}, w.sim.entity_registry(), w.state.raw(),
                           w.sim.terrain());
    }
}

bool heads_for(const Unit& ferry, f32 x) {
    return ferry.navigator().is_moving() && std::abs(ferry.navigator().goal().x - x) < 1.5f;
}

} // namespace

TEST_CASE("A ferry given its route with cargo aboard flies it from its first point; with none "
          "alive, it goes to load",
          "[air_landing][transport]") {
    const std::string cargo = GENERATE("aboard", "destroyed");
    CAPTURE(cargo);
    World w;
    Unit* tank = nullptr;
    Unit& ferry = laden_ferry(w, 40.0f, tank);
    if (cargo == "destroyed") {
        w.sim.entity_registry().destroy(*tank);
    } else {
        tick_until([&] { w.sim.tick(); }, "the ferry sets off", 20,
                   [&] { return ferry.navigator().is_moving(); });
        CHECK(heads_for(ferry, 20.0f));
    }
    f32 furthest = ferry.position().x;
    for (int t = 0; t < 300; ++t) {
        w.sim.tick();
        furthest = std::max(furthest, ferry.position().x);
    }
    CHECK((furthest > 90.0f) == (cargo == "aboard"));
}

TEST_CASE("A ferry that loses its cargo on its way to its drop flies on to it",
          "[air_landing][transport]") {
    const std::string how = GENERATE("detached", "destroyed");
    CAPTURE(how);
    World w;
    Unit* tank = nullptr;
    Unit& ferry = laden_ferry(w, 20.0f, tank);
    tick_until([&] { w.sim.tick(); }, "the ferry heads for its drop", 300,
               [&] { return heads_for(ferry, 100.0f) && ferry.position().x > 62.0f; });
    lose(w, ferry, *tank, how);
    tick_until([&] { w.sim.tick(); }, "the ferry reaches its drop", 200,
               [&] { return ferry.position().x > 98.0f; });
}

TEST_CASE("A ferry that has lost its cargo by its last waypoint turns back there",
          "[air_landing][transport]") {
    const std::string how = GENERATE("detached", "destroyed");
    CAPTURE(how);
    World w;
    Unit* tank = nullptr;
    Unit& ferry = laden_ferry(w, 20.0f, tank);
    tick_until([&] { w.sim.tick(); }, "the ferry heads for its waypoint", 100,
               [&] { return heads_for(ferry, 60.0f); });
    lose(w, ferry, *tank, how);
    f32 furthest = ferry.position().x;
    tick_until([&] { w.sim.tick(); }, "the ferry turns back", 300,
               [&] {
                   furthest = std::max(furthest, ferry.position().x);
                   return ferry.position().x < furthest - 10.0f;
               });
    CHECK(furthest < 70.0f);
}

TEST_CASE("An aircraft called to a staging platform flies through over it till it has its slot",
          "[air_landing][speed_through]") {
    const bool sent_through = GENERATE(false, true);
    CAPTURE(sent_through);
    World w;
    Unit& pad = *w.make("tank", 64.0f, 64.0f);
    pad.add_category("AIRSTAGINGPLATFORM");
    pad.set_staging_rules(osc::sim::StagingRules{});
    pad.set_block_command_queue(true);
    Unit& u = *w.make("flier", 20.0f, 64.0f);
    osc::sim::UnitCommand call;
    call.type = osc::sim::CommandType::TransportReverseLoad;
    call.target_id = u.entity_id();
    call.assigned_id = pad.entity_id();
    call.command_id = 77;
    pad.push_command(call, true);
    pad.set_unit_state("TransportLoading", true);
    if (sent_through) {
        u.push_command(call, true);
    } else {
        World::move(u, 64.0f, 64.0f);
    }
    tick_until([&] { w.sim.tick(); }, "the aircraft heads for the platform", 40,
               [&] { return u.navigator().is_moving(); });
    for (int t = 0; t < 5; ++t) {
        w.sim.tick();
        INFO("tick " << t);
        CHECK(u.navigator().is_moving());
        CHECK(through(u) == sent_through);
    }
}

TEST_CASE("CannotFindPlaceToLand turns an idle aircraft's flag on as it is set, and off as a place "
          "is found or it is far from its target, the same with the worker pool",
          "[air_landing][speed_through][parallel]") {
    struct Seen {
        std::vector<u32> sums;
        int set = 0;
        int cleared_far = 0;
        int cleared_found = 0;
    };
    const auto run = [](bool serial) {
        World w;
        w.sim.set_force_serial_units(serial);
        w.sim.build_spatial_grid();
        take_ground(w, 128, true);
        std::vector<Unit*> planes;
        planes.reserve(48);
        for (int i = 0; i < 48; ++i) {
            const int column = i % 12;
            const int row = i / 12;
            planes.push_back(w.make(i % 2 ? "fighter" : "plane",
                                    16.0f + 8.0f * static_cast<f32>(column),
                                    30.0f + 12.0f * static_cast<f32>(row)));
        }
        Seen seen;
        seen.sums.reserve(90);
        for (int t = 0; t < 90; ++t) {
            if (t == 20) {
                for (size_t i = 0; i < planes.size(); i += 3) {
                    World::move(*planes[i], planes[i]->position().x, 110.0f);
                }
            }
            if (t == 60) {
                take_ground(w, 128, false);
            }
            std::vector<bool> was;
            was.reserve(planes.size());
            for (const Unit* p : planes) {
                was.push_back(p->has_unit_state("CannotFindPlaceToLand"));
            }
            w.sim.tick();
            seen.sums.push_back(w.sim.beat_checksum().total());
            for (size_t i = 0; i < planes.size(); ++i) {
                const Unit& p = *planes[i];
                const bool on = p.has_unit_state("CannotFindPlaceToLand");
                INFO("tick " << t << " aircraft " << i << (serial ? " serially" : " on the pool"));
                CHECK(through(p) == on);
                seen.set += on && !was[i] ? 1 : 0;
                if (!on && was[i]) {
                    ++(p.idle_landing().descending ? seen.cleared_found : seen.cleared_far);
                }
            }
        }
        return seen;
    };
    const Seen serial = run(true);
    const Seen pool = run(false);
    CHECK(serial.set >= 48);
    CHECK(serial.cleared_far > 0);
    CHECK(serial.cleared_found > 0);
    CHECK(pool.sums == serial.sums);
}

TEST_CASE("An order given a refuelling aircraft turns its flag off; given one that isn't it works "
          "it out",
          "[air_landing][speed_through]") {
    const bool refuels = GENERATE(false, true);
    CAPTURE(refuels);
    World w;
    Unit& u = *w.make("flier", 20.0f, 64.0f);
    World::move(u, 60.0f, 64.0f);
    u.set_unit_state("Refueling", refuels);
    u.navigator().set_speed_through_goal(true);
    World::move(u, 100.0f, 64.0f, false);
    CHECK(through(u) == !refuels);
}

TEST_CASE("Two moves queued make an aircraft fly through the first, unless it is AssistMoving",
          "[air_landing][speed_through]") {
    const bool assists = GENERATE(false, true);
    CAPTURE(assists);
    World w;
    Unit& u = *w.make("flier", 20.0f, 64.0f);
    u.set_unit_state("AssistMoving", assists);
    World::move(u, 60.0f, 64.0f);
    CHECK_FALSE(through(u));
    World::move(u, 100.0f, 64.0f, false);
    CHECK(through(u) == !assists);
}

TEST_CASE("An aircraft starts down eleven ticks after the first tick it finds no order, counted "
          "from that tick; with an order still queued it doesn't",
          "[air_landing][idle_clock]") {
    World w;
    Unit& u = *w.make("plane", 30.0f, 30.0f);
    Unit& busy = *w.make("plane", 30.0f, 60.0f);
    World::move(u, 60.0f, 30.0f);
    World::move(busy, 60.0f, 60.0f);
    World::move(busy, 60.0f, 120.0f, false);
    tick_until([&] { w.sim.tick(); }, "its move ends", 400,
               [&] { return u.command_queue().empty(); });
    const u32 idle = w.sim.tick_count();
    CHECK(u.idle_landing().idle_since == idle);
    tick_until([&] { w.sim.tick(); }, "it starts down", 40,
               [&] { return u.idle_landing().descending; });
    CHECK(w.sim.tick_count() == idle + 11);
    CHECK(u.has_unit_state("MovingDown"));
    REQUIRE_FALSE(busy.command_queue().empty());
    CHECK(busy.idle_landing().idle_since == 0);
    CHECK_FALSE(busy.idle_landing().descending);
}

TEST_CASE("An aircraft that finds no place to land looks again eleven ticks after",
          "[air_landing][idle_clock]") {
    const bool frees = GENERATE(false, true);
    CAPTURE(frees);
    World w;
    take_ground(w, 128, true);
    Unit& u = *w.make("plane", 64.0f, 64.0f);
    tick_until([&] { w.sim.tick(); }, "it finds no place", 60,
               [&] { return u.has_unit_state("CannotFindPlaceToLand"); });
    const u32 looked = w.sim.tick_count();
    CHECK(u.idle_landing().idle_since == looked);
    u.navigator().set_speed_through_goal(false); // it stays over its place
    if (frees) {
        take_ground(w, 128, false);
    }
    for (int t = 0; t < 10; ++t) {
        w.sim.tick();
        CHECK(u.idle_landing().idle_since == looked);
        CHECK_FALSE(u.idle_landing().descending);
    }
    w.sim.tick();
    CHECK(u.idle_landing().descending == frees);
    CHECK(u.has_unit_state("CannotFindPlaceToLand") == !frees);
    CHECK(u.idle_landing().idle_since == (frees ? looked : looked + 11));
}

TEST_CASE("A goal a script gives an idle aircraft's navigator starts its landing clock again; "
          "aborting it doesn't",
          "[air_landing][idle_clock]") {
    World w;
    Unit& u = *w.make("plane", 64.0f, 64.0f);
    w.sim.tick();
    const u32 idle = w.sim.tick_count();
    CHECK(u.idle_landing().idle_since == idle);
    for (int t = 0; t < 4; ++t) {
        w.sim.tick();
    }
    REQUIRE(w.state.do_string("made:GetNavigator():SetGoal({64, 20, 64})").ok());
    const u32 given = w.sim.tick_count();
    REQUIRE(given == idle + 4);
    REQUIRE(u.navigator().busy());
    w.sim.tick();
    CHECK(u.idle_landing().idle_since == given);
    REQUIRE(w.state.do_string("made:GetNavigator():AbortMove()").ok());
    tick_until([&] { w.sim.tick(); }, "it starts down", 40,
               [&] { return u.idle_landing().descending; });
    CHECK(w.sim.tick_count() == given + 11);
}

TEST_CASE("A Move to the point an aircraft already flies to is a new move: it faces, once there, "
          "the way it flew from where the order found it",
          "[air_landing][repeated_move]") {
    enum class Again { None, Same, Other };
    const Again again = GENERATE(Again::None, Again::Same, Again::Other);
    CAPTURE(static_cast<int>(again));
    World w;
    Unit& u = *w.make("drone", 30.0f, 30.0f);
    World::move(u, 30.0f, 110.0f);
    for (int t = 0; t < 30; ++t) {
        w.sim.tick();
    }
    const auto way = [&](f32 x, f32 z) {
        const f32 dx = x - u.position().x;
        const f32 dz = z - u.position().z;
        const f32 d = std::sqrt(dx * dx + dz * dz);
        return osc::sim::Vector3{dx / d, 0.0f, dz / d};
    };
    osc::sim::Vector3 facing = way(70.0f, 60.0f);
    World::move(u, 70.0f, 60.0f);
    for (int t = 0; t < 15; ++t) {
        w.sim.tick();
    }
    const osc::sim::Vector3 from_there = way(70.0f, 60.0f);
    REQUIRE(std::hypot(from_there.x - facing.x, from_there.z - facing.z) > 0.05f);
    if (again == Again::Same) {
        facing = from_there;
        World::move(u, 70.0f, 60.0f);
    } else if (again == Again::Other) {
        facing = way(80.0f, 90.0f);
        World::move(u, 80.0f, 90.0f);
    }
    tick_until([&] { w.sim.tick(); }, "the move ends", 400,
               [&] { return u.command_queue().empty(); });
    CHECK(std::abs(u.air_facing().x - facing.x) < 1e-5f);
    CHECK(std::abs(u.air_facing().z - facing.z) < 1e-5f);
}

TEST_CASE("A second Move to one point as an aircraft climbs ends its MovingUp, as a Move to "
          "another does; it still hears Top at its height",
          "[air_landing][repeated_move]") {
    const int again = GENERATE(0, 1, 2);
    INFO((again == 0 ? "no second move" : again == 1 ? "the same point" : "another point"));
    World w;
    Unit& u = *w.make("plane", 30.0f, 40.0f);
    tick_until([&] { w.sim.tick(); }, "it lands", 300, [&] { return !u.is_air_unit(); });
    World::move(u, 100.0f, 40.0f);
    w.sim.tick();
    CHECK(u.has_unit_state("MovingUp"));
    w.sim.tick();
    w.sim.tick();
    REQUIRE(u.has_unit_state("MovingUp"));
    if (again > 0) {
        World::move(u, 100.0f, again == 1 ? 40.0f : 90.0f);
    }
    w.sim.tick();
    CHECK(u.has_unit_state("MovingUp") == (again == 0));
    CHECK_FALSE(u.has_unit_state("MovingDown"));
    CHECK(u.vert_event() == "Up");
    tick_until([&] { w.sim.tick(); }, "it is at its height", 200,
               [&] { return u.vert_event() == "Top"; });
    CHECK(u.current_altitude() > 9.0f);
    CHECK_FALSE(u.has_unit_state("MovingUp"));
}

TEST_CASE("A Move as an aircraft comes down frees the place it had reserved, and its MovingDown",
          "[air_landing][repeated_move]") {
    World w;
    Unit& u = *w.make("plane", 40.0f, 40.0f);
    tick_until([&] { w.sim.tick(); }, "it comes down", 200,
               [&] { return u.idle_landing().descending; });
    const auto place = u.idle_landing().reserved;
    REQUIRE(w.sim.occupancy().reserved_any(place));
    REQUIRE(u.has_unit_state("MovingDown"));
    World::move(u, 41.0f, 40.0f);
    w.sim.tick();
    CHECK_FALSE(u.idle_landing().descending);
    CHECK_FALSE(u.has_unit_state("MovingDown"));
    CHECK_FALSE(w.sim.occupancy().reserved_any(place));
}

TEST_CASE("A unit waits for its transport in the cell twice the transport's bone out from the "
          "pickup, or in the pickup's own when the transport has one attach point",
          "[air_landing][transport]") {
    for (const bool one : {true, false}) {
        CAPTURE(one);
        osc::sim::BoneData skeleton;
        skeleton.bones.push_back({"root", {}, {}, -1, {}, {}});
        const auto bone = [&](const char* name, osc::sim::Vector3 at) {
            osc::sim::BoneInfo info;
            info.name = name;
            info.parent_index = 0;
            info.local_position = info.world_position = at;
            skeleton.bones.push_back(info);
        };
        bone("Attachpoint01", {0.0f, 0.0f, 2.6f});
        bone("Launchpoint01", {0.0f, 0.0f, -2.0f});
        bone("AttachSpecial01", {0.0f, 0.5f, -1.0f});
        if (!one) {
            bone("Attachpoint_Lrg01", {0.0f, 0.5f, 2.6f});
        }
        World w;
        Unit& ferry = *w.make("ferry", 40.0f, 40.0f);
        ferry.set_bone_data(&skeleton);
        Unit& tank = *w.make("tank", 70.2f, 40.3f);
        osc::sim::UnitCommand load;
        load.type = osc::sim::CommandType::TransportLoad;
        load.target_id = ferry.entity_id();
        load.target_pos = ferry.position();
        tank.push_command(load, true);
        tick_until([&] { w.sim.tick(); }, "the unit heads for its place", 50,
                   [&] { return tank.navigator().goal().x != 0.0f; });
        REQUIRE_FALSE(ferry.pickup_ready());
        CHECK(tank.navigator().goal().x == (one ? 70.5f : 75.5f));
        CHECK(tank.navigator().goal().z == 40.5f);
    }
}

TEST_CASE("An aircraft's goal position is its goal cell's centre on the ground or the water while "
          "it flies there, whatever unit it then follows, and its own place once there; a ground "
          "unit's is its goal",
          "[air_landing]") {
    const f32 water = GENERATE(0.0f, 20.0f);
    INFO("water at " << water);
    const f32 surface = water > 0.0f ? water : 10.0f;
    World w(128, water);
    Unit& drone = *w.make("drone", 40.0f, 40.0f);
    const osc::sim::Navigator& nav = drone.navigator();
    CHECK(nav.goal_pos(drone).x == drone.position().x);
    CHECK(nav.goal_pos(drone).y == drone.position().y);
    World::move(drone, 90.7f, 64.2f);
    tick_until([&] { w.sim.tick(); }, "the drone is on its way", 40,
               [&] { return drone.position().x > 50.0f; });
    REQUIRE(nav.busy());
    const auto at_goal = [&](const Unit& u) {
        const osc::sim::Vector3 goal = u.navigator().goal_pos(u);
        CHECK(goal.x == 91.0f);
        CHECK(goal.y == surface);
        CHECK(goal.z == 64.0f);
    };
    at_goal(drone);

    w.sim.set_recording(true);
    w.sim.tick();
    const osc::sim::SavedGame save = osc::sim::save_game(w.sim, "goal position");
    REQUIRE_FALSE(save.snapshot.empty());
    World b(128, water);
    b.make("drone", 40.0f, 40.0f);
    const std::string err = osc::sim::load_snapshot(b.sim, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    const auto* loaded = static_cast<Unit*>(b.sim.entity_registry().find(drone.entity_id()));
    REQUIRE(loaded);
    at_goal(*loaded);

    const osc::sim::Vector3 followed{70.3f, 10.0f, 80.4f};
    drone.set_path_goal(followed, w.sim.sim_context(), true);
    REQUIRE(nav.waypoint());
    CHECK(nav.waypoint()->x == followed.x);
    at_goal(drone);

    World::move(drone, 90.7f, 64.2f);
    tick_until([&] { w.sim.tick(); }, "the drone's move ends", 400,
               [&] { return drone.command_queue().empty(); });
    REQUIRE_FALSE(nav.busy());
    CHECK(nav.goal_pos(drone).x == drone.position().x);
    CHECK(nav.goal_pos(drone).y == drone.position().y);
    CHECK(nav.goal_pos(drone).z == drone.position().z);

    if (water == 0.0f) {
        Unit& tank = *w.make("tank", 20.0f, 20.0f);
        World::move(tank, 60.7f, 20.2f);
        w.sim.tick();
        w.sim.tick();
        REQUIRE(tank.navigator().busy());
        CHECK(tank.navigator().goal_pos(tank).x == 60.7f);
        CHECK(tank.navigator().goal_pos(tank).z == 20.2f);
    }
}

namespace {

/// Transports and their cargo. What the army's brain and the units' scripts hear is `heard`; a
/// unit is a script global named by its tag.
struct Boarding : World {
    Boarding() {
        lua_State* L = state.raw();
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setglobal(L, "brain");
        sim.get_army(0)->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        run(R"(
            heard = ''
            function brain:OnTransportFull() heard = heard .. 'brain full; ' end
            function Plain:OnTransportFull() heard = heard .. self.tag .. ' full; ' end
        )");
    }

    void run(const std::string& code) {
        const auto r = state.do_string(code);
        INFO((r.ok() ? std::string() : r.error().message));
        REQUIRE(r.ok());
    }

    Unit& make(const std::string& tag, const char* bp, f32 x, f32 z) {
        Unit& u = *World::make(bp, x, z);
        run(tag + " = made " + tag + ".tag = '" + tag + "'");
        return u;
    }

    std::string heard() {
        lua_State* L = state.raw();
        lua_getglobal(L, "heard");
        std::string s = lua_tostring(L, -1);
        lua_pop(L, 1);
        return s;
    }

    /// `u` told to board `transport`: by a load order, or by the transport's own reverse load.
    void board(Unit& u, Unit& transport, bool reverse = false) {
        osc::sim::UnitCommand load;
        load.type = reverse ? osc::sim::CommandType::TransportReverseLoad
                            : osc::sim::CommandType::TransportLoad;
        load.target_id = reverse ? u.entity_id() : transport.entity_id();
        load.target_pos = transport.position();
        sim.number_command(load);
        if (reverse) {
            load.assigned_id = transport.entity_id();
            transport.push_command(load, false);
        }
        u.push_command(load, true);
    }
};

} // namespace

TEST_CASE("The army's brain hears that a transport is full, not the transport",
          "[air_landing][transport]") {
    const int room = GENERATE(1, 2);
    CAPTURE(room);
    Boarding w;
    Unit& transport = w.make("transport", "ferry", 40.0f, 40.0f);
    transport.set_transport_capacity(room);
    Unit& a = w.make("a", "tank", 60.0f, 40.0f);
    Unit& b = w.make("b", "tank", 62.0f, 40.0f);
    w.board(a, transport);
    w.board(b, transport);
    osc::sim::UnitCommand own;
    own.type = osc::sim::CommandType::TransportLoad;
    own.target_id = transport.entity_id();
    transport.push_command(own, true);
    tick_until([&] { w.sim.tick(); }, "the transport gives its slots", 10,
               [&] { return !transport.pickup_ids().empty(); });
    CHECK(transport.pickup_ids().size() == static_cast<size_t>(room));
    CHECK(w.heard() == (room == 1 ? "brain full; " : ""));
}

TEST_CASE("A tank told to board a transport that isn't loading yet goes on to where it was going "
          "and no further, then walks to the transport",
          "[air_landing][transport]") {
    const bool reverse = GENERATE(false, true);
    const bool driving = GENERATE(false, true);
    CAPTURE(reverse, driving);
    Boarding w;
    Unit& ferry = w.make("ferry", "ferry", 20.0f, 100.0f);
    ferry.add_command_cap("RULEUCC_Transport");
    Unit& tank = w.make("tank", "tank", 60.0f, 40.0f);
    World::move(ferry, 110.0f, 100.0f);
    for (const f32 x : {20.0f, 110.0f}) {
        osc::sim::UnitCommand back;
        back.type = osc::sim::CommandType::Move;
        back.target_pos = {x, 20.0f, 100.0f};
        ferry.push_command(back, false);
    }
    if (driving) {
        World::move(tank, 64.0f, 40.0f);
        tick_until([&] { w.sim.tick(); }, "the tank is on its way", 40,
                   [&] { return tank.position().x > 61.0f; });
    }
    const f32 from = tank.position().x;
    w.board(tank, ferry, reverse);
    f32 furthest = from;
    for (int t = 0; t < 120; ++t) {
        w.sim.tick();
        furthest = std::max(furthest, tank.position().x);
    }
    REQUIRE_FALSE(ferry.pickup_running());
    REQUIRE(tank.command_queue().size() == 1);
    CHECK(std::abs(tank.position().x - (driving ? 64.0f : 60.0f)) < 0.75f);
    CHECK(furthest < (driving ? 64.75f : 60.01f));
    CHECK_FALSE(tank.navigator().busy());

    tick_until([&] { w.sim.tick(); }, "the tank is aboard", 800,
               [&] { return tank.transport_id() == ferry.entity_id(); });
}

namespace {

/// A transport and a tank whose load, call and falls are `heard`.
struct Pickup : Boarding {
    Unit& ferry;
    Unit& tank;

    explicit Pickup(f32 apart)
        : ferry(make("ferry", "ferry", 40.0f, 40.0f)),
          tank(make("tank", "tank", 40.0f + apart, 40.0f)) {
        run(R"(
            for _, name in ipairs({'OnStopTransportLoading', 'OnTransportAborted',
                                   'OnStopTransportBeamUp', 'OnKilled', 'OnDestroy'}) do
                local what = name
                Plain[what] = function(self) heard = heard .. self.tag .. ' ' .. what .. '; ' end
            end
            function Plain:OnMotionStateChange(new)
                if self == tank then heard = heard .. 'tank ' .. new .. '; ' end
            end
        )");
        board(tank, ferry);
    }

    template <typename Done> void until(const char* what, Done&& done) {
        tick_until([&] { sim.tick(); }, what, 600, done);
    }

    /// `code` run, then what it made the scripts hear, that tick's end included.
    std::string hears(const std::string& code) {
        run("heard = '' " + code);
        sim.tick();
        return heard();
    }
};

} // namespace

TEST_CASE("A transport's load ends as it is killed, destroyed, stopped or done, once, and the "
          "tank it was to pick up stops with it unless it is done",
          "[air_landing][transport]") {
    Pickup w(40.0f);
    const auto id = w.ferry.entity_id();
    w.until("the tank walks to the pickup",
            [&] { return w.ferry.pickup_running() && w.tank.navigator().busy(); });
    const std::string stops = "ferry OnStopTransportLoading; ferry OnTransportAborted; ";

    SECTION("killed") {
        w.run("heard = '' ferry:Kill()");
        CHECK(w.heard() == stops + "ferry OnKilled; ");
        CHECK_FALSE(w.ferry.has_unit_state("TransportLoading"));
        CHECK_FALSE(w.ferry.pickup_running());
        CHECK_FALSE(w.tank.navigator().busy());
        CHECK(w.hears("moho.entity_methods.Destroy(ferry)") == "ferry OnDestroy; ");
        CHECK(w.sim.entity_registry().find(id) == nullptr);
    }
    SECTION("destroyed") {
        CHECK(w.hears("moho.entity_methods.Destroy(ferry)") == "ferry OnDestroy; " + stops);
        CHECK(w.sim.entity_registry().find(id) == nullptr);
        CHECK_FALSE(w.tank.navigator().busy());
    }
    SECTION("destroyed by its script as it hears, killed, that the load is over") {
        w.run("local stop = Plain.OnStopTransportLoading"
              " function Plain:OnStopTransportLoading() stop(self) "
              "moho.entity_methods.Destroy(self) end"
              " heard = '' ferry:Kill()");
        CHECK(w.heard() == "ferry OnStopTransportLoading; ferry OnKilled; ");
        CHECK(w.hears("") == "ferry OnDestroy; ");
    }
    SECTION("stopped") {
        w.run("heard = '' IssueClearCommands({ferry})");
        CHECK(w.heard() == stops);
        CHECK_FALSE(w.tank.navigator().busy());
    }
    SECTION("done") {
        w.run("heard = ''");
        w.until("the load is over", [&] { return !w.ferry.pickup_running(); });
        CHECK(w.heard() == "tank OnStopTransportBeamUp; ferry OnStopTransportLoading; ");
        CHECK(w.tank.transport_id() == id);
    }
}

TEST_CASE("A transport killed by a script its load runs ends that load once",
          "[air_landing][transport]") {
    const std::string at = GENERATE("Plain:OnStartTransportLoading", "brain:OnTransportFull",
                                    "Plain:OnTransportOrdered");
    CAPTURE(at);
    Pickup w(20.0f);
    w.ferry.set_transport_capacity(1);
    w.board(w.make("other", "tank", 62.0f, 40.0f), w.ferry);
    w.run("function " + at + "() ferry:Kill() end");
    w.until("the transport is killed", [&] { return w.ferry.is_dying(); });
    const std::string once =
        std::string(at == "Plain:OnTransportOrdered" ? "brain full; " : "") +
        "ferry OnStopTransportLoading; ferry OnTransportAborted; ferry OnKilled; ";
    CHECK(w.heard() == once);
    CHECK_FALSE(w.ferry.pickup_running());
    CHECK(w.hears("").empty());
    CHECK(w.hears("moho.entity_methods.Destroy(ferry)") == "ferry OnDestroy; ");
}

TEST_CASE("A load that fails stops a unit it gave a slot that left for another order, not one it "
          "gave none",
          "[air_landing][transport]") {
    Boarding w;
    Unit& ferry = w.make("ferry", "ferry", 40.0f, 40.0f);
    ferry.set_transport_capacity(2);
    Unit& left = w.make("left", "tank", 44.0f, 40.0f);
    Unit& late = w.make("late", "tank", 40.0f, 60.0f);
    Unit& refused = w.make("refused", "tank", 40.0f, 80.0f);
    for (Unit* u : {&left, &late, &refused}) {
        w.board(*u, ferry);
    }
    osc::sim::UnitCommand own;
    own.type = osc::sim::CommandType::TransportLoad;
    own.target_id = ferry.entity_id();
    ferry.push_command(own, true);
    tick_until([&] { w.sim.tick(); }, "the ferry is at the pickup", 400,
               [&] { return ferry.pickup_ready(); });
    REQUIRE(ferry.pickup_ids() ==
            std::vector<osc::sim::EntityId>{left.entity_id(), late.entity_id()});
    REQUIRE(std::count(ferry.pickup_called().begin(), ferry.pickup_called().end(),
                       left.entity_id()) == 1);

    World::move(left, 44.0f, 120.0f);
    World::move(refused, 40.0f, 120.0f);
    w.sim.tick();
    REQUIRE(ferry.pickup_ids() == std::vector<osc::sim::EntityId>{late.entity_id()});
    REQUIRE(left.navigator().busy());
    REQUIRE(refused.navigator().busy());

    w.run("IssueClearCommands({ferry})");
    CHECK_FALSE(ferry.pickup_running());
    CHECK_FALSE(left.navigator().busy());
    CHECK(refused.navigator().busy());
}

TEST_CASE("A beam up cut short is told of first, and the tank falls from where it is once it has "
          "risen",
          "[air_landing][transport]") {
    const bool risen = GENERATE(false, true);
    CAPTURE(risen);
    Pickup w(6.0f);
    const auto id = w.tank.entity_id();
    w.until("the tank beams up", [&] { return w.tank.beam_up_ticks() == (risen ? 5 : 10); });
    const f32 up = w.tank.position().y;
    REQUIRE((up > 10.5f) == risen);
    const std::string cut =
        std::string("tank OnStopTransportBeamUp; ") + (risen ? "tank Ballistic; " : "");
    const auto falls = [&] {
        CHECK(w.tank.beam_up_ticks() == 0);
        CHECK(w.tank.is_crashing() == risen);
        CHECK(w.tank.layer() == (risen ? "Air" : "Land"));
        CHECK(w.tank.position().y == up);
    };

    SECTION("the tank killed") {
        w.run("heard = '' tank:Kill()");
        CHECK(w.heard() == cut + "tank OnKilled; ");
        falls();
        w.run("heard = '' moho.entity_methods.Destroy(tank)");
        w.sim.tick();
        CHECK(w.heard().find("OnStopTransportBeamUp") == std::string::npos);
    }
    SECTION("the tank destroyed") {
        // Its order runs once more before the tick's end takes it, and lifts it if it hadn't risen.
        CHECK(w.hears("moho.entity_methods.Destroy(tank)") ==
              "tank OnDestroy; tank OnStopTransportBeamUp; tank Ballistic; ");
        CHECK(w.sim.entity_registry().find(id) == nullptr);
    }
    SECTION("its order taken away") {
        w.run("heard = '' IssueClearCommands({tank})");
        CHECK(w.heard() == cut);
        falls();
        w.until("the tank is down", [&] { return !w.tank.is_crashing(); });
        CHECK_FALSE(w.tank.is_dying());
        CHECK(std::abs(w.tank.position().y - 10.0f) < 1e-3f);
    }
    SECTION("told to board another transport") {
        w.board(w.tank, w.make("other", "ferry", 40.0f, 46.0f));
        w.run("heard = ''");
        w.sim.tick();
        CHECK(w.heard().find(cut) != std::string::npos);
        CHECK(w.tank.is_crashing() == risen);
    }
    SECTION("the transport killed") {
        w.run("ferry:Kill() heard = ''");
        w.until("the tank hears of it", [&] { return w.tank.beam_up_ticks() == 0; });
        CHECK(w.heard() == cut);
        CHECK(w.tank.is_crashing() == risen);
        CHECK(w.tank.command_queue().empty());
    }
    SECTION("not cut short") {
        w.run("heard = ''");
        w.until("the tank is aboard", [&] { return static_cast<bool>(w.tank.transport_id()); });
        CHECK(w.heard() == "tank OnStopTransportBeamUp; ");
        CHECK_FALSE(w.tank.is_crashing());
    }
}

TEST_CASE("A tank destroyed by its script as its beam up begins hears that it stopped, and doesn't "
          "fall",
          "[air_landing][transport]") {
    Pickup w(6.0f);
    const auto id = w.tank.entity_id();
    w.run("function Plain:OnStartTransportBeamUp() moho.entity_methods.Destroy(self) end");
    w.until("the tank is gone", [&] { return w.sim.entity_registry().find(id) == nullptr; });
    CHECK(w.heard() == "tank OnDestroy; tank OnStopTransportBeamUp; ");
}

TEST_CASE("A beam up that a script ends on its last tick leaves the tank falling, not aboard",
          "[air_landing][transport]") {
    const std::string ends = GENERATE("ferry:Kill()", "self:Kill()");
    CAPTURE(ends);
    Pickup w(6.0f);
    w.run("function Plain:OnStopTransportBeamUp() heard = heard .. 'stop; ' " + ends + " end");
    w.until("the beam up is over", [&] { return w.heard().find("stop; ") != std::string::npos; });
    CHECK_FALSE(w.tank.transport_id());
    CHECK(w.tank.is_crashing());
    CHECK(w.heard().rfind("stop; ") == w.heard().find("stop; "));
    CHECK(w.tank.command_queue().empty());
}

TEST_CASE("A unit called to a transport is TransportLoading while the call lasts, "
          "WaitingForTransport from its walk on, and Teleporting while it beams up",
          "[air_landing][transport]") {
    Pickup w(20.0f);
    w.sim.tick();
    CHECK(w.tank.has_unit_state("TransportLoading"));
    CHECK_FALSE(w.tank.has_unit_state("WaitingForTransport"));
    w.until("the tank walks", [&] { return w.tank.has_unit_state("WaitingForTransport"); });
    CHECK(w.tank.has_unit_state("TransportLoading"));
    CHECK_FALSE(w.tank.has_unit_state("Teleporting"));

    SECTION("aboard") {
        bool teleporting = false;
        w.until("the tank is aboard", [&] {
            teleporting = teleporting || w.tank.has_unit_state("Teleporting");
            return static_cast<bool>(w.tank.transport_id());
        });
        CHECK(teleporting);
        for (const char* state : {"TransportLoading", "WaitingForTransport", "Teleporting"}) {
            CAPTURE(state);
            CHECK_FALSE(w.tank.has_unit_state(state));
        }
    }
    SECTION("its order taken away") {
        w.run("IssueClearCommands({tank})");
        CHECK_FALSE(w.tank.has_unit_state("TransportLoading"));
        CHECK_FALSE(w.tank.has_unit_state("WaitingForTransport"));
    }
    SECTION("killed") {
        w.run("function Plain:OnKilled()"
              " heard = tostring(self:IsUnitState('TransportLoading')) .. ' '"
              " .. tostring(self:IsUnitState('WaitingForTransport')) end"
              " tank:Kill()");
        CHECK(w.heard() == "false false");
    }
}

TEST_CASE("A unit told to board a busy transport looks at it every 9 ticks, and walks 2 ticks "
          "after the look that finds it loading",
          "[air_landing][transport]") {
    const int busy = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8, 9);
    CAPTURE(busy);
    Boarding w;
    Unit& ferry = w.make("ferry", "ferry", 40.0f, 40.0f);
    Unit& tank = w.make("tank", "tank", 50.0f, 40.0f);
    World::move(ferry, 100.0f, 40.0f);
    w.board(tank, ferry);
    const u32 order = tank.command_queue().front().command_id;
    int first = -1;
    int loading = -1;
    int walked = -1;
    for (int t = 0; t < 60 && walked < 0; ++t) {
        if (t == busy) {
            osc::sim::UnitCommand load;
            load.type = osc::sim::CommandType::TransportLoad;
            load.target_id = ferry.entity_id();
            load.command_id = order;
            ferry.push_command(load, true);
        }
        w.sim.tick();
        if (first < 0 && tank.has_unit_state("TransportLoading")) {
            first = t;
        }
        if (loading < 0 && !ferry.pickup_ids().empty()) {
            loading = t;
        }
        if (walked < 0 && tank.navigator().busy()) {
            walked = t;
        }
    }
    REQUIRE(first >= 0);
    REQUIRE(loading >= 0);
    const int look = loading <= first ? first : first + ((loading - first) / 9 + 1) * 9;
    CHECK(walked == look + 2);
}

TEST_CASE("A unit that ends its walk out of reach of its transport walks to its place again, "
          "five times at most, and then gives up",
          "[air_landing][transport]") {
    Boarding w;
    lua_State* L = w.state.raw();
    REQUIRE(w.state
                .do_string("return {BlueprintId = 'runner', Categories = {'LAND', 'MOBILE'},"
                           " Defense = {MaxHealth = 100}, SizeX = 1, SizeZ = 1,"
                           " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 10}}")
                .ok());
    w.store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
    lua_settop(L, 0);
    w.store.expose_to_lua(L);
    Unit& ferry = w.make("ferry", "ferry", 40.0f, 40.0f);
    Unit& runner = w.make("runner", "runner", 46.0f, 40.0f);
    w.board(runner, ferry);
    int moved = 0;
    for (int t = 0; t < 1000 && !runner.command_queue().empty(); ++t) {
        w.sim.tick();
        if (ferry.pickup_ready() && runner.has_unit_state("WaitingForTransport") &&
            !runner.navigator().busy() && runner.beam_up_ticks() == 0) {
            const auto at = ferry.position();
            ferry.set_position({at.x + (moved % 2 == 0 ? 15.0f : -15.0f), at.y, at.z});
            ++moved;
        }
    }
    CHECK(moved == 6);
    CHECK(runner.command_queue().empty());
    CHECK_FALSE(runner.transport_id());
    CHECK_FALSE(runner.has_unit_state("WaitingForTransport"));
}

TEST_CASE("A unit whose call ends before its transport loads goes on with the move its last "
          "order left it",
          "[air_landing][transport]") {
    Boarding w;
    Unit& ferry = w.make("ferry", "ferry", 20.0f, 100.0f);
    Unit& tank = w.make("tank", "tank", 60.0f, 40.0f);
    World::move(ferry, 110.0f, 100.0f);
    World::move(tank, 70.0f, 40.0f);
    tick_until([&] { w.sim.tick(); }, "the tank is on its way", 40,
               [&] { return tank.position().x > 60.5f; });
    w.board(tank, ferry);
    w.sim.tick();
    w.run("ferry:Kill()");
    tick_until([&] { w.sim.tick(); }, "the call is over", 12,
               [&] { return tank.command_queue().empty(); });
    CHECK_FALSE(tank.has_unit_state("TransportLoading"));
    CHECK(tank.navigator().busy());
    tick_until([&] { w.sim.tick(); }, "the tank is where it was going", 200,
               [&] { return std::abs(tank.position().x - 70.0f) < 0.75f; });
}

TEST_CASE("A transport its script destroys on a beam up's last tick still takes the unit, and "
          "sets it down as it goes",
          "[air_landing][transport]") {
    Pickup w(6.0f);
    const auto ferry = w.ferry.entity_id();
    w.run("function Plain:OnTransportAttach(cargo) heard = heard .. 'attach; ' end"
          " function Plain:OnStopTransportBeamUp() moho.entity_methods.Destroy(ferry) end");
    w.until("the tank's beam up is over",
            [&] { return w.sim.entity_registry().find(ferry) == nullptr; });
    CHECK(w.heard().find("attach; ") != std::string::npos);
    CHECK_FALSE(w.tank.transport_id());
    CHECK_FALSE(w.tank.is_dying());
}

TEST_CASE("IssueTransportLoad gives the transport the load order too", "[air_landing][transport]") {
    Boarding w;
    Unit& ferry = w.make("ferry", "ferry", 40.0f, 40.0f);
    Unit& tank = w.make("tank", "tank", 50.0f, 40.0f);
    ferry.add_command_cap("RULEUCC_Transport");
    tank.add_command_cap("RULEUCC_CallTransport");
    w.run("IssueTransportLoad({tank}, ferry)");
    REQUIRE(tank.command_queue().size() == 1);
    REQUIRE(ferry.command_queue().size() == 1);
    const auto& load = ferry.command_queue().front();
    CHECK(load.type == osc::sim::CommandType::TransportLoad);
    CHECK(load.target_id == ferry.entity_id());
    CHECK(load.command_id == tank.command_queue().front().command_id);
}

namespace {

osc::sim::UnitCommand wait_at(Boarding& w, const Unit& beacon) {
    osc::sim::UnitCommand wait;
    wait.type = osc::sim::CommandType::WaitForFerry;
    wait.target_id = beacon.entity_id();
    wait.target_pos = beacon.position();
    w.sim.number_command(wait);
    return wait;
}

/// `ferry` given a route of Ferry orders, the first at its beacon; the beacon once it is made.
const Unit& ferry_route(Boarding& w, Unit& ferry, std::initializer_list<std::pair<f32, f32>> legs) {
    ferry.add_command_cap("RULEUCC_Transport");
    for (const auto& [x, z] : legs) {
        osc::sim::UnitCommand leg;
        leg.type = osc::sim::CommandType::Ferry;
        leg.target_pos = {x, 10.0f, z};
        w.sim.number_command(leg);
        ferry.push_command(leg, false);
    }
    w.sim.tick();
    REQUIRE_FALSE(ferry.command_queue().empty());
    const osc::sim::Entity* beacon =
        w.sim.entity_registry().find(ferry.command_queue().front().beacon_id);
    REQUIRE(beacon);
    return static_cast<const Unit&>(*beacon);
}

/// A player's drag of order `command` of `u` onto `target`, or to x, z.
void drag(Boarding& w, const Unit& u, u32 command, f32 x, f32 z, osc::sim::EntityId target = {}) {
    osc::sim::SimCallbackEntry cb;
    cb.func_name = osc::sim::kSetCommandTargetCallback;
    cb.args["Command"] = static_cast<double>(command);
    if (target) {
        cb.args["Target"] = static_cast<double>(target.key());
    } else {
        cb.args["X"] = static_cast<double>(x);
        cb.args["Y"] = 0.0;
        cb.args["Z"] = static_cast<double>(z);
    }
    cb.unit_ids = {u.entity_id()};
    w.sim.submit_callback(cb);
}

bool waits_for_ferry(const Unit& u) {
    return !u.command_queue().empty() &&
           u.command_queue().front().type == osc::sim::CommandType::WaitForFerry;
}

bool picks_up(const Unit& ferry, const Unit& u) {
    const auto& ids = ferry.pickup_ids();
    return std::find(ids.begin(), ids.end(), u.entity_id()) != ids.end();
}

} // namespace

TEST_CASE("A unit sent to a ferry beacon waits for a ferry, its focus the beacon, from its "
          "order's first tick to its end",
          "[air_landing][transport][ferry]") {
    Boarding w;
    const Unit& beacon = w.make("beacon", "beacon", 60.5f, 64.5f);
    Unit& tank = w.make("tank", "tank", 50.5f, 64.5f);
    tank.push_command(wait_at(w, beacon), true);
    w.sim.tick();
    REQUIRE(tank.navigator().busy());
    CHECK(tank.has_unit_state("WaitForFerry"));
    CHECK(tank.focus_entity_id() == beacon.entity_id());
    SECTION("its order cleared") {
        w.run("IssueClearCommands({tank})");
        w.sim.tick();
    }
    SECTION("its beacon gone") {
        w.run("moho.entity_methods.Destroy(beacon)");
        tick_until([&] { w.sim.tick(); }, "its wait ends", 300,
                   [&] { return tank.command_queue().empty(); });
    }
    CHECK_FALSE(tank.has_unit_state("WaitForFerry"));
    CHECK_FALSE(tank.focus_entity_id());
}

TEST_CASE("A unit waiting at a beacon calls the ferry that takes it on its next look, its looks "
          "9 ticks apart from its walk's end, and ends its wait on a look once it is set down",
          "[air_landing][transport][ferry]") {
    Boarding w;
    Unit& ferry = w.make("ferry", "ferry", 64.0f, 124.0f);
    const Unit& beacon = ferry_route(w, ferry, {{60.5f, 64.5f}, {100.5f, 30.5f}});
    Unit& tank = w.make("tank", "tank", 56.5f, 64.5f);
    tank.push_command(wait_at(w, beacon), true);
    int walked = -1;
    int taken = -1;
    int called = -1;
    int aboard = -1;
    int down = -1;
    int ended = -1;
    bool beamed = false;
    for (int t = 0; t < 3000 && ended < 0; ++t) {
        w.sim.tick();
        const bool waiting = waits_for_ferry(tank);
        if (walked < 0 && waiting && tank.command_queue().front().approached) {
            walked = t;
        }
        if (taken < 0 && waiting && tank.command_queue().front().assigned_id) {
            taken = t;
        }
        if (called < 0 && tank.has_unit_state("TransportLoading")) {
            called = t;
        }
        beamed = beamed || tank.has_unit_state("Teleporting");
        if (aboard < 0 && tank.transport_id()) {
            aboard = t;
            CHECK(waiting);
            CHECK(tank.has_unit_state("WaitForFerry"));
        }
        if (aboard >= 0 && down < 0 && !tank.transport_id()) {
            down = t;
        }
        if (down >= 0 && !waiting) {
            ended = t;
        }
    }
    CAPTURE(walked, taken, called, aboard, down);
    REQUIRE(ended >= 0);
    CHECK(walked < taken);
    CHECK(called >= taken);
    CHECK(called - taken < 9);
    CHECK((called - walked) % 9 == 0);
    CHECK(beamed);
    CHECK(ended - down < 9);
    CHECK((ended - aboard) % 9 == 0);
    CHECK_FALSE(tank.has_unit_state("WaitForFerry"));
}

TEST_CASE("A ferry at its beacon takes a unit still walking to its place there, which stops and "
          "calls it, and not one waiting at another beacon",
          "[air_landing][transport][ferry]") {
    Boarding w;
    Unit& ferry = w.make("ferry", "ferry", 60.0f, 40.0f);
    const Unit& beacon = ferry_route(w, ferry, {{60.5f, 40.5f}, {100.5f, 100.5f}});
    for (int t = 0; t < 30; ++t) {
        w.sim.tick();
    }
    const Unit& other = w.make("other", "beacon", 20.5f, 100.5f);
    Unit& a = w.make("a", "tank", 60.5f, 80.5f);
    Unit& b = w.make("b", "tank", 22.5f, 100.5f);
    a.push_command(wait_at(w, beacon), true);
    b.push_command(wait_at(w, other), true);
    tick_until([&] { w.sim.tick(); }, "the ferry takes the walking unit", 40,
               [&] { return picks_up(ferry, a); });
    CHECK_FALSE(picks_up(ferry, b));
    w.sim.tick();
    CHECK(a.position().z > 70.0f);
    CHECK(a.has_unit_state("TransportLoading"));
}

TEST_CASE("A unit whose wait is dragged to another beacon walks there, and is taken by the ferry "
          "of the beacon it was first sent to",
          "[air_landing][transport][ferry]") {
    Boarding w;
    Unit& close_by = w.make("close_by", "ferry", 90.0f, 64.0f);
    const Unit& there = ferry_route(w, close_by, {{90.5f, 64.5f}, {90.5f, 20.5f}});
    Unit& far_off = w.make("far_off", "ferry", 30.0f, 124.0f);
    const Unit& first = ferry_route(w, far_off, {{30.5f, 64.5f}, {30.5f, 20.5f}});
    Unit& tank = w.make("tank", "tank", 60.5f, 64.5f);
    tank.push_command(wait_at(w, first), true);
    w.sim.tick();
    w.sim.tick();
    REQUIRE(tank.navigator().busy());
    drag(w, tank, tank.command_queue().front().command_id, 0.0f, 0.0f, there.entity_id());
    w.sim.tick();
    CHECK(tank.navigator().goal().x > 85.0f);
    bool close_took = false;
    tick_until(
        [&] {
            w.sim.tick();
            close_took = close_took || picks_up(close_by, tank);
        },
        "the far ferry takes the unit", 600, [&] { return picks_up(far_off, tank); });
    CHECK_FALSE(close_took);
}

TEST_CASE("Units of one ferry wait with a formation, dragged to another beacon, walk each to its "
          "place in the formation there",
          "[air_landing][transport][ferry]") {
    Boarding w;
    w.run("function import(path) return { AttackFormation = function() "
          "return { { -5, 0, {}, 0, true }, { 5, 0, {}, 0, true } } end } end "
          "function EntityCategoryContains() return true end");
    const Unit& first = w.make("first", "beacon", 60.5f, 40.5f);
    const Unit& there = w.make("there", "beacon", 60.5f, 100.5f);
    Unit& a = w.make("a", "tank", 40.5f, 60.5f);
    Unit& b = w.make("b", "tank", 80.5f, 60.5f);
    osc::sim::UnitCommand wait = wait_at(w, first);
    wait.formation = "AttackFormation";
    a.push_command(wait, true);
    b.push_command(wait, true);
    const u32 id = wait.command_id;
    w.sim.tick();
    w.sim.tick();
    REQUIRE(a.navigator().busy());
    REQUIRE(b.navigator().busy());
    drag(w, a, id, 0.0f, 0.0f, there.entity_id());
    w.sim.tick();
    const osc::sim::Vector3 ga = a.navigator().goal();
    const osc::sim::Vector3 gb = b.navigator().goal();
    INFO(ga.x << "," << ga.z << " and " << gb.x << "," << gb.z);
    CHECK(std::hypot(ga.x - gb.x, ga.z - gb.z) > 5.0f);
    for (const osc::sim::Vector3& g : {ga, gb}) {
        const f32 off = std::hypot(g.x - there.position().x, g.z - there.position().z);
        CHECK(off > 10.0f);
        CHECK(off < 20.0f);
    }
}

TEST_CASE("An AssistMove's transport flies its last leg to where its order first sent it, or to "
          "where the order is dragged on that leg",
          "[air_landing][transport]") {
    const bool on_leg = GENERATE(false, true);
    CAPTURE(on_leg);
    Boarding w;
    Unit& ferry = w.make("ferry", "ferry", 20.0f, 64.0f);
    ferry.add_command_cap("RULEUCC_Transport");
    Unit& tank = w.make("tank", "tank", 97.5f, 64.5f);
    osc::sim::UnitCommand order;
    order.type = osc::sim::CommandType::AssistMove;
    order.target_pos = {100.5f, 10.0f, 64.5f};
    w.sim.number_command(order);
    tank.push_command(order, true);
    ferry.push_command(order, true);
    const u32 id = order.command_id;
    w.sim.tick();
    if (!on_leg) {
        drag(w, ferry, id, 101.5f, 64.5f);
    }
    tick_until([&] { w.sim.tick(); }, "the transport sets off on its last leg", 60,
               [&] {
                   return !ferry.command_queue().empty() &&
                          ferry.command_queue().front().assist_phase ==
                              osc::sim::AssistPhase::Finishing &&
                          ferry.navigator().busy();
               });
    if (on_leg) {
        drag(w, ferry, id, 101.5f, 64.5f);
    }
    w.sim.tick();
    CHECK(std::abs(ferry.navigator().goal().x - (on_leg ? 101.5f : 100.5f)) < 0.25f);
    CHECK(std::abs(ferry.navigator().goal().z - 64.5f) < 0.25f);
}

TEST_CASE("A unit walking to its transport goes where its order is dragged, and calls the "
          "transport it began with",
          "[air_landing][transport][ferry]") {
    enum class By { Load, Ferry, Transport };
    const By by = GENERATE(By::Load, By::Ferry, By::Transport);
    CAPTURE(static_cast<int>(by));
    Boarding w;
    Unit& ferry = w.make("ferry", "ferry", 64.0f, 64.0f);
    ferry.add_command_cap("RULEUCC_Transport");
    Unit& other = w.make("other", "ferry", 64.0f, 110.0f);
    other.add_command_cap("RULEUCC_Transport");
    Unit& a = w.make("a", "tank", 24.5f, 64.5f);
    osc::sim::EntityId to;
    osc::sim::Vector3 point{40.5f, 0.0f, 30.5f};
    u32 id = 0;
    if (by == By::Ferry) {
        Unit& b = w.make("b", "tank", 104.5f, 64.5f);
        const Unit& beacon = ferry_route(w, ferry, {{64.5f, 64.5f}, {64.5f, 20.5f}});
        to = ferry_route(w, other, {{64.5f, 110.5f}, {100.5f, 110.5f}}).entity_id();
        const osc::sim::UnitCommand wait = wait_at(w, beacon);
        a.push_command(wait, true);
        b.push_command(wait, true);
        id = wait.command_id;
    } else if (by == By::Load) {
        Unit& b = w.make("b", "tank", 104.5f, 64.5f);
        w.board(a, ferry);
        b.push_command(a.command_queue().front(), true);
        id = a.command_queue().front().command_id;
        to = other.entity_id();
    } else {
        osc::sim::UnitCommand order;
        order.type = osc::sim::CommandType::AssistMove;
        order.target_pos = {120.5f, 10.0f, 64.5f};
        w.sim.number_command(order);
        a.push_command(order, true);
        w.make("c", "tank", 24.5f, 84.5f).push_command(order, true);
        ferry.push_command(order, true);
        id = order.command_id;
    }
    tick_until([&] { w.sim.tick(); }, "the unit walks to its transport", 300,
               [&] {
                   return !a.command_queue().empty() && a.command_queue().front().reached &&
                          a.has_unit_state("WaitingForTransport") && a.navigator().busy() &&
                          std::abs(a.position().x - 64.0f) > 10.0f;
               });
    drag(w, a, id, point.x, point.z, to);
    w.sim.tick();
    if (const osc::sim::Entity* there = to ? w.sim.entity_registry().find(to) : nullptr) {
        point = there->position();
    }
    CHECK(std::hypot(a.navigator().goal().x - point.x, a.navigator().goal().z - point.z) < 2.0f);
    if (to) {
        CHECK(a.command_queue().front().target_id == to);
    }
    CHECK(a.awaited_transport() == ferry.entity_id());
    CHECK(picks_up(ferry, a));
    CHECK(a.has_unit_state("WaitingForTransport"));
    CHECK_FALSE(other.pickup_running());
    if (by != By::Transport) {
        tick_until([&] { w.sim.tick(); }, "the call ends with its transport's load", 800,
                   [&] { return a.command_queue().empty(); });
        CHECK_FALSE(a.transport_id());
    }
}
