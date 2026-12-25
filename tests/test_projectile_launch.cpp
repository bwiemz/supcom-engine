// A projectile a script makes is launched as its blueprint says, as Moho's (faf-re Entity.cpp's
// CreateProjectile and CreateProjectileAtBone, RProjectileBlueprint.cpp): an offset or direction
// the script leaves nil is the blueprint's Position or Direction, spread by its range, and it
// leaves at InitialSpeed spread by InitialSpeedRange. Retail's death sparks and debris fly up.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/flight_math.hpp"
#include "sim/projectile.hpp"
#include "sim/sim_random.hpp"
#include "sim/sim_state.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <bit>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

using Catch::Approx;
using osc::f32;
using osc::sim::Projectile;

namespace {

/// A sim on flat ground at 10 with one army's tank at (20, 20), and projectile blueprints
struct Launch {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    Launch() {
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        std::vector<osc::u16> heights(static_cast<size_t>(65) * 65, 1280);
        osc::map::Heightmap hm(64, 64, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.add_army("ARMY_1", "ARMY_1");
        lua_State* L = state.raw();
        const auto add = [&](osc::blueprints::BlueprintType type, const char* bp) {
            REQUIRE(state.do_string(std::string("return ") + bp).ok());
            store.register_blueprint(L, type, lua_gettop(L));
            lua_pop(L, 1);
        };
        add(osc::blueprints::BlueprintType::Unit,
            "{BlueprintId = 'tank', Categories = {'LAND', 'MOBILE'}, Defense = {MaxHealth = 100},"
            " SizeX = 1, SizeZ = 1, Physics = {MotionType = 'RULEUMT_Land'}}");
        // As retail's DestructionSpark01, raised as its teleport effects are
        add(osc::blueprints::BlueprintType::Projectile,
            "{BlueprintId = '/spark', Physics = {DirectionX = 0, DirectionXRange = 2,"
            " DirectionY = 1.2, DirectionYRange = 0.6, DirectionZ = 0, DirectionZRange = 2,"
            " InitialSpeed = 5, InitialSpeedRange = 5, PositionY = 3, PositionYRange = 0.5}}");
        // As DebrisBoneAttachHigh01
        add(osc::blueprints::BlueprintType::Projectile,
            "{BlueprintId = '/debris', Physics = {DirectionXRange = 0.4, DirectionY = 1,"
            " DirectionZRange = 0.4, InitialSpeed = 6.5, InitialSpeedRange = 3}}");
        // No direction: Moho's default, up and 1.5 either way across
        add(osc::blueprints::BlueprintType::Projectile,
            "{BlueprintId = '/plain', Physics = {InitialSpeed = 4}}");
        // None at all, and no spread
        add(osc::blueprints::BlueprintType::Projectile,
            "{BlueprintId = '/still', Physics = {DirectionY = 0, DirectionXRange = 0,"
            " DirectionZRange = 0, InitialSpeed = 4}}");
        // As UEFNukeEffect03
        add(osc::blueprints::BlueprintType::Projectile,
            "{BlueprintId = '/spinner', Physics = {CollideEntity = false, CollideSurface = false,"
            " InitialSpeed = 0, Lifetime = 33, UseGravity = false, VelocityAlign = true}}");
        add(osc::blueprints::BlueprintType::Projectile,
            "{BlueprintId = '/homing', Physics = {TrackTarget = true, DirectionY = 0,"
            " DirectionXRange = 0, DirectionZRange = 0, InitialSpeed = 50}}");
        add(osc::blueprints::BlueprintType::Projectile,
            "{BlueprintId = '/speedless', Physics = {UseGravity = false}}");
        store.expose_to_lua(L);
        REQUIRE(state
                    .do_string("Plain = setmetatable({}, {__index = moho.unit_methods})"
                               " Plain.__index = Plain EM = moho.entity_methods")
                    .ok());
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        lua_pushstring(L, "tank");
        lua_getglobal(L, "Plain");
        lua_rawset(L, -3);
        lua_rawset(L, LUA_REGISTRYINDEX);
        REQUIRE(state.do_string("tank = CreateUnit('tank', 1, 20, 10, 20)").ok());
    }

