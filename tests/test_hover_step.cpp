#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "blueprints/footprint.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/flight_math.hpp"
#include "sim/path_spline.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using osc::f32;
using osc::u32;
using osc::sim::CommandType;
using osc::sim::Quaternion;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::sim::Vector3;
namespace oc = osc::blueprints::occupancy;

namespace {

constexpr u32 kMap = 128;
constexpr f32 kPi = 3.14159265358979f;

struct World {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    explicit World(bool slope) {
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 3;
        osc::blueprints::NamedFootprint land;
        land.name = "Vehicle1x1";
        land.size_x = 1;
        land.size_z = 1;
        land.caps = oc::kLand;
        land.max_water_depth = 0.05f;
        land.max_slope = 0.75f;
        store.add_footprint_class(land);
        osc::blueprints::NamedFootprint water_land = land;
        water_land.name = "WaterLand1x1";
        water_land.caps = oc::kLand | oc::kWater;
        water_land.max_water_depth = 1000.0f;
        store.add_footprint_class(water_land);
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        std::vector<osc::u16> heights(static_cast<size_t>(kMap + 1) * (kMap + 1), 1280);
        for (u32 z = 0; slope && z <= kMap; ++z) {
            for (u32 x = 0; x <= kMap; ++x) {
                heights[(static_cast<size_t>(z) * (kMap + 1)) + x] =
                    static_cast<osc::u16>(1280 + (13 * x) + (7 * z));
            }
        }
        osc::map::Heightmap hm(kMap, kMap, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.build_spatial_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");
        sim.set_game_setup(game);
        sim.set_moho_pathing(true);
        lua_State* L = state.raw();
        for (const char* bp : {
                 "{BlueprintId = 'hover', Categories = {'LAND', 'MOBILE', 'HOVER'},"
                 " Defense = {MaxHealth = 100}, SizeX = 0.6, SizeY = 0.5, SizeZ = 0.8,"
                 " Footprint = {SizeX = 1, SizeZ = 1},"
                 " Physics = {MotionType = 'RULEUMT_Hover', MaxSpeed = 2, MaxAcceleration = 2,"
                 "  MaxBrake = 2, TurnRate = 180, TurnFacingRate = 30, TurnRadius = 0,"
                 "  Elevation = 0.25}}",
                 "{BlueprintId = 'leaner', Categories = {'LAND', 'MOBILE', 'HOVER'},"
                 " Defense = {MaxHealth = 100}, SizeX = 0.6, SizeY = 0.5, SizeZ = 0.8,"
                 " Footprint = {SizeX = 1, SizeZ = 1},"
                 " Physics = {MotionType = 'RULEUMT_Hover', MaxSpeed = 2, MaxAcceleration = 2,"
                 "  MaxBrake = 2, TurnRate = 180, TurnFacingRate = 30, TurnRadius = 0,"
                 "  Elevation = 0.25, BankingSlope = 1}}",
                 "{BlueprintId = 'walker', Categories = {'LAND', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 0.6, SizeY = 0.5, SizeZ = 0.8,"
                 " Footprint = {SizeX = 1, SizeZ = 1},"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 2, MaxAcceleration = 2,"
                 "  MaxBrake = 2, TurnRate = 180, TurnRadius = 0}}",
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
        for (const char* id : {"hover", "leaner", "walker"}) {
            lua_pushstring(L, id);
            lua_getglobal(L, "Plain");
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0);
    }

    Unit& make(const char* bp, f32 x, f32 z, int army = 1, const char* name = "made") {
        REQUIRE(state
                    .do_string(std::string(name) + " = CreateUnit('" + bp + "', " +
                               std::to_string(army) + ", " + std::to_string(x) + ", 10, " +
                               std::to_string(z) + ")")
                    .ok());
        Unit* found = nullptr;
        sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
            auto& u = static_cast<Unit&>(e);
            if (u.blueprint_id() == bp && u.position().x == x && u.position().z == z) {
                found = &u;
            }
        });
        REQUIRE(found);
        lua_settop(state.raw(), 0);
        return *found;
    }

    void move(Unit& u, f32 x, f32 z, bool clear = true) {
        UnitCommand cmd;
        cmd.type = CommandType::Move;
        cmd.target_pos = {x, 10.0f, z};
        sim.route_command({u.entity_id()}, cmd, clear);
    }

