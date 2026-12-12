// A flier meeting the ground (CUnitMotion::HandleGroundCollision).

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/flight_math.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

using Catch::Approx;
using osc::f32;
using osc::sim::Unit;
using osc::test::tick_until;

namespace {

struct World {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    explicit World(bool faf, f32 water = 0.0f) {
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 3;
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        std::vector<osc::u16> heights(static_cast<size_t>(129) * 129, 1280);
        osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), water, water > 0.0f));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_game_setup(game);
        sim.set_faf_exe(faf);
        lua_State* L = state.raw();
        const std::string hover = " Air = {CanFly = true, MaxAirspeed = 10, StartTurnDistance = 5,";
        for (const std::string& bp : {
                 "{BlueprintId = 'skimmer', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeY = 2, SizeZ = 2,"
                 " CollisionOffsetY = -1, Footprint = {SizeX = 2, SizeZ = 2}," +
                     hover +
                     " AutoLandTime = 0},"
                     " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 10, Elevation = 0.5}}",
                 "{BlueprintId = 'deep', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1, SizeY = 1, SizeZ = 1,"
                 " CollisionOffsetY = -5, Footprint = {SizeX = 1, SizeZ = 1}," +
                     hover +
                     " AutoLandTime = 0},"
                     " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 10, Elevation = 3}}",
                 "{BlueprintId = 'wide', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeY = 1, SizeZ = 1,"
                 " CollisionOffsetY = -5, Footprint = {SizeX = 2, SizeZ = 1}," +
                     hover +
                     " AutoLandTime = 0},"
                     " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 10, Elevation = 3}}",
                 "{BlueprintId = 'lander', Categories = {'AIR', 'MOBILE', 'CANLANDONWATER'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeY = 2, SizeZ = 2,"
                 " CollisionOffsetY = -1, Footprint = {SizeX = 2, SizeZ = 2}," +
                     hover +
                     " AutoLandTime = 1},"
                     " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 10, Elevation = 10}}",
                 "{BlueprintId = 'ball', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1, SizeY = 1, SizeZ = 1,"
                 " Footprint = {SizeX = 1, SizeZ = 1}," +
                     hover +
                     " AutoLandTime = 1},"
                     " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 10, Elevation = 10,"
                     " GroundCollisionOffset = 1.6}}",
                 "{BlueprintId = 'flatball', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1, SizeY = 1, SizeZ = 1,"
                 " Footprint = {SizeX = 1, SizeZ = 1}," +
                     hover +
                     " AutoLandTime = 1},"
                     " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 10, Elevation = 10}}",
             }) {
            REQUIRE(state.do_string("return " + bp).ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        }
        store.expose_to_lua(L);
        REQUIRE(state
                    .do_string(R"(
                        told = {}
                        Flier = setmetatable({}, {__index = moho.unit_methods})
                        Flier.__index = Flier
                        function Flier:OnKilled() end
                        function Flier:OnLayerChange(new, old)
                            table.insert(told, new .. ' ' .. old)
                        end
                    )")
                    .ok());
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        for (const char* id : {"skimmer", "deep", "wide", "lander", "ball", "flatball"}) {
            lua_pushstring(L, id);
            lua_getglobal(L, "Flier");
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0);
    }

    Unit& make(const char* bp, f32 x, f32 z) {
        REQUIRE(state
                    .do_string("made = CreateUnit('" + std::string(bp) + "', 1, " +
                               std::to_string(x) + ", 10, " + std::to_string(z) + ") told = {}")
                    .ok());
        Unit* found = nullptr;
        sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
            auto& u = static_cast<Unit&>(e);
            if (u.blueprint_id() == bp) {
                found = &u;
            }
        });
        REQUIRE(found);
        lua_settop(state.raw(), 0);
        return *found;
    }

    std::string told() {
        REQUIRE(state.do_string("told_text = table.concat(told, ', ')").ok());
        lua_getglobal(state.raw(), "told_text");
        std::string out = lua_tostring(state.raw(), -1);
        lua_pop(state.raw(), 1);
        return out;
    }

    f32 height(const Unit& u) const { return u.position().y - 10.0f; }
};

osc::sim::PhysBody falling_body() {
    osc::sim::PhysBody body;
    body.mass.mass = 2.0f;
    body.centre = {0.0f, 1.0f, 0.0f};
    body.velocity = {0.0f, -1.0f, 0.0f};
    return body;
}

} // namespace

TEST_CASE("ApplyGroundCollisionResponse: a point under the ground and moving down lifts the body "
          "by its depth, slows it and turns it; one moving up is left alone",
          "[air_ground]") {
    const osc::sim::GroundContact under{{1.0f, 0.75f, 0.0f}, 1.0f};
    SECTION("moving down") {
        osc::sim::PhysBody body = falling_body();
        osc::sim::ground_response(body, &under, 1);
        CHECK(body.centre.y == 1.25f);
        CHECK(body.velocity.x == 0.0f);
        CHECK(body.velocity.y == Approx(-0.45f));
        CHECK(body.impulse.z == Approx(0.9f));
    }
    SECTION("moving up") {
        osc::sim::PhysBody body = falling_body();
        body.velocity.y = 1.0f;
        osc::sim::ground_response(body, &under, 1);
        CHECK(body.centre.y == 1.0f);
        CHECK(body.velocity.y == 1.0f);
        CHECK(body.impulse.z == 0.0f);
    }
    SECTION("its turn lifting the point") {
        osc::sim::PhysBody body = falling_body();
        body.velocity.y = -0.5f;
        body.impulse = {0.0f, 0.0f, 1.0f};
        osc::sim::ground_response(body, &under, 1);
        CHECK(body.centre.y == 1.0f);
        CHECK(body.velocity.y == -0.5f);
    }
}