    /// The projectile `call` (Lua, with `tank`) makes
    Projectile& shot(const std::string& call) {
        const auto made = state.do_string("shot = " + call);
        INFO((made.ok() ? std::string() : made.error().message));
        REQUIRE(made.ok());
        lua_State* L = state.raw();
        lua_getglobal(L, "shot");
        lua_pushstring(L, "_c_object");
        lua_rawget(L, -2);
        auto* p = static_cast<Projectile*>(lua_touserdata(L, -1));
        lua_settop(L, 0);
        REQUIRE(p);
        return *p;
    }
};

f32 length(const osc::sim::Vector3& v) {
    return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
}

} // namespace

TEST_CASE("A projectile made with no direction leaves by its blueprint's, spread",
          "[projectile][launch]") {
    Launch w;
    bool left = false;
    bool right = false;
    for (int i = 0; i < 60; ++i) {
        const Projectile& p = w.shot("EM.CreateProjectile(tank, '/spark', 0, 0, 0, nil, nil, nil)");
        // Up (DirectionY 1.2 +- 0.6), out either way (DirectionX +- 2), at 5 +- 5
        REQUIRE(p.velocity.y > 0.0f);
        REQUIRE(length(p.velocity) <= 10.0f + 1e-3f);
        left = left || p.velocity.x < 0.0f;
        right = right || p.velocity.x > 0.0f;
        // The offset given, 0
        CHECK(p.position().y == Approx(10.0f));
    }
    CHECK(left);
    CHECK(right);
}

TEST_CASE("A projectile made with no offset sits at its blueprint's Position, spread",
          "[projectile][launch]") {
    Launch w;
    for (int i = 0; i < 20; ++i) {
        // Retail's quantum warhead effect is made so, with the blueprint alone
        const Projectile& p = w.shot("EM.CreateProjectile(tank, '/spark')");
        CHECK(p.position().x == Approx(20.0f));
        CHECK(p.position().y >= 12.5f - 1e-4f);
        CHECK(p.position().y <= 13.5f + 1e-4f);
    }
}

TEST_CASE("A direction a script gives points the projectile, at its spread InitialSpeed",
          "[projectile][launch]") {
    Launch w;
    const Projectile& p = w.shot("EM.CreateProjectile(tank, '/spark', 0, 0, 0, 2, 0, 0)");
    CHECK(p.velocity.x >= 0.0f);
    CHECK(p.velocity.x <= 10.0f + 1e-3f);
    CHECK(p.velocity.y == Approx(0.0f).margin(1e-5));
    CHECK(p.velocity.z == Approx(0.0f).margin(1e-5));
    // None in its blueprint: Moho's default, up and spread across
    const Projectile& plain = w.shot("EM.CreateProjectile(tank, '/plain', 0, 0, 0, nil, nil, nil)");
    CHECK(plain.velocity.y > 0.0f);
    CHECK(length(plain.velocity) == Approx(4.0f));
    // One that comes to nothing faces as the identity does, and leaves along +z
    const Projectile& still = w.shot("EM.CreateProjectile(tank, '/still', 0, 0, 0, nil, nil, nil)");
    CHECK(still.velocity.x == Approx(0.0f).margin(1e-5));
    CHECK(still.velocity.y == Approx(0.0f).margin(1e-5));
    CHECK(still.velocity.z == Approx(4.0f));
    const Projectile& zero = w.shot("EM.CreateProjectile(tank, '/plain', 0, 0, 0, 0, 0, 0)");
    CHECK(zero.velocity.z == Approx(4.0f));
    // And one with no blueprint (Moho's "Invalid blueprint") isn't launched
    const Projectile& none = w.shot("EM.CreateProjectile(tank, '/none', 0, 0, 0, nil, nil, nil)");
    CHECK(length(none.velocity) == Approx(0.0f));
}

TEST_CASE("A projectile made at a bone leaves by its blueprint's direction times its speed",
          "[projectile][launch]") {
    Launch w;
    for (int i = 0; i < 40; ++i) {
        const Projectile& p = w.shot("EM.CreateProjectileAtBone(tank, '/debris', 0)");
        // DirectionY is 1 with no range, so the upward speed is the speed itself: 6.5 +- 3,
        // with the sideways parts on top (the direction isn't made a unit)
        REQUIRE(p.velocity.y >= 3.5f - 1e-4f);
        REQUIRE(p.velocity.y <= 9.5f + 1e-4f);
        CHECK(std::abs(p.velocity.x) <= 0.4f * p.velocity.y + 1e-4f);
        CHECK(std::abs(p.velocity.z) <= 0.4f * p.velocity.y + 1e-4f);
    }
    // Moho's default direction: up at the speed, up to 1.5 times it across
    const Projectile& plain = w.shot("EM.CreateProjectileAtBone(tank, '/plain', 0)");
    CHECK(plain.velocity.y == Approx(4.0f));
    CHECK(std::abs(plain.velocity.x) <= 6.0f + 1e-4f);
    // A direction that comes to nothing: along the bone, level, at the speed
    const Projectile& still = w.shot("EM.CreateProjectileAtBone(tank, '/still', 0)");
    CHECK(length(still.velocity) == Approx(4.0f));
    CHECK(still.velocity.y == Approx(0.0f).margin(1e-5));
}

TEST_CASE("CreateChildProjectile succeeds on a destroyed parent awaiting deletion",
          "[projectile][launch]") {
    Launch w;
    // FAF split missiles call base OnDamage/OnImpact (which calls self:Destroy()) before
    // calling self:CreateChildProjectile(...) on the same tick.
    const auto res = w.state.do_string(
        "local PM = moho.projectile_methods\n"
        "parent = EM.CreateProjectile(tank, '/plain', 0, 0, 0, 1, 0, 0)\n"
        "EM.Destroy(parent)\n"
        "assert(EM.BeenDestroyed(parent))\n"
        "child = PM.CreateChildProjectile(parent, '/still')\n"
        "assert(child ~= nil, 'CreateChildProjectile returned nil on destroyed parent')\n"
        "assert(not EM.BeenDestroyed(child))\n");
    INFO((res.ok() ? std::string() : res.error().message));
    REQUIRE(res.ok());
    // After end-of-tick deletion frees the parent, CreateChildProjectile safely returns nil.
    w.sim.tick();
    const auto after = w.state.do_string("local PM = moho.projectile_methods\n"
                                         "after = PM.CreateChildProjectile(parent, '/still')\n"
                                         "assert(after == nil)\n");
    INFO((after.ok() ? std::string() : after.error().message));
    REQUIRE(after.ok());
}

namespace {

/// Water at 12 over ground at 5, the tank standing in it at 10
void flood(Launch& w) {
    std::vector<osc::u16> heights(static_cast<size_t>(65) * 65, 640);
    osc::map::Heightmap hm(64, 64, 1.0f / 128.0f, std::move(heights));
    w.sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 12.0f, true));
}