    Vector3 lua_velocity(const char* name = "made") {
        lua_State* L = state.raw();
        REQUIRE(state.do_string(std::string("vx, vy, vz = ") + name + ":GetVelocity()").ok());
        Vector3 v;
        lua_getglobal(L, "vx");
        v.x = static_cast<f32>(lua_tonumber(L, -1));
        lua_getglobal(L, "vy");
        v.y = static_cast<f32>(lua_tonumber(L, -1));
        lua_getglobal(L, "vz");
        v.z = static_cast<f32>(lua_tonumber(L, -1));
        lua_settop(L, 0);
        return v;
    }
};

bool same(const Quaternion& a, const Quaternion& b) {
    return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w;
}

f32 yaw_deg(const Unit& u) {
    return osc::sim::quat_yaw(u.orientation()) * 180.0f / kPi;
}

Quaternion moho_turn(const Quaternion& q, const Vector3& at, const Vector3& aim, f32 rate) {
    f32 fx = ((q.x * q.z) + (q.w * q.y)) * 2.0f;
    f32 fz = -(1.0f - (((q.x * q.x) + (q.y * q.y)) * 2.0f));
    const f32 inv = 1.0f / std::sqrt(fx * fx + fz * fz);
    fx *= inv;
    fz *= inv;
    f32 hx = 0.0f;
    f32 hz = 0.0f;
    osc::sim::path::rotate_toward(rate, fx, fz, aim.x - at.x, -(aim.z - at.z), hx, hz);
    const f32 rows[3][3] = {{-hz, 0.0f, -hx}, {0.0f, 1.0f, 0.0f}, {hx, 0.0f, -hz}};
    return osc::sim::matrix_to_quat_moho(rows);
}

f32 wrap_deg(f32 deg) {
    while (deg > 180.0f) {
        deg -= 360.0f;
    }
    while (deg <= -180.0f) {
        deg += 360.0f;
    }
    return deg;
}

} // namespace

TEST_CASE("A unit standing on a slope is tilted to the ground once in its first tick",
          "[hover-step]") {
    const char* bp = GENERATE("hover", "walker");
    CAPTURE(bp);
    World w(true);
    Unit& u = w.make(bp, 60.5f, 60.5f);
    const Quaternion before = u.orientation();
    const Unit::GroundStance once =
        u.ground_stance(w.sim.terrain(), u.position().x, u.position().z, before, false);
    w.sim.tick();
    CHECK(same(u.orientation(), osc::sim::quat_normalized_moho(once.orientation)));
}

TEST_CASE("A hover on its path turns its body at its TurnFacingRate toward the path's way",
          "[hover-step]") {
    World w(false);
    Unit& h = w.make("hover", 30.5f, 60.5f);
    w.move(h, 90.5f, 60.5f);
    f32 last = yaw_deg(h);
    f32 most = 0.0f;
    for (int t = 0; t < 60; ++t) {
        w.sim.tick();
        const f32 now = yaw_deg(h);
        most = std::max(most, std::abs(wrap_deg(now - last)));
        last = now;
    }
    CHECK(most <= 3.0f + 1e-3f);
    CHECK(std::abs(wrap_deg(last - 90.0f)) < 1.0f);
}

TEST_CASE("A hover on its path faces its slaved weapon's target as it goes", "[hover-step]") {
    World w(false);
    Unit& h = w.make("hover", 30.5f, 60.5f);
    h.set_orientation(osc::sim::euler_to_quat(kPi * 0.5f, 0.0f, 0.0f));
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 40.0f;
    gun->slaved_to_body = true;
    gun->slaved_arc_range = 30.0f;
    h.add_weapon(std::move(gun));
    const Unit& foe = w.make("walker", 40.5f, 75.5f, 2, "foe");
    h.weapons().front()->set_target_entity(foe.entity_id());
    w.move(h, 70.5f, 60.5f);
    for (int t = 0; t < 40; ++t) {
        w.sim.tick();
    }
    REQUIRE(h.position().x > 31.5f);
    REQUIRE(h.weapons().front()->target_entity_id == foe.entity_id());
    const f32 bearing =
        std::atan2(foe.position().x - h.position().x, foe.position().z - h.position().z) * 180.0f /
        kPi;
    CHECK(std::abs(wrap_deg(yaw_deg(h) - bearing)) < 6.0f);
}

TEST_CASE("GetVelocity gives a moving unit's motion a tick as it is, its ground snap left out",
          "[hover-step]") {
    const char* bp = GENERATE("hover", "walker");
    CAPTURE(bp);
    World w(true);
    Unit& u = w.make(bp, 30.5f, 60.5f);
    w.move(u, 90.5f, 70.5f);
    for (int t = 0; t < 30; ++t) {
        w.sim.tick();
        CAPTURE(t);
        const Vector3 lua = w.lua_velocity();
        const Vector3& motion = u.motion_velocity();
        CHECK(lua.x == motion.x);
        CHECK(lua.y == motion.y);
        CHECK(lua.z == motion.z);
    }
}

TEST_CASE("A unit killed on the move keeps its motion's last velocity as it dies", "[hover-step]") {
    World w(true);
    Unit& u = w.make("walker", 30.5f, 60.5f);
    REQUIRE(w.state.do_string("function Plain:OnKilled() end").ok());
    w.move(u, 90.5f, 70.5f);
    for (int t = 0; t < 20; ++t) {
        w.sim.tick();
    }
    const Vector3 last = u.motion_velocity();
    REQUIRE(last.x > 0.1f);
    w.sim.kill_unit(u, "");
    for (int t = 0; t < 3; ++t) {
        w.sim.tick();
        CAPTURE(t);
        REQUIRE(u.is_dying());
        const Vector3 lua = w.lua_velocity();
        CHECK(lua.x == last.x);
        CHECK(lua.y == last.y);
        CHECK(lua.z == last.z);
    }
}

TEST_CASE("A dying hover goes on drawing its wobble every fifth tick", "[hover-step]") {
    World w(false);
    w.sim.set_moho_random(true);
    Unit& h = w.make("hover", 30.5f, 60.5f);
    REQUIRE(w.state.do_string("function Plain:OnKilled() end").ok());
    w.sim.kill_unit(h, "");
    const auto drawn = w.sim.random().words_drawn();
    for (int t = 0; t < 10; ++t) {
        w.sim.tick();
    }
    REQUIRE(h.is_dying());
    CHECK(w.sim.random().words_drawn() - drawn == 4);
}

TEST_CASE("A stopped unit turns to its slaved weapon's target as Moho's steering turns it",
          "[hover-step]") {
    const char* bp = GENERATE("hover", "walker");
    CAPTURE(bp);
    World w(true);
    Unit& u = w.make(bp, 30.5f, 60.5f);
    u.set_orientation(osc::sim::euler_to_quat(kPi * 0.5f, 0.0f, 0.0f));
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 40.0f;
    gun->slaved_to_body = true;
    gun->slaved_arc_range = 30.0f;
    u.add_weapon(std::move(gun));
    for (int t = 0; t < 3; ++t) {
        w.sim.tick();
    }
    const Unit& foe = w.make("walker", 30.5f, 75.5f, 2, "foe");
    u.weapons().front()->set_target_entity(foe.entity_id());
    const f32 degrees = std::string(bp) == "hover" ? 30.0f : 180.0f;
    int turns = 0;
    for (int t = 0; t < 40; ++t) {
        const Quaternion was = u.orientation();
        const Vector3 at = u.position();
        const f32 yaw = yaw_deg(u);
        w.sim.tick();
        if (std::abs(wrap_deg(yaw_deg(u) - yaw)) < 0.5f) {
            continue;
        }
        ++turns;
        CAPTURE(t);
        const Quaternion turned = moho_turn(was, at, foe.position(), degrees * 0.0017453292f);
        const Unit::GroundStance stance =
            u.ground_stance(w.sim.terrain(), at.x, at.z, turned, false);
        CHECK(same(u.orientation(), osc::sim::quat_normalized_moho(stance.orientation)));
    }
    CHECK(turns >= (std::string(bp) == "hover" ? 20 : 4));
}

TEST_CASE("A unit killed on the move has its motion stop as it dies", "[hover-step]") {
    const char* bp = GENERATE("hover", "walker");
    CAPTURE(bp);
    World w(true);
    Unit& u = w.make(bp, 30.5f, 60.5f);
    REQUIRE(w.state
                .do_string("events = {} function Plain:OnKilled() end"
                           " function Plain:OnMotionHorzEventChange(new, old)"
                           " table.insert(events, new) end")
                .ok());
    w.move(u, 90.5f, 70.5f);
    for (int t = 0; t < 20; ++t) {
        w.sim.tick();
    }
    REQUIRE(u.motion_velocity().x > 0.1f);
    w.sim.kill_unit(u, "");
    REQUIRE(w.state.do_string("events = {}").ok());
    for (int t = 0; t < 3; ++t) {
        w.sim.tick();
    }
    REQUIRE(u.is_dying());
    lua_State* L = w.state.raw();
    REQUIRE(w.state.do_string("n = table.getn(events) first = events[1]").ok());
    lua_getglobal(L, "n");
    CHECK(lua_tonumber(L, -1) == 1);
    lua_getglobal(L, "first");
    CHECK(std::string(lua_isstring(L, -1) ? lua_tostring(L, -1) : "") == "Stopped");
    lua_settop(L, 0);
}

TEST_CASE("A hover pushed back off a step it won't fit leans away from the step", "[hover-step]") {
    World w(false);
    Unit& h = w.make("leaner", 30.5f, 60.5f);
    w.move(h, 90.5f, 60.5f);
    for (int t = 0; t < 40; ++t) {
        w.sim.tick();
    }
    REQUIRE(h.motion_velocity().x > 0.15f);
    osc::sim::GroundOccupant wall;
    wall.caps = oc::kLand | oc::kWater;
    const auto front = static_cast<osc::i32>(h.position().x) + 1;
    wall.rects = {{front, 50, front + 4, 72}};
    w.sim.occupy_ground(osc::sim::EntityId::of(9999, 1), wall);
    bool pushed = false;
    for (int t = 0; t < 20 && !pushed; ++t) {
        w.sim.tick();
        pushed = h.motion_velocity().x < 0.0f;
    }
    REQUIRE(pushed);
    const f32 lean = osc::sim::quat_rotate(h.orientation(), {0.0f, 1.0f, 0.0f}).x;
    CHECK(lean < -0.005f);
    CHECK(lean > -0.12f);
}

TEST_CASE("A dead unit's rotation is normalized again every tick it isn't stunned",
          "[hover-step]") {
    const bool stunned = GENERATE(false, true);
    CAPTURE(stunned);
    World w(true);
    REQUIRE(w.state.do_string("function Plain:OnKilled() end").ok());
    Unit& u = w.make("walker", 60.5f, 60.5f);
    w.sim.tick();
    Quaternion q = u.orientation();
    for (int i = 1; i < 1000 && same(osc::sim::quat_normalized_moho(q), q); ++i) {
        q = osc::sim::euler_to_quat(0.01f * static_cast<f32>(i), 0.2f, 0.1f);
    }
    REQUIRE_FALSE(same(osc::sim::quat_normalized_moho(q), q));
    u.set_orientation(q);
    w.sim.kill_unit(u, "");
    if (stunned) {
        u.set_stunned(0.4);
    }
    for (int t = 0; t < 8; ++t) {
        w.sim.tick();
        CAPTURE(t);
        REQUIRE(u.is_dying());
        if (!stunned || t >= 3) {
            q = osc::sim::quat_normalized_moho(q);
        }
        CHECK(same(u.orientation(), q));
    }
}

TEST_CASE("A unit killed on the tick it is set down is put on the ground, once", "[hover-step]") {
    World w(true);
    REQUIRE(w.state.do_string("function Plain:OnKilled() end").ok());
    Unit& u = w.make("walker", 60.5f, 60.5f);
    w.sim.tick();
    REQUIRE_FALSE(u.surface_collision());
    const Vector3 at = u.position();
    u.set_position({at.x, at.y + 3.0f, at.z});
    u.set_surface_collision(true);
    w.sim.kill_unit(u, "");
    w.sim.tick();
    CHECK(u.position().y == at.y);
    CHECK_FALSE(u.surface_collision());
    u.set_position({at.x, at.y + 3.0f, at.z});
    w.sim.tick();
    CHECK(u.position().y == at.y + 3.0f);
}