TEST_CASE("On retail's data a flier whose box hangs below its height rests on the box; on FAF's "
          "it flies at its height",
          "[air_ground]") {
    const bool faf = GENERATE(false, true);
    World w(faf);
    Unit& u = w.make("skimmer", 40.0f, 40.0f);
    for (int i = 0; i < 100; ++i) {
        w.sim.tick();
    }
    INFO("faf " << faf);
    CHECK(w.height(u) == Approx(faf ? 0.5f : 1.0f).margin(0.02f));
}

TEST_CASE("The ground is looked for only within twice the flier's larger size across of it",
          "[air_ground]") {
    const bool wide = GENERATE(false, true);
    World w(false);
    Unit& u = w.make(wide ? "wide" : "deep", 40.0f, 40.0f);
    f32 low = 1e9f;
    for (int i = 0; i < 100; ++i) {
        w.sim.tick();
        if (i >= 50) {
            low = std::min(low, w.height(u));
        }
    }
    INFO("wide " << wide);
    if (wide) {
        CHECK(low > 3.8f);
    } else {
        CHECK(low == Approx(3.0f).margin(0.05f));
    }
}

TEST_CASE("On retail's data a landing flier whose box touches down takes the land's layer then "
          "and lands the next tick on its box; on FAF's it comes down to its height",
          "[air_ground]") {
    const bool faf = GENERATE(false, true);
    World w(faf);
    Unit& u = w.make("lander", 40.0f, 40.0f);
    int down = -1;
    f32 was = u.position().y;
    f32 drop = 0.0f;
    osc::sim::Vector3 told_velocity{1.0f, 1.0f, 1.0f};
    tick_until([&] { w.sim.tick(); }, "the flier lands", 400,
               [&] {
                   if (down < 0 && u.layer() == "Land") {
                       down = static_cast<int>(w.sim.tick_count());
                       drop = was - u.position().y;
                       told_velocity = u.tick_velocity();
                   }
                   was = u.position().y;
                   return u.vert_event() == "Bottom";
               });
    INFO("faf " << faf);
    CHECK(told_velocity.x == 0.0f);
    CHECK(told_velocity.y == 0.0f);
    CHECK(told_velocity.z == 0.0f);
    if (!faf) {
        CHECK(drop > 0.0f);
    }
    CHECK(u.layer() == "Land");
    CHECK(w.told() == "Land Air");
    CHECK_FALSE(u.has_unit_state("MovingDown"));
    CHECK_FALSE(u.idle_landing().descending);
    CHECK(w.height(u) == Approx(faf ? 0.05f : 1.0f).margin(0.05f));
    CHECK(static_cast<int>(w.sim.tick_count()) - down == (faf ? 0 : 1));
    const f32 rest = u.position().y;
    for (int i = 0; i < 10; ++i) {
        w.sim.tick();
    }
    CHECK(u.position().y == rest);
}

TEST_CASE("On retail's data a flier that can't fly in water and lands on it touches down when its "
          "box meets the water",
          "[air_ground]") {
    const bool faf = GENERATE(false, true);
    World w(faf, 20.0f);
    Unit& u = w.make("lander", 40.0f, 40.0f);
    tick_until([&] { w.sim.tick(); }, "the flier lands", 400,
               [&] { return u.vert_event() == "Bottom"; });
    INFO("faf " << faf);
    CHECK(u.layer() == "Water");
    const f32 over = u.position().y - 20.0f;
    if (faf) {
        CHECK(over < 0.1f);
    } else {
        CHECK(over > 0.9f);
        CHECK(over <= 1.0f);
    }
}

TEST_CASE("A sphere touches the ground within its radius less GroundCollisionOffset",
          "[air_ground]") {
    const bool offset = GENERATE(false, true);
    World w(false);
    Unit& u = w.make(offset ? "ball" : "flatball", 40.0f, 40.0f);
    REQUIRE(w.state.do_string("made:SetCollisionShape('Sphere', 0, 0, 0, 1.6)").ok());
    tick_until([&] { w.sim.tick(); }, "the flier lands", 400,
               [&] { return u.vert_event() == "Bottom"; });
    INFO("offset " << offset);
    CHECK(u.layer() == "Land");
    if (offset) {
        CHECK(w.height(u) < 0.1f);
    } else {
        CHECK(w.height(u) > 1.4f);
        CHECK(w.height(u) <= 1.6f);
    }
}

TEST_CASE("On retail's data a flier killed with its box on the ground is held up on its death "
          "tick; on FAF's it falls",
          "[air_ground]") {
    const bool faf = GENERATE(false, true);
    World w(faf);
    Unit& u = w.make("skimmer", 40.0f, 40.0f);
    for (int i = 0; i < 100; ++i) {
        w.sim.tick();
    }
    const f32 was = u.position().y;
    REQUIRE(w.state.do_string("made:Kill()").ok());
    w.sim.tick();
    REQUIRE(u.motion_state() == Unit::MotionState::Ballistic);
    INFO("faf " << faf);
    CHECK(was - u.position().y == Approx(faf ? 0.0245f : 0.0f).margin(0.004f));
}