void run(Launch& w, const char* lua) {
    const auto res = w.state.do_string(lua);
    INFO((res.ok() ? std::string() : res.error().message));
    REQUIRE(res.ok());
}

} // namespace

TEST_CASE("A projectile its script destroys steps on until it is gone", "[projectile][launch]") {
    Launch w;
    flood(w);
    run(w, "local PM = moho.projectile_methods\n"
           "enter_water_calls = 0\n"
           "local p = EM.CreateProjectile(tank, '/still', 0, 4, 0, 0, -1, 0)\n"
           "PM.SetVelocity(p, 0, -50, 0)\n"
           "p.OnEnterWater = function(self) enter_water_calls = enter_water_calls + 1 end\n"
           "EM.Destroy(p)\n");
    w.sim.tick();
    run(w, "assert(enter_water_calls == 1, enter_water_calls)");
}

TEST_CASE("A tracking projectile made with nothing to track never steps", "[projectile][launch]") {
    Launch w;
    flood(w);
    run(w, "enter_water_calls = 0\n"
           "local p = EM.CreateProjectile(tank, '/homing', 0, 4, 0, 0, -1, 0)\n"
           "assert(EM.BeenDestroyed(p))\n"
           "p.OnEnterWater = function(self) enter_water_calls = enter_water_calls + 1 end\n");
    w.sim.tick();
    run(w, "assert(enter_water_calls == 0, enter_water_calls)");
}

TEST_CASE("A destroyed entity awaiting end-of-tick cleanup can still spawn projectiles",
          "[projectile][launch]") {
    Launch w;
    REQUIRE(w.state.do_string("EM.Destroy(tank)").ok());
    const Projectile& p1 = w.shot("EM.CreateProjectile(tank, '/spark', 0, 0, 0, 1, 0, 0)");
    CHECK(p1.velocity.x > 0.0f);
    const Projectile& p2 = w.shot("EM.CreateProjectileAtBone(tank, '/debris', 0)");
    CHECK(p2.velocity.y > 0.0f);
}

TEST_CASE("SetVelocity with a speed leaves a projectile at rest where it is",
          "[projectile][launch]") {
    Launch w;
    Projectile& p = w.shot("EM.CreateProjectile(tank, '/spinner', 10, 5, 0, 10, 0, 0)");
    run(w, "moho.projectile_methods.SetVelocity(shot, 1)");
    CHECK(p.velocity.x == 0.0f);
    CHECK(p.velocity.y == 0.0f);
    CHECK(p.velocity.z == 0.0f);
    const osc::sim::Vector3 at = p.position();
    for (int i = 0; i < 10; ++i) {
        w.sim.tick();
    }
    CHECK(p.position().x == at.x);
    CHECK(p.position().y == at.y);
    CHECK(p.position().z == at.z);
    run(w, "moho.projectile_methods.SetVelocity(shot, 0, 3, 0)");
    w.sim.tick();
    CHECK(p.position().x == at.x);
    CHECK(p.position().y == Approx(at.y + 0.3f));
    CHECK(p.position().z == at.z);
}

TEST_CASE("SetVelocity with a speed scales the velocity made unit length by Wm3's Normalize",
          "[projectile][launch]") {
    Launch w;
    Projectile& p = w.shot("EM.CreateProjectile(tank, '/still', 0, 0, 0, 0, 0, 1)");
    p.velocity = {std::bit_cast<f32>(0xbf16791au), 0.0f, std::bit_cast<f32>(0xbf4f1bbau)};
    run(w, "moho.projectile_methods.SetVelocity(shot, 15)");
    CHECK(std::bit_cast<osc::u32>(p.velocity.x) == 0xc10d1189u);
    CHECK(p.velocity.y == 0.0f);
    CHECK(std::bit_cast<osc::u32>(p.velocity.z) == 0xc1422a00u);
}

TEST_CASE("SetVelocity takes a speed or three components, nothing else", "[projectile][launch]") {
    Launch w;
    w.shot("EM.CreateProjectile(tank, '/still', 0, 0, 0, 0, 0, 1)");
    run(w, "local ok, err = pcall(moho.projectile_methods.SetVelocity, shot, 1, 2, 3, 4)\n"
           "assert(not ok and string.find(err, 'expected 2 or 4 but got 5'), err)\n");
}

namespace {

Projectile& child_parent(Launch& w, const osc::sim::Quaternion& facing,
                         const osc::sim::Vector3& velocity) {
    Projectile& p = w.shot("EM.CreateProjectile(tank, '/still', 0, 5, 0, 0, 0, 1)");
    p.set_orientation(facing);
    p.place_now();
    p.velocity = velocity;
    run(w, "parent = shot");
    return p;
}

const Projectile& child_of_parent(Launch& w, const std::string& bp) {
    return w.shot("moho.projectile_methods.CreateChildProjectile(parent, '" + bp + "')");
}

void check_bits(const osc::sim::Vector3& got, const osc::sim::Vector3& want) {
    CHECK(std::bit_cast<osc::u32>(got.x) == std::bit_cast<osc::u32>(want.x));
    CHECK(std::bit_cast<osc::u32>(got.y) == std::bit_cast<osc::u32>(want.y));
    CHECK(std::bit_cast<osc::u32>(got.z) == std::bit_cast<osc::u32>(want.z));
}

} // namespace

TEST_CASE("A child projectile leaves along its parent's nose at its own InitialSpeed",
          "[projectile][launch]") {
    const osc::sim::Quaternion facing = osc::sim::euler_to_quat(0.7f, 0.4f, 0.2f);
    const osc::sim::Vector3 nose = osc::sim::forward_moho(facing);
    const osc::sim::Vector3 along{nose.x * 4.0f, nose.y * 4.0f, nose.z * 4.0f};
    const osc::sim::Vector3 across{0.0f, -7.0f, 3.0f};
    for (const bool agree : {false, true}) {
        for (const bool dying : {false, true}) {
            CAPTURE(agree, dying);
            Launch w;
            const osc::sim::Vector3 velocity = agree ? along : across;
            child_parent(w, facing, velocity);
            if (dying) {
                run(w, "EM.Destroy(parent)");
            }
            check_bits(child_of_parent(w, "/still").velocity, along);
            // InitialSpeed 0, and none (Moho's default, 1)
            CHECK(length(child_of_parent(w, "/spinner").velocity) == 0.0f);
            check_bits(child_of_parent(w, "/speedless").velocity, nose);
        }
    }
}

TEST_CASE("A child projectile's speed is spread by its InitialSpeedRange, by the draws any "
          "projectile makes",
          "[projectile][launch]") {
    Launch w;
    const osc::sim::Quaternion facing = osc::sim::euler_to_quat(0.7f, 0.4f, 0.2f);
    const osc::sim::Vector3 across{0.0f, -7.0f, 3.0f};
    const Projectile& parent = child_parent(w, facing, across);
    osc::sim::SimRandom& random = w.sim.entity_registry().sim_random();
    osc::sim::SimRandom expected = random;
    Projectile like;
    like.set_blueprint_id("/debris");
    like.launcher_id = parent.launcher_id;
    const f32 speed = like.apply_blueprint_physics(w.state.raw(), &expected).initial_speed;
    REQUIRE(speed != 6.5f);
    const osc::sim::Vector3 nose = osc::sim::forward_moho(facing);
    check_bits(child_of_parent(w, "/debris").velocity,
               {nose.x * speed, nose.y * speed, nose.z * speed});
    CHECK(random.next_u32() == expected.next_u32());
}
