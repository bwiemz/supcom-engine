// An aircraft's level flight: Moho's CUnitMotion::CalcMoveAir and
// ComputeAirControl (faf-re CUnitMotion.cpp) under its blueprint's KMove and
// KMoveDamping.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/air_combat.hpp"
#include "sim/bone_data.hpp"
#include "sim/flight_math.hpp"
#include "sim/occupancy.hpp"
#include "sim/sim_state.hpp"
#include "sim/state_io.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "support/moho_predict.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <algorithm>
#include <cmath>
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

    explicit World(bool rival = false) {
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 3;
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        std::vector<osc::u16> heights(static_cast<size_t>(257) * 257, 1280);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        if (rival) {
            sim.add_army("ARMY_2", "ARMY_2");
            sim.set_fog_of_war("none");
            sim.set_victory_condition("sandbox");
        }
        sim.set_game_setup(game);
        lua_State* L = state.raw();
        for (const char* bp : {
                 "{BlueprintId = 'gunship', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeZ = 2,"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Air = {CanFly = true, MaxAirspeed = 12, KMove = 0.8, KMoveDamping = 2,"
                 " StartTurnDistance = 5, AutoLandTime = 0},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 12, Elevation = 10}}",
                 "{BlueprintId = 'gun1', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1, SizeZ = 1,"
                 " Footprint = {SizeX = 1, SizeZ = 1},"
                 " Air = {CanFly = true, MaxAirspeed = 12, KMove = 0.8, KMoveDamping = 2,"
                 " StartTurnDistance = 5, AutoLandTime = 0},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 12, Elevation = 10}}",
                 "{BlueprintId = 'fighter', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeZ = 2,"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Air = {CanFly = true, Winged = true, MaxAirspeed = 15, KMove = 1,"
                 " KMoveDamping = 1, StartTurnDistance = 5, TurnSpeed = 1.5, AutoLandTime = 1},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 15, Elevation = 18}}",
                 "{BlueprintId = 'gunfwd', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeZ = 2,"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Air = {CanFly = true, MaxAirspeed = 12, KMove = 0.8, KMoveDamping = 2,"
                 " StartTurnDistance = 5, AutoLandTime = 0, BankForward = true},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 12, Elevation = 10}}",
                 "{BlueprintId = 'level', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1, SizeY = 0.2, SizeZ = 1,"
                 " Footprint = {SizeX = 1, SizeZ = 1},"
                 " Air = {CanFly = true, Winged = true, AutoLandTime = 1, BankFactor = 0,"
                 " KLift = 3, KLiftDamping = 2.5, KMove = 1, KMoveDamping = 1, KRoll = 2,"
                 " KRollDamping = 1, KTurn = 1, KTurnDamping = 1.5, LiftFactor = 7,"
                 " MaxAirspeed = 15, StartTurnDistance = 5, TurnSpeed = 1.5},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 15, Elevation = 18}}",
                 "{BlueprintId = 'uea0102', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1, SizeY = 0.2, SizeZ = 1,"
                 " Footprint = {SizeX = 1, SizeZ = 1},"
                 " Air = {CanFly = true, Winged = true, AutoLandTime = 1, BankFactor = 2,"
                 " BankForward = false, KLift = 3, KLiftDamping = 2.5, KMove = 1,"
                 " KMoveDamping = 1, KRoll = 2, KRollDamping = 1, KTurn = 1,"
                 " KTurnDamping = 1.5, LiftFactor = 7, MaxAirspeed = 15, MinAirspeed = 10,"
                 " StartTurnDistance = 5, TurnSpeed = 1.5},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 15, Elevation = 18}}",
                 "{BlueprintId = 'bomber', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1, SizeZ = 1,"
                 " Footprint = {SizeX = 1, SizeZ = 1},"
                 " Air = {CanFly = true, Winged = true, MaxAirspeed = 15, TurnSpeed = 0.7},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 15, Elevation = 18}}",
                 "{BlueprintId = 'ferry', Categories = {'AIR', 'MOBILE', 'TRANSPORTATION'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeZ = 2,"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Air = {CanFly = true, MaxAirspeed = 10, AutoLandTime = 1, StartTurnDistance = 5,"
                 " TransportHoverHeight = 3},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 10, Elevation = 10}}",
                 "{BlueprintId = 'pad', Categories = {'STRUCTURE', 'AIRSTAGINGPLATFORM'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeZ = 2,"
                 " Footprint = {SizeX = 2, SizeZ = 2}, Physics = {MotionType = 'RULEUMT_None'}}",
                 "{BlueprintId = 'tank', Categories = {'LAND', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1, SizeZ = 1,"
                 " Footprint = {SizeX = 1, SizeZ = 1}, Physics = {MotionType = 'RULEUMT_Land', "
                 "MaxSpeed = 1}}",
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
        for (const char* id : {"gunship", "gun1", "fighter", "gunfwd", "level", "uea0102", "bomber",
                               "ferry", "pad", "tank"}) {
            lua_pushstring(L, id);
            lua_getglobal(L, "Plain");
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0);
    }

    Unit& make(const char* bp, f32 x, f32 z, int army = 1) {
        REQUIRE(state
                    .do_string("made = CreateUnit('" + std::string(bp) + "', " +
                               std::to_string(army) + ", " + std::to_string(x) + ", 10, " +
                               std::to_string(z) + ")")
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

    static void move(Unit& u, f32 x, f32 z, bool clear = true) {
        osc::sim::UnitCommand cmd;
        cmd.type = osc::sim::CommandType::Move;
        cmd.target_pos = {x, 10.0f, z};
        u.push_command(cmd, clear);
    }

    static f32 flat_speed(const osc::sim::Vector3& a, const osc::sim::Vector3& b) {
        const f32 dx = b.x - a.x;
        const f32 dz = b.z - a.z;
        return std::sqrt(dx * dx + dz * dz) * 10.0f;
    }
};

} // namespace

TEST_CASE("CalcAirMovementDampingFactor: KMove at top speed, more toward KMoveDamping below it",
          "[air_motion]") {
    CHECK(osc::sim::air_move_damping(20.0f, 12.0f, 0.8f, 2.0f) == Approx(0.8f));
    CHECK(osc::sim::air_move_damping(8.0f, 12.0f, 0.8f, 2.0f) == Approx(1.5f));
    CHECK(osc::sim::air_move_damping(3.0f, 12.0f, 0.8f, 2.0f) == Approx(2.0f));
    CHECK(osc::sim::air_move_damping(0.2f, 12.0f, 0.8f, 2.0f) == Approx(2.0f));
}

TEST_CASE("A hovering flier at its top speed toward a far goal keeps it: CalcMoveAir's move is "
          "VecSetLength's, its top speed long, so its damping is KMove",
          "[air_motion]") {
    const auto [tx, tz] =
        GENERATE(table<f32, f32>({{100.0f, 70.0f}, {100.0f, 79.0f}, {100.0f, 64.0f}}));
    World w;
    Unit& g = w.make("gunship", 60.0f, 64.0f);
    g.set_position({60.0f, 20.0f, 64.0f});
    g.set_current_altitude(10.0f);
    const f32 dx = tx - 60.0f;
    const f32 dz = tz - 64.0f;
    const f32 scale = 12.0f / std::sqrt(dx * dx + dz * dz);
    g.set_air_velocity({dx * scale, 0.0f, dz * scale});
    osc::sim::AirMove move;
    move.target = {tx, 10.0f, tz};
    move.elevation = 10.0f;
    osc::sim::fly_air_move(g, move, &w.sim, w.sim.terrain(), 0.1f);
    INFO("toward " << tx << ", " << tz);
    CHECK(g.air_velocity().x == dx * scale);
    CHECK(g.air_velocity().z == dz * scale);
}

TEST_CASE("ComputeAirControl's level step: KMove x the move against the damping", "[air_motion]") {
    osc::sim::PhysBody body;
    body.velocity = {12.0f, 0.0f, 0.0f};
    osc::sim::AirGains gains;
    gains.k_move = 0.8f;
    gains.damping = 2.0f;
    const osc::sim::AirControl control =
        osc::sim::air_control_of(body, {}, {4.0f, 0.0f, 0.0f}, gains);
    osc::sim::integrate_freefall(body, control.force, control.torque, 0.1f);
    CHECK(body.velocity.x == Approx(9.92f));
    CHECK(body.centre.x == Approx(1.096f));
    CHECK(body.velocity.z == Approx(0.0f));
}

TEST_CASE("ComputeAirControl's wanted attitude and its error, in Moho's float order",
          "[air_motion]") {
    osc::sim::AirAxes axes;
    axes.up = {-0x1.0f0586p-4f, 0x1.c502d6p-2f, -0x1.b988bp-4f};
    axes.nose = {0x1.124e5ep-1f, 0.0f, -0x1.b051cap-1f};
    const osc::sim::Quaternion wanted = osc::sim::attitude_of(axes);
    CHECK(wanted.x == -0x1.a7a66ap-4f);
    CHECK(wanted.y == 0x1.e5d20ap-1f);
    CHECK(wanted.z == -0x1.7b11fp-4f);
    CHECK(wanted.w == 0x1.225488p-2f);
    const osc::sim::Vector3 error = osc::sim::attitude_error(
        {-0x1.cac1aep-5f, 0x1.c08a12p-1f, 0x1.c48dap-9f, 0x1.ea6ef8p-2f}, wanted);
    CHECK(error.x == 0x1.a31e8cp-4f);
    CHECK(error.y == 0x1.b561e6p-2f);
    CHECK(error.z == -0x1.5630eep-3f);
}

TEST_CASE("A drone's step is Moho's to the bit, MoveTo's normalizing included", "[air_motion]") {
    using osc::sim::Vector3;
    // Retail's Close_Call (GameReplays): a drone circling its factory, from its tick 48 to 49.
    const Vector3 pos{0x1.67f96ap+8f, 0x1.858356p+4f, 0x1.3bcf2ap+7f};
    const Vector3 offset{0.0f, 0.125f, 0.0f};
    osc::sim::PhysBody body;
    body.mass = osc::sim::body_mass(0.49f, 0.25f, 0.25f, 0.25f, {});
    body.orientation = {-0x1.cac1aep-5f, 0x1.c08a12p-1f, 0x1.c48dap-9f, 0x1.ea6ef8p-2f};
    const Vector3 lever = osc::sim::mult_quad_vec(body.orientation, offset);
    body.centre = {lever.x + pos.x, lever.y + pos.y, lever.z + pos.z};
    body.velocity = {-0x1.47e31cp+2f, -0x1.2e5d1cp-2f, -0x1.a03c94p+1f};
    body.impulse = {-0x1.58497ep-15f, 0x1.45ae2cp-11f, -0x1.d65b8p-18f};
    osc::sim::AirGains gains;
    gains.k_move = 4.0f;
    gains.lift = 3.0f;
    gains.turn = 12.0f;
    gains.roll = 3.0f;
    gains.k_turn_damping = 2.0f;
    gains.k_roll_damping = 3.0f;
    osc::sim::AirAxes axes;
    axes.up = {-0x1.0f0586p-4f, 0x1.c502d6p-2f, -0x1.b988bp-4f};
    axes.nose = {0x1.124e5ep-1f, 0.0f, -0x1.b051cap-1f};
    const osc::sim::AirControl control = osc::sim::air_control_of(
        body, osc::sim::attitude_of(axes), {-0x1.6b8bp+1f, -0x1.953b4p+0f, -0x1.b2c28p+1f}, gains);
    osc::sim::integrate_freefall(body, control.force, control.torque, 0.1f);
    const Vector3 turned = osc::sim::mult_quad_vec(body.orientation, offset);
    CHECK(body.centre.x - turned.x == 359.432434f);
    CHECK(body.centre.y - turned.y == 24.2928371f);
    CHECK(body.centre.z - turned.z == 157.524597f);
    const osc::sim::Quaternion q = osc::sim::quat_normalized_moho(body.orientation);
    CHECK(q.x == -0.0584606342f);
    CHECK(q.y == 0.989089012f);
    CHECK(q.z == -0.00328460056f);
    CHECK(q.w == 0.135183856f);
}

TEST_CASE("A landed aircraft's orientation is normalized every tick, as MoveTo does",
          "[air_motion]") {
    World w;
    Unit& a = w.make("uea0102", 30.0f, 128.0f);
    World::move(a, 60.0f, 128.0f);
    tick_until([&] { w.sim.tick(); }, "the aircraft lands", 600,
               [&] { return a.layer() != "Air"; });
    REQUIRE(a.layer() == "Land");
    a.set_orientation({-0x1.dee8d2p-5f, 0x1.fa69dcp-1f, -0x1.ae84e4p-9f, 0x1.14db44p-3f});
    w.sim.tick();
    CHECK(a.orientation().x == -0x1.dee8d6p-5f);
    CHECK(a.orientation().y == 0x1.fa69ep-1f);
    CHECK(a.orientation().z == -0x1.ae84e8p-9f);
    CHECK(a.orientation().w == 0x1.14db46p-3f);
}

TEST_CASE("An aircraft brakes onto the end of its move rather than stopping in one tick",
          "[air_motion]") {
    World w;
    Unit& gunship = w.make("gunship", 20.0f, 128.0f);
    World::move(gunship, 120.0f, 128.0f);
    f32 top = 0.0f;
    f32 sharpest = 0.0f;
    f32 last = 0.0f;
    tick_until(
        [&] {
            const auto before = gunship.position();
            w.sim.tick();
            const f32 speed = World::flat_speed(before, gunship.position());
            top = std::max(top, speed);
            sharpest = std::max(sharpest, last - speed);
            last = speed;
        },
        "the gunship finishes its move", 300, [&] { return gunship.command_queue().empty(); });
    CHECK(top > 11.0f);
    CHECK(sharpest < 2.0f);
    CHECK(last < 1.0f);
    CHECK(std::abs(gunship.position().x - 120.0f) <= 0.25f);
}

TEST_CASE("A gunship brakes onto the centre of its goal's cell as retail's does", "[air_motion]") {
    // A probe of the retail game (UEA0203 on SCMP_009): its x each tick from 11.98 a second.
    const f32 retail[] = {1.1824f, 2.3234f, 3.4034f,  4.4042f,  5.3098f,  6.1076f, 6.7964f,
                          7.3885f, 7.8980f, 8.3371f,  8.7161f,  9.0437f,  9.3274f, 9.5735f,
                          9.7873f, 9.9737f, 10.1363f, 10.2786f, 10.4034f, 10.5131f};
    constexpr int kRetailClose = 40;
    World w;
    Unit& gunship = w.make("gun1", 100.0f, 128.5f);
    gunship.set_position({108.9213f, 20.0f, 128.5f});
    gunship.set_current_altitude(10.0f);
    gunship.set_flight_orientation(osc::sim::euler_to_quat(1.5707964f, 0.0f, 0.0f));
    gunship.set_air_velocity({11.982f, 0.0f, 0.0f});
    World::move(gunship, 120.0f, 128.0f);
    int t = 0;
    const int closed = tick_until(
        [&] {
            w.sim.tick();
            ++t;
            if (t <= 20) {
                CHECK(gunship.position().x - 108.9213f == Approx(retail[t - 1]).margin(0.01f));
            }
        },
        "the gunship finishes its move", 60, [&] { return gunship.command_queue().empty(); });
    CHECK(std::abs(closed - kRetailClose) <= 1);
    CHECK(gunship.position().x == Approx(120.264f).margin(0.02f));
    CHECK(gunship.position().z == Approx(128.5f).margin(0.01f));
}

TEST_CASE("An aircraft with a move queued after its move flies through its goal at speed",
          "[air_motion]") {
    World w;
    Unit& gunship = w.make("gunship", 20.0f, 128.0f);
    World::move(gunship, 80.0f, 128.0f);
    World::move(gunship, 80.0f, 200.0f, false);
    f32 slowest = 1e9f;
    bool climbed = false;
    tick_until(
        [&] {
            const auto before = gunship.position();
            w.sim.tick();
            const f32 speed = World::flat_speed(before, gunship.position());
            climbed = climbed || speed > 11.0f;
            if (climbed) {
                slowest = std::min(slowest, speed);
            }
        },
        "the gunship passes its first goal", 400,
        [&] { return gunship.command_queue().size() == 1; });
    CHECK(slowest > 10.0f);
}

TEST_CASE("An aircraft whose move ends at speed holds where it would be a second on, and lands "
          "there",
          "[air_motion]") {
    World w;
    Unit& fighter = w.make("fighter", 20.0f, 128.0f);
    fighter.set_heading(1.5707964f);
    fighter.set_orientation(osc::sim::euler_to_quat(1.5707964f, 0.0f, 0.0f));
    World::move(fighter, 60.0f, 128.0f);
    osc::sim::Vector3 held{};
    std::vector<f32> drops;
    tick_until(
        [&] {
            const f32 y = fighter.position().y;
            const bool moving = !fighter.command_queue().empty();
            w.sim.tick();
            if (moving && fighter.command_queue().empty()) {
                held = fighter.position();
                held.x += fighter.air_velocity().x;
                held.z += fighter.air_velocity().z;
            }
            if (fighter.has_unit_state("MovingDown")) {
                drops.push_back(y - fighter.position().y);
            }
        },
        "the fighter lands", 600, [&] { return fighter.layer() != "Air"; });
    REQUIRE(fighter.layer() == "Land");
    REQUIRE(drops.size() > 2);
    const f32 steepest = *std::max_element(drops.begin(), drops.end());
    CHECK(held.x > 61.0f);
    CHECK(fighter.position().x == Approx(held.x).margin(1.0f));
    CHECK(fighter.position().z == Approx(held.z).margin(1.0f));
    CHECK(drops.front() < 0.1f);
    CHECK(steepest > 0.3f);
    CHECK(drops.back() < steepest / 3.0f);
    CHECK(fighter.position().y - 10.0f < 0.1f);
}


TEST_CASE("A winged aircraft's turn builds under KTurn toward KTurn x TurnSpeed / KTurnDamping",
          "[air_motion]") {
    World w;
    Unit& a = w.make("uea0102", 30.0f, 128.0f);
    World::move(a, 30.0f, 20.0f);
    f32 first = 0.0f;
    f32 fastest = 0.0f;
    f32 before = a.heading();
    for (int t = 0; t < 30; ++t) {
        w.sim.tick();
        f32 turn = std::abs(a.heading() - before);
        turn = std::min(turn, 6.2831855f - turn);
        if (t == 0) {
            first = turn;
        }
        fastest = std::max(fastest, turn);
        before = a.heading();
    }
    CHECK(first == Approx(0.0075f).margin(0.001f));
    CHECK(fastest > 0.09f);
    CHECK(fastest < 0.115f);
}

TEST_CASE("An aircraft without Air.TurnSpeed turns at Moho's default of 1 radian a second",
          "[air_motion]") {
    World w;
    CHECK(w.make("gunship", 20.0f, 128.0f).turn_rate_rad() == 1.0f);
    CHECK(w.make("bomber", 40.0f, 128.0f).turn_rate_rad() == 0.7f);
}

TEST_CASE("A winged aircraft banks into its turn by its BankFactor", "[air_motion]") {
    World w;
    Unit& banked = w.make("uea0102", 30.0f, 128.0f);
    Unit& level = w.make("level", 30.0f, 60.0f);
    World::move(banked, 120.0f, 128.0f);
    World::move(level, 120.0f, 60.0f);
    f32 deepest = 0.0f;
    f32 flattest = 0.0f;
    for (int t = 0; t < 20; ++t) {
        w.sim.tick();
        deepest = std::max(deepest, osc::sim::quat_rotate(banked.orientation(), {0, 1, 0}).x);
        flattest =
            std::max(flattest, std::abs(osc::sim::quat_rotate(level.orientation(), {0, 1, 0}).x));
    }
    CHECK(deepest > 0.3f);
    CHECK(flattest < 0.05f);
}

TEST_CASE("A hovering aircraft leans into its change of velocity, forward only with BankForward",
          "[air_motion]") {
    World w;
    Unit& plain = w.make("gunship", 30.0f, 60.0f);
    Unit& forward = w.make("gunfwd", 60.0f, 60.0f);
    World::move(plain, 30.0f, 200.0f);
    World::move(forward, 60.0f, 200.0f);
    f32 plain_lean = 0.0f;
    f32 forward_lean = 0.0f;
    for (int t = 0; t < 10; ++t) {
        w.sim.tick();
        plain_lean =
            std::max(plain_lean, std::abs(osc::sim::quat_rotate(plain.orientation(), {0, 1, 0}).z));
        forward_lean =
            std::max(forward_lean, osc::sim::quat_rotate(forward.orientation(), {0, 1, 0}).z);
    }
    CHECK(plain_lean < 0.01f);
    CHECK(forward_lean > 0.2f);

    const osc::sim::AirAxes side = osc::sim::hover_axes(osc::sim::Quaternion{}, {1.0f, 0.0f, 0.0f},
                                                        0.5f, false, 1.0f, {0.0f, 0.0f, 1.0f});
    CHECK(side.up.x == Approx(0.5f));
    CHECK(side.up.y == Approx(0.49f));
    const osc::sim::AirAxes ahead = osc::sim::hover_axes(osc::sim::Quaternion{}, {0.0f, 0.0f, 1.0f},
                                                         0.5f, false, 1.0f, {0.0f, 0.0f, 1.0f});
    CHECK(ahead.up.z == Approx(0.0f));
}

TEST_CASE("An aircraft stopped while turning holds where its turn would carry it in a second",
          "[air_motion]") {
    World w;
    Unit& a = w.make("uea0102", 30.0f, 128.0f);
    osc::test::move_a_tick(a, {29.0f, 10.0f, 128.0f}, {30.0f, 10.0f, 128.0f},
                           osc::sim::euler_to_quat(1.5707964f, 0.0f, 0.0f));
    a.set_air_turn_rate(1.0f);
    CHECK(a.air_turn_rate() == Approx(1.0f));
    const osc::sim::Vector3 at = a.air_stop_point();
    f32 x = 30.0f;
    f32 z = 128.0f;
    for (int step = 1; step <= 10; ++step) {
        x += std::cos(0.1f * static_cast<f32>(step));
        z -= std::sin(0.1f * static_cast<f32>(step));
    }
    CHECK(at.x == Approx(x).margin(0.001f));
    CHECK(at.z == Approx(z).margin(0.001f));
}

TEST_CASE("Near its goal a winged aircraft turns its nose to the way its order sent it",
          "[air_motion]") {
    World w;
    Unit& a = w.make("uea0102", 30.0f, 128.0f);
    a.set_air_velocity({0.0f, 0.0f, 15.0f});
    World::move(a, 60.0f, 128.0f);
    tick_until([&] { w.sim.tick(); }, "the aircraft lands", 600,
               [&] { return a.layer() != "Air"; });
    REQUIRE(a.layer() == "Land");
    CHECK(a.heading() == Approx(1.5707964f).margin(0.05f));
}

TEST_CASE("An aircraft breaking off its patrol to attack flies on at its speed, not from rest",
          "[air_motion]") {
    World w(true);
    Unit& a = w.make("uea0102", 30.0f, 128.0f);
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 25.0f;
    gun->damage = 10.0f;
    a.add_weapon(std::move(gun));
    w.make("gunship", 150.0f, 138.0f, 2);
    osc::sim::UnitCommand patrol;
    patrol.type = osc::sim::CommandType::Patrol;
    patrol.target_pos = {230.0f, 10.0f, 128.0f};
    a.push_command(patrol, true);
    f32 cruise = 0.0f;
    std::vector<f32> after;
    tick_until(
        [&] {
            a.weapons().front()->fire_clock = 1000000;
            const auto before = a.position();
            w.sim.tick();
            const f32 speed = World::flat_speed(before, a.position());
            if (!after.empty() || a.command_queue().front().from_patrol) {
                after.push_back(speed);
            } else {
                cruise = speed;
            }
        },
        "the aircraft flies five ticks of its attack", 300, [&] { return after.size() == 5; });
    CHECK(cruise > 14.0f);
    CHECK(*std::min_element(after.begin(), after.end()) > cruise - 3.0f);
}

TEST_CASE("An aircraft breaking off its patrol flies its leg on for 6 ticks first",
          "[air_motion]") {
    World w(true);
    Unit& a = w.make("uea0102", 30.0f, 128.0f);
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 25.0f;
    gun->fire_clock = 1000000;
    gun->target_check_period = 3;
    a.add_weapon(std::move(gun));
    w.make("gunship", 130.0f, 146.0f, 2);
    osc::sim::UnitCommand patrol;
    patrol.type = osc::sim::CommandType::Patrol;
    patrol.target_pos = {230.0f, 10.0f, 128.0f};
    a.push_command(patrol, true);
    tick_until([&] { w.sim.tick(); }, "the aircraft breaks off", 300,
               [&] { return !a.command_queue().empty() && a.command_queue().front().from_patrol; });
    const auto off_its_leg = [&] {
        return std::fabs(a.heading() -
                         std::atan2(230.0f - a.position().x, 128.0f - a.position().z));
    };
    for (int t = 1; t <= 5; ++t) {
        w.sim.tick();
        INFO("tick " << t);
        CHECK(off_its_leg() < 0.02f);
    }
    for (int t = 0; t < 6; ++t) w.sim.tick();
    CHECK(off_its_leg() > 0.1f);
}

TEST_CASE("An aircraft whose ground attack goes round the queue flies on through that tick",
          "[air_motion]") {
    for (const char* id : {"bomber", "gunship"}) {
        INFO(id);
        World w;
        Unit& a = w.make(id, 30.0f, 128.0f);
        auto gun = std::make_unique<osc::sim::Weapon>();
        gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
        gun->max_range = 20.0f;
        gun->damage = 10.0f;
        a.add_weapon(std::move(gun));
        osc::sim::UnitCommand attack;
        attack.type = osc::sim::CommandType::Attack;
        attack.target_pos = {120.0f, 10.0f, 128.0f};
        a.push_command(attack, true);
        World::move(a, 200.0f, 220.0f, false);
        osc::sim::Weapon& gun_ref = *a.weapons().front();
        f32 last = 0.0f;
        f32 at_turn = 0.0f;
        f32 sharpest = 0.0f;
        int after = -1;
        tick_until(
            [&] {
                gun_ref.fire_clock = 1000000;
                if (a.command_queue().front().engaged) {
                    gun_ref.shots_at_target = gun_ref.attack_ground_tries;
                }
                const auto before = a.position();
                w.sim.tick();
                const f32 speed = World::flat_speed(before, a.position());
                if (after < 0 && a.command_queue().front().type == osc::sim::CommandType::Move) {
                    after = 0;
                    at_turn = last;
                }
                if (after >= 0) {
                    sharpest = std::max(sharpest, last - speed);
                    ++after;
                }
                last = speed;
            },
            "the aircraft flies five ticks of its move", 600, [&] { return after == 5; });
        CHECK(at_turn > 5.0f);
        CHECK(sharpest < 4.0f);
    }
}

TEST_CASE("An aircraft the engine held docked or hovering flies again from rest", "[air_motion]") {
    World w;
    lua_State* L = w.state.raw();
    SECTION("docked on a platform") {
        Unit& a = w.make("gunship", 30.0f, 128.0f);
        Unit& pad = w.make("pad", 60.0f, 60.0f);
        World::move(a, 200.0f, 128.0f);
        tick_until([&] { w.sim.tick(); }, "the gunship is at speed", 80,
                   [&] { return std::abs(a.air_velocity().x) > 8.0f; });
        a.attach_to_transport(&pad, w.sim.entity_registry(), L);
        REQUIRE(a.transport_id() == pad.entity_id());
        for (int t = 0; t < 5; ++t) {
            w.sim.tick();
        }
        pad.detach_cargo({a.entity_id()}, w.sim.entity_registry(), L, w.sim.terrain());
        const auto before = a.position();
        w.sim.tick();
        CHECK(World::flat_speed(before, a.position()) < 2.0f);
    }
    SECTION("hovering low with its cargo") {
        Unit& ferry = w.make("ferry", 40.0f, 40.0f);
        Unit& tank = w.make("tank", 44.0f, 40.0f);
        tank.attach_to_transport(&ferry, w.sim.entity_registry(), L);
        tick_until(
            [&] {
                if (ferry.has_unit_state("MovingDown")) {
                    ferry.set_air_spin({0.0f, 3.0f, 0.0f});
                }
                w.sim.tick();
            },
            "the transport hovers", 300, [&] { return ferry.vert_event() == "Hover"; });
        World::move(ferry, 100.0f, 40.0f);
        const auto before = ferry.orientation();
        w.sim.tick();
        const auto after = ferry.orientation();
        const f32 dot = std::abs(before.x * after.x + before.y * after.y + before.z * after.z +
                                 before.w * after.w);
        CHECK(2.0f * std::acos(std::min(dot, 1.0f)) < 0.05f);
    }
}

TEST_CASE("An aircraft's weapon takes its ordered target only once the attack engages",
          "[air_motion]") {
    World w(true);
    Unit& a = w.make("uea0102", 30.0f, 128.0f);
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 25.0f;
    gun->damage = 10.0f;
    a.add_weapon(std::move(gun));
    const Unit& tank = w.make("tank", 150.0f, 128.0f, 2);
    osc::sim::UnitCommand attack;
    attack.type = osc::sim::CommandType::Attack;
    attack.target_id = tank.entity_id();
    a.push_command(attack, true);
    const osc::sim::Weapon& weapon = *a.weapons().front();
    bool early = false;
    tick_until(
        [&] {
            a.weapons().front()->fire_clock = 1000000;
            w.sim.tick();
            early = early || (!a.command_queue().front().engaged &&
                              weapon.target_entity_id == tank.entity_id());
        },
        "the attack engages", 300, [&] { return a.command_queue().front().engaged; });
    CHECK_FALSE(early);
    CHECK_FALSE(weapon.target_entity_id);
    a.weapons().front()->fire_clock = 1000000;
    w.sim.tick();
    CHECK(weapon.target_entity_id == tank.entity_id());
}

TEST_CASE("An idle aircraft whose weapon picks a target flies its attack run that tick",
          "[air_motion]") {
    World w(true);
    Unit& a = w.make("uea0102", 30.0f, 128.0f);
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 25.0f;
    gun->damage = 10.0f;
    gun->target_check_period = 1;
    gun->auto_initiate_attack_command = true;
    a.add_weapon(std::move(gun));
    for (int t = 0; t < 5; ++t) {
        a.weapons().front()->fire_clock = 1000000;
        w.sim.tick();
    }
    REQUIRE(a.command_queue().empty());
    REQUIRE_FALSE(a.air_combat().flying);
    w.make("tank", 45.0f, 128.0f, 2);
    a.weapons().front()->fire_clock = 1000000;
    w.sim.tick();
    REQUIRE_FALSE(a.command_queue().empty());
    CHECK(a.command_queue().front().type == osc::sim::CommandType::Attack);
    CHECK(a.air_combat().flying);
}

namespace {

/// A gun with AutoInitiateAttackCommand, looking out to 25 x 1.25 as retail UEA0102's does,
/// every `period` ticks.
std::unique_ptr<osc::sim::Weapon> auto_gun(osc::u32 period) {
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 25.0f;
    gun->tracking_radius = 1.25f;
    gun->damage = 10.0f;
    gun->target_check_period = period;
    gun->auto_initiate_attack_command = true;
    return gun;
}

bool attacks(const Unit& u, osc::sim::EntityId target) {
    const auto& q = u.command_queue();
    return !q.empty() && q.front().type == osc::sim::CommandType::Attack &&
           q.front().target_id == target;
}

} // namespace

TEST_CASE("An aircraft closing in on a unit it attacks flies at it if it is mobile, else at its "
          "cell's centre",
          "[air_motion]") {
    const std::string kind = GENERATE("tank", "pad");
    CAPTURE(kind);
    World w(true);
    Unit& a = w.make("gun1", 30.0f, 128.77f);
    a.add_weapon(auto_gun(3));
    Unit& target = w.make(kind.c_str(), 130.31f, 128.77f, 2);
    const f32 start_z = a.position().z;
    osc::sim::UnitCommand attack;
    attack.type = osc::sim::CommandType::Attack;
    attack.target_id = target.entity_id();
    a.push_command(attack, true);
    tick_until([&] { w.sim.tick(); }, "the gunship comes near its target", 200,
               [&] { return target.position().x - a.position().x < 30.0f; });
    REQUIRE_FALSE(a.command_queue().empty());
    REQUIRE_FALSE(a.command_queue().front().engaged);
    REQUIRE(a.navigator().waypoint());
    const osc::sim::Vector3& at = *a.navigator().waypoint();
    if (kind == "tank") {
        REQUIRE(start_z == target.position().z);
        CHECK(at.x == target.position().x);
        CHECK(at.z == target.position().z);
        CHECK(a.position().z == Approx(target.position().z).margin(0.01f));
    } else {
        const osc::sim::OccupancyRect cell =
            osc::sim::footprint_rect(a.footprint(), target.position().x, target.position().z);
        CHECK(at.x == static_cast<f32>(cell.x0 + cell.x1) * 0.5f);
        CHECK(at.z == static_cast<f32>(cell.z0 + cell.z1) * 0.5f);
    }
}

// Moho's CAcquireTargetTask::Execute (Steam 0x5DF7E0) orders the attack after every search that
// finds an enemy while CheckAutoInitiate passes, whether or not the weapon had it already.
TEST_CASE("An aircraft whose weapon kept its pick through a move attacks it at the weapon's next "
          "look once the move ends",
          "[air_motion][auto_initiate]") {
    World w(true);
    Unit& a = w.make("uea0102", 30.0f, 128.0f);
    constexpr osc::u32 kPeriod = 3;
    a.add_weapon(auto_gun(kPeriod));
    const osc::sim::EntityId enemy = w.make("gunship", 45.0f, 128.0f, 2).entity_id();
    World::move(a, 50.0f, 128.0f);
    const osc::sim::Weapon& weapon = *a.weapons().front();
    const auto tick = [&] {
        a.weapons().front()->fire_clock = 1000000;
        w.sim.tick();
    };
    bool picked_on_move = false;
    tick_until(tick, "the move ends", 300, [&] {
        const auto& q = a.command_queue();
        picked_on_move =
            picked_on_move || (!q.empty() && q.front().type == osc::sim::CommandType::Move &&
                               weapon.target_entity_id == enemy);
        return q.empty();
    });
    REQUIRE(picked_on_move);
    REQUIRE(weapon.target_entity_id == enemy);
    tick_until(tick, "an attack on the enemy its weapon held", kPeriod + 2,
               [&] { return attacks(a, enemy); });
}

// The attack task's end (~CUnitAttackTargetTask, Steam 0x5FAC30) stops the attacker
// (CAiAttackerImpl::Stop, 0x5DC1C0): every weapon drops its target, and an
// AutoInitiateAttackCommand one looks again two ticks on (RefreshAcquireTargetTaskScheduling,
// 0x5DFFF0).
TEST_CASE("An aircraft whose attack's target is destroyed attacks its weapon's pick two ticks on",
          "[air_motion][auto_initiate]") {
    World w(true);
    Unit& a = w.make("uea0102", 30.0f, 128.0f);
    a.add_weapon(auto_gun(30));
    const osc::sim::EntityId passer = w.make("gunship", 45.0f, 128.0f, 2).entity_id();
    Unit& goal = w.make("tank", 220.0f, 128.0f, 2);
    osc::sim::UnitCommand attack;
    attack.type = osc::sim::CommandType::Attack;
    attack.target_id = goal.entity_id();
    a.push_command(attack, true);
    const osc::sim::Weapon& weapon = *a.weapons().front();
    const auto tick = [&] {
        a.weapons().front()->fire_clock = 1000000;
        w.sim.tick();
    };
    tick_until(tick, "the weapon picks the gunship on the way", 40,
               [&] { return weapon.target_entity_id == passer; });
    REQUIRE(attacks(a, goal.entity_id()));
    REQUIRE_FALSE(a.command_queue().front().engaged);
    goal.mark_destroyed();
    const int ticks =
        tick_until(tick, "an attack on the gunship", 3, [&] { return attacks(a, passer); });
    CHECK(ticks == 3);
}

// CheckAutoInitiate (Steam 0x5DF710) counts the attack's target gone once it is dead (the entity's
// byte at +0x99, set as the unit is killed), not only once it is destroyed.
TEST_CASE("An aircraft whose attack's target is dying attacks its weapon's next pick",
          "[air_motion][auto_initiate]") {
    World w(true);
    Unit& a = w.make("uea0102", 30.0f, 128.0f);
    constexpr osc::u32 kPeriod = 3;
    a.add_weapon(auto_gun(kPeriod));
    const osc::sim::EntityId passer = w.make("gunship", 45.0f, 128.0f, 2).entity_id();
    Unit& goal = w.make("tank", 220.0f, 128.0f, 2);
    osc::sim::UnitCommand attack;
    attack.type = osc::sim::CommandType::Attack;
    attack.target_id = goal.entity_id();
    a.push_command(attack, true);
    const osc::sim::Weapon& weapon = *a.weapons().front();
    const auto tick = [&] {
        a.weapons().front()->fire_clock = 1000000;
        w.sim.tick();
    };
    tick_until(tick, "the weapon picks the gunship on the way", 10,
               [&] { return weapon.target_entity_id == passer; });
    goal.begin_dying();
    tick_until(tick, "an attack on the gunship", kPeriod + 1, [&] { return attacks(a, passer); });
}

TEST_CASE("An attack's end makes its unit's weapons drop their targets, their scripts told, and "
          "look again a TargetCheckInterval on",
          "[air_motion][auto_initiate]") {
    World w(true);
    lua_State* L = w.state.raw();
    Unit& a = w.make("uea0102", 30.0f, 128.0f);
    constexpr osc::u32 kPeriod = 5;
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 25.0f;
    gun->tracking_radius = 1.25f;
    gun->damage = 10.0f;
    gun->target_check_period = kPeriod;
    REQUIRE(w.state
                .do_string("heard = {} gun = {"
                           " OnGotTarget = function(self) table.insert(heard, 'got') end,"
                           " OnLostTarget = function(self) table.insert(heard, 'lost') end}")
                .ok());
    lua_getglobal(L, "gun");
    gun->lua_table_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    gun->script_class = true;
    a.add_weapon(std::move(gun));
    const osc::sim::EntityId passer = w.make("gunship", 45.0f, 128.0f, 2).entity_id();
    Unit& goal = w.make("tank", 220.0f, 128.0f, 2);
    osc::sim::UnitCommand attack;
    attack.type = osc::sim::CommandType::Attack;
    attack.target_id = goal.entity_id();
    a.push_command(attack, true);
    const osc::sim::Weapon& weapon = *a.weapons().front();
    const auto tick = [&] {
        a.weapons().front()->fire_clock = 1000000;
        w.sim.tick();
    };
    tick_until(tick, "the weapon picks the gunship on the way", 10,
               [&] { return weapon.target_entity_id == passer; });
    REQUIRE(w.state.do_string("assert(table.concat(heard, ' ') == 'got') heard = {}").ok());
    goal.mark_destroyed();
    tick();
    REQUIRE(a.command_queue().empty());
    CHECK_FALSE(weapon.has_target());
    CHECK(w.state.do_string("assert(table.concat(heard, ' ') == 'lost')").ok());
    const int ticks = tick_until(tick, "the weapon picks the gunship again", 2 * kPeriod,
                                 [&] { return weapon.target_entity_id == passer; });
    CHECK(ticks == static_cast<int>(kPeriod));
    CHECK(w.state.do_string("assert(table.concat(heard, ' ') == 'lost got')").ok());
}

TEST_CASE("An attack that engages makes the weapons drop their target, then take the order's",
          "[air_motion]") {
    World w(true);
    lua_State* L = w.state.raw();
    Unit& a = w.make("uea0102", 30.0f, 128.0f);
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 25.0f;
    gun->damage = 10.0f;
    REQUIRE(w.state
                .do_string("heard = {} gun = {"
                           " OnGotTarget = function(self) table.insert(heard, 'got') end,"
                           " OnLostTarget = function(self) table.insert(heard, 'lost') end}")
                .ok());
    lua_getglobal(L, "gun");
    gun->lua_table_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    gun->script_class = true;
    a.add_weapon(std::move(gun));
    const Unit& tank = w.make("tank", 45.0f, 128.0f, 2);
    const osc::sim::Weapon& weapon = *a.weapons().front();
    tick_until(
        [&] {
            a.weapons().front()->fire_clock = 1000000;
            w.sim.tick();
        },
        "the weapon picks the tank", 20,
        [&] { return weapon.target_entity_id == tank.entity_id(); });
    REQUIRE(w.state.do_string("heard = {}").ok());
    osc::sim::UnitCommand attack;
    attack.type = osc::sim::CommandType::Attack;
    attack.target_id = tank.entity_id();
    a.push_command(attack, true);
    tick_until(
        [&] {
            a.weapons().front()->fire_clock = 1000000;
            w.sim.tick();
        },
        "the attack engages", 100, [&] { return a.command_queue().front().engaged; });
    REQUIRE(w.state.do_string("assert(table.concat(heard, ' ') == 'lost')").ok());
    a.weapons().front()->fire_clock = 1000000;
    w.sim.tick();
    REQUIRE(w.state.do_string("assert(table.concat(heard, ' ') == 'lost got')").ok());
    CHECK(weapon.target_entity_id == tank.entity_id());
}

TEST_CASE("An aircraft whose move hands over to its next order as it runs dry flies that tick "
          "one step, the order's, slowed",
          "[air_motion]") {
    const char* id = "uea0102";
    f32 top = 15.0f;
    osc::sim::UnitCommand next;
    next.type = osc::sim::CommandType::Attack;
    SECTION("a winged aircraft's attack run") {}
    SECTION("a gunship circling its attack's target") {
        id = "gunship";
        top = 12.0f;
    }
    SECTION("a gunship flying its guard winged") {
        id = "gunship";
        top = 12.0f;
        next.type = osc::sim::CommandType::Guard;
        next.target_pos = {140.0f, 10.0f, 200.0f};
    }
    const auto start = [&](World& w) -> Unit& {
        Unit& a = w.make(id, 30.0f, 128.0f);
        auto gun = std::make_unique<osc::sim::Weapon>();
        gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
        gun->max_range = 25.0f;
        gun->damage = 10.0f;
        a.add_weapon(std::move(gun));
        World::move(a, 100.0f, 128.0f);
        osc::sim::UnitCommand order = next;
        if (order.type == osc::sim::CommandType::Attack) {
            order.target_id = w.make("tank", 105.0f, 128.0f, 2).entity_id();
        }
        a.push_command(order, false);
        return a;
    };
    World handed(true);
    World alone(true);
    REQUIRE(
        handed.state.do_string("Plain.OnRunOutOfFuel = function(self) self:SetSpeedMult(0.25) end")
            .ok());
    Unit& plane = start(handed);
    Unit& reference = start(alone);
    tick_until(
        [&] {
            plane.weapons().front()->fire_clock = 1000000;
            reference.weapons().front()->fire_clock = 1000000;
            if (plane.navigator().ended()) {
                for (Unit* u : {&plane, &reference}) {
                    u->set_fuel_use_time(1.0f);
                    u->set_fuel_ratio(0.05f);
                }
                reference.set_speed_mult(0.25f);
                const osc::sim::UnitCommand order = reference.command_queue().back();
                reference.push_command(order, true);
            }
            const auto before = plane.position();
            handed.sim.tick();
            alone.sim.tick();
            if (plane.command_queue().size() == 1) {
                REQUIRE(plane.speed_mult() == 0.25f);
                CHECK(plane.air_combat().flying);
                CHECK(World::flat_speed(before, plane.position()) <= top + 1e-3f);
            }
            CHECK(plane.position().x == reference.position().x);
            CHECK(plane.position().y == reference.position().y);
            CHECK(plane.position().z == reference.position().z);
        },
        "the move hands over to the next order", 300,
        [&] { return plane.command_queue().size() != 2; });
}

TEST_CASE("An aircraft docking at a staging platform is taken aboard on the tick after the step "
          "that settles it over its slot",
          "[air_motion]") {
    osc::sim::BoneData skeleton;
    skeleton.bones.push_back({"root", {}, {}, -1, {}, {}});
    osc::sim::BoneInfo point;
    point.name = "Attachpoint01";
    point.parent_index = 0;
    point.local_position = point.world_position = {0.0f, 1.0f, 0.0f};
    skeleton.bones.push_back(point);
    World w;
    Unit& pad = w.make("pad", 80.0f, 128.0f);
    pad.set_bone_data(&skeleton);
    Unit& plane = w.make("gunship", 30.0f, 128.0f);
    plane.set_air_class(true);
    osc::sim::UnitCommand dock;
    dock.type = osc::sim::CommandType::Dock;
    dock.target_id = pad.entity_id();
    dock.target_pos = pad.position();
    plane.push_command(dock, true);
    int settled = -1;
    int t = 0;
    const int aboard = tick_until(
        [&] {
            w.sim.tick();
            ++t;
            if (plane.transport_id() == pad.entity_id()) {
                return;
            }
            const osc::sim::TransportSlots* slots = pad.built_transport_slots();
            const auto* slot = slots ? slots->slot_of(plane.entity_id()) : nullptr;
            if (settled < 0 && slot) {
                const auto at = pad.bone_world_position(slot->bone);
                const auto& p = plane.position();
                const f32 floor = plane.air_floor(w.sim.terrain(), p.x, p.z);
                if (std::hypot(at.x - p.x, at.z - p.z) <= 0.5f &&
                    plane.current_altitude() == at.y - floor && std::cos(plane.heading()) > 0.95f) {
                    settled = t;
                }
            }
        },
        "the plane is taken aboard", 400, [&] { return plane.transport_id() == pad.entity_id(); });
    CHECK(aboard == settled + 1);
}

TEST_CASE("An aircraft's patrol leg ends within its air speed in cells of its point",
          "[air_motion][patrol]") {
    World w;
    Unit& a = w.make("gunship", 30.0f, 128.0f);
    osc::sim::UnitCommand patrol;
    patrol.type = osc::sim::CommandType::Patrol;
    patrol.target_pos = {130.0f, 10.0f, 128.0f};
    a.push_command(patrol, true);
    tick_until([&] { w.sim.tick(); }, "the patrol ends", 600,
               [&] { return a.command_queue().empty(); });
    const f32 dx = 130.0f - a.position().x;
    const f32 dz = 128.0f - a.position().z;
    const f32 away = std::sqrt(dx * dx + dz * dz);
    CHECK(away > 3.0f);
    CHECK(away <= 13.0f);
}

TEST_CASE("A loaded transport's patrol leg ends within its air speed over its load in cells",
          "[air_motion][patrol]") {
    f32 away[2] = {0.0f, 0.0f};
    f32 load = 1.0f;
    for (const bool loaded : {false, true}) {
        World w;
        Unit& ferry = w.make("ferry", 30.0f, 128.0f);
        for (int i = 0; loaded && i < 20 && load < 2.0f; ++i) {
            ferry.add_cargo(w.make("tank", 30.0f + static_cast<f32>(i), 100.0f).entity_id());
            load = ferry.transport_load_factor(w.sim.entity_registry());
        }
        osc::sim::UnitCommand patrol;
        patrol.type = osc::sim::CommandType::Patrol;
        patrol.target_pos = {130.0f, 10.0f, 128.0f};
        ferry.push_command(patrol, true);
        tick_until([&] { w.sim.tick(); }, "the patrol ends", 900,
                   [&] { return ferry.command_queue().empty(); });
        const f32 dx = 130.0f - ferry.position().x;
        const f32 dz = 128.0f - ferry.position().z;
        away[loaded ? 1 : 0] = std::sqrt(dx * dx + dz * dz);
    }
    REQUIRE(load >= 2.0f);
    CHECK(away[1] <= std::ceil(10.0f / load) + 1.5f);
    CHECK(away[0] > away[1] + 2.0f);
}

TEST_CASE("An aircraft's aborted move makes for its stop point at once", "[air_motion]") {
    World w;
    Unit& a = w.make("gunship", 30.0f, 128.0f);
    World::move(a, 200.0f, 128.0f);
    for (int t = 0; t < 30; ++t) {
        w.sim.tick();
    }
    REQUIRE(a.navigator().busy());
    a.abort_move();
    CHECK(a.navigator().air_hold() != nullptr);
}

TEST_CASE("An aircraft whose move ends on its own makes for where it would be a second on, an "
          "order after it or none",
          "[air_motion][order-switch]") {
    const bool attack_after = GENERATE(false, true);
    World w(true);
    Unit& a = w.make("gunship", 30.0f, 128.0f);
    const Unit& tank = w.make("tank", 220.0f, 128.0f, 2);
    World::move(a, 100.0f, 128.0f);
    if (attack_after) {
        osc::sim::UnitCommand attack;
        attack.type = osc::sim::CommandType::Attack;
        attack.target_id = tank.entity_id();
        a.push_command(attack, false);
    }
    f32 last = a.position().x;
    f32 before = last;
    tick_until(
        [&] {
            before = last;
            last = a.position().x;
            w.sim.tick();
        },
        "the move ends", 300, [&] { return a.command_queue().empty(); });
    const f32 expected = last + 10.0f * (last - before);
    for (int t = 0; t < 100; ++t) {
        w.sim.tick();
    }
    CHECK(a.position().x == Approx(expected).margin(1.0f));
    if (attack_after) {
        CHECK(a.position().x > 105.0f);
    }
}

TEST_CASE("Staging platform index preserves unit_order_ tie-breaking across add_category and "
          "StateIO load",
          "[air_motion][save]") {
    osc::sim::BoneData skeleton;
    skeleton.bones.push_back({"root", {}, {}, -1, {}, {}});
    osc::sim::BoneInfo point;
    point.name = "Attachpoint01";
    point.parent_index = 0;
    point.local_position = point.world_position = {0.0f, 1.0f, 0.0f};
    skeleton.bones.push_back(point);

    World w;
    // Register a non-staging unit first, then a staging pad closer to the plane, then add
    // AIRSTAGINGPLATFORM to the earlier unit: staging_platforms_ must keep unit_order_ order.
    Unit& early = w.make("tank", 120.0f, 128.0f);
    early.set_bone_data(&skeleton);
    osc::sim::StagingRules rules;
    rules.scan_radius = 200.0f;
    early.set_staging_rules(rules);

    Unit& closer = w.make("pad", 40.0f, 128.0f);
    closer.set_bone_data(&skeleton);
    closer.set_staging_rules(rules);

    early.add_category("AIRSTAGINGPLATFORM");
    REQUIRE(w.sim.entity_registry().staging_platforms().size() == 2);
    CHECK(w.sim.entity_registry().staging_platforms()[0] == &early);
    CHECK(w.sim.entity_registry().staging_platforms()[1] == &closer);

    Unit& plane = w.make("gunship", 30.0f, 128.0f);
    plane.add_command_cap("RULEUCC_Dock");
    plane.set_fuel_use_time(100.0f);
    plane.set_fuel_ratio(0.1f);
    osc::sim::UnitCommand patrol;
    patrol.type = osc::sim::CommandType::Patrol;
    patrol.target_pos = {200.0f, 10.0f, 128.0f};
    plane.push_command(patrol, true);

    // Save before ticking, verify both original and loaded pick `early` (first in unit_order_).
    const auto bytes = osc::sim::save_sim_state(w.sim);
    World loaded;
    REQUIRE(osc::sim::load_sim_state(loaded.sim, bytes).empty());
    auto* l_early = static_cast<Unit*>(loaded.sim.entity_registry().find(early.entity_id()));
    auto* l_closer = static_cast<Unit*>(loaded.sim.entity_registry().find(closer.entity_id()));
    auto* l_plane = static_cast<Unit*>(loaded.sim.entity_registry().find(plane.entity_id()));
    REQUIRE(l_early != nullptr);
    REQUIRE(l_closer != nullptr);
    REQUIRE(l_plane != nullptr);
    l_early->set_bone_data(&skeleton);
    l_closer->set_bone_data(&skeleton);

    w.sim.tick();
    loaded.sim.tick();
    REQUIRE(!plane.command_queue().empty());
    CHECK(plane.command_queue().front().type == osc::sim::CommandType::Dock);
    CHECK(plane.command_queue().front().target_id == early.entity_id());

    REQUIRE(!l_plane->command_queue().empty());
    CHECK(l_plane->command_queue().front().type == osc::sim::CommandType::Dock);
    CHECK(l_plane->command_queue().front().target_id == early.entity_id());
}

TEST_CASE("Wave 9: parallel air flight prepass matches serial bit-for-bit across NavAir, Winged, "
          "Circle, and Run",
          "[air_motion][parallel]") {
    const auto run_sim = [&](bool force_serial) {
        World w(true);
        w.sim.set_force_serial_units(force_serial);
        w.sim.build_spatial_grid();
        // Enemy targets on ground and in air for Attack Run and Circle exercises.
        Unit& enemy_ground = w.make("tank", 190.0f, 128.0f, 2);
        Unit& enemy_air = w.make("gunship", 180.0f, 150.0f, 2);
        World::move(enemy_air, 120.0f, 170.0f);

        // Guarded friendly anchor so hovering gunships fly winged on guard.
        Unit& anchor = w.make("tank", 90.0f, 128.0f, 1);

        // 48 aircraft (> kUnitParallelThreshold = 32): mix of NavAir, Winged-guard, Circle, Run.
        std::vector<Unit*> planes;
        for (int i = 0; i < 48; ++i) {
            const f32 x = 25.0f + static_cast<f32>(i % 12) * 8.0f;
            const int row = i / 12;
            const f32 z = 40.0f + static_cast<f32>(row) * 28.0f;
            const int kind = i % 4;
            Unit& a = w.make((kind == 0 || kind == 3) ? "uea0102" : "gunship", x, z, 1);
            if (kind == 0) {
                // NavAir straight move with multi-waypoint queue.
                World::move(a, 210.0f, z + 15.0f, true);
                World::move(a, 230.0f, z + 35.0f, false);
            } else if (kind == 1) {
                // Hovering gunship guarding a unit -> AirCourse::Kind::Winged.
                osc::sim::UnitCommand guard;
                guard.type = osc::sim::CommandType::Guard;
                guard.target_id = anchor.entity_id();
                a.push_command(guard, true);
            } else if (kind == 2) {
                // Hovering gunship attacking ground target -> AirCourse::Kind::Circle.
                auto gun = std::make_unique<osc::sim::Weapon>();
                gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
                gun->max_range = 35.0f;
                gun->damage = 1.0f;
                gun->fire_clock = 10000;
                a.add_weapon(std::move(gun));
                osc::sim::UnitCommand atk;
                atk.type = osc::sim::CommandType::Attack;
                atk.target_id = enemy_ground.entity_id();
                a.push_command(atk, true);
            } else {
                // Winged fighter attacking air/ground target -> AirCourse::Kind::Run.
                auto gun = std::make_unique<osc::sim::Weapon>();
                gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
                gun->max_range = 35.0f;
                gun->damage = 1.0f;
                gun->fire_clock = 10000;
                a.add_weapon(std::move(gun));
                osc::sim::UnitCommand atk;
                atk.type = osc::sim::CommandType::Attack;
                atk.target_id = (i % 8 == 3) ? enemy_air.entity_id() : enemy_ground.entity_id();
                a.push_command(atk, true);
            }
            planes.push_back(&a);
        }

        std::vector<osc::u32> csums;
        for (int t = 0; t < 30; ++t) {
            w.sim.tick();
            csums.push_back(w.sim.beat_checksum().total());
        }
        std::vector<osc::u32> bits_out;
        for (const Unit* a : planes) {
            const auto& p = a->position();
            const auto& q = a->orientation();
            const auto& v = a->air_velocity();
            bits_out.push_back(std::bit_cast<osc::u32>(p.x));
            bits_out.push_back(std::bit_cast<osc::u32>(p.y));
            bits_out.push_back(std::bit_cast<osc::u32>(p.z));
            bits_out.push_back(std::bit_cast<osc::u32>(q.x));
            bits_out.push_back(std::bit_cast<osc::u32>(q.y));
            bits_out.push_back(std::bit_cast<osc::u32>(q.z));
            bits_out.push_back(std::bit_cast<osc::u32>(q.w));
            bits_out.push_back(std::bit_cast<osc::u32>(v.x));
            bits_out.push_back(std::bit_cast<osc::u32>(v.z));
            bits_out.push_back(std::bit_cast<osc::u32>(a->current_airspeed()));
        }
        return std::tuple{std::move(csums), std::move(bits_out)};
    };

    const auto [s_csums, s_bits] = run_sim(true);
    const auto [p_csums, p_bits] = run_sim(false);
    CHECK(p_csums == s_csums);
    CHECK(p_bits == s_bits);
}

TEST_CASE("An aircraft outside the playable area flies from where it is, not from the area's edge",
          "[air_motion][playable]") {
    const int kind = GENERATE(0, 1, 2);
    INFO((kind == 0 ? "playable area" : kind == 1 ? "an army that ignores it" : "no area"));
    World w;
    Unit& g = w.make("gunship", 32.0f, 72.0f);
    if (kind < 2) {
        w.sim.set_playable_rect(0.0f, 0.0f, 64.0f, 64.0f);
    }
    w.sim.get_army(0)->set_use_whole_map(kind == 1);
    g.set_position({32.0f, 20.0f, 72.0f});
    g.set_current_altitude(10.0f);
    World::move(g, 32.0f, 40.0f);
    const osc::sim::Vector3 start = g.position();
    tick_until([&] { w.sim.tick(); }, "the gunship moves", 30,
               [&] { return g.position().x != start.x || g.position().z != start.z; });
    CHECK(g.position().z > 70.0f);
}

TEST_CASE("An aircraft sent past the playable area's edge flies to the edge and its move ends "
          "there, or flies on for an army that ignores the area",
          "[air_motion][playable]") {
    const bool whole_map = GENERATE(false, true);
    const bool parallel = GENERATE(false, true);
    INFO((whole_map ? "an army that ignores the area" : "playable area")
         << (parallel ? ", in parallel" : ", serially"));
    World w;
    w.sim.set_force_serial_units(!parallel);
    std::vector<Unit*> planes;
    for (int i = 0; i < (parallel ? 40 : 1); ++i) {
        const f32 x = 4.0f + static_cast<f32>(i % 20) * 3.0f;
        const f32 z = i < 20 ? 40.0f : 30.0f;
        Unit& g = w.make("gunship", x, z);
        World::move(g, x, 100.0f);
        planes.push_back(&g);
    }
    w.sim.set_playable_rect(0.0f, 0.0f, 64.0f, 64.0f);
    w.sim.get_army(0)->set_use_whole_map(whole_map);
    tick_until([&] { w.sim.tick(); }, "the moves end", 300,
               [&] {
                   return std::all_of(planes.begin(), planes.end(),
                                      [](const Unit* g) { return g->command_queue().empty(); });
               });
    const f32 end = whole_map ? 100.0f : 64.0f;
    for (const Unit* g : planes) {
        CHECK(std::abs(g->position().z - end) <= 1.0f);
    }
}

TEST_CASE("An aircraft fighting an aircraft turns back off the map, and off the playable area "
          "unless its army ignores the area",
          "[air_motion][playable]") {
    const int kind = GENERATE(0, 1, 2);
    INFO((kind == 0 ? "off the map" : kind == 1 ? "off the area" : "off the area it ignores"));
    World w(true);
    Unit& fighter = w.make("fighter", 32.0f, 128.0f);
    Unit& foe = w.make("gunship", 60.0f, 128.0f, 2);
    REQUIRE(foe.layer() == "Air");
    if (kind > 0) {
        w.sim.set_playable_rect(0.0f, 0.0f, 256.0f, 64.0f);
    }
    w.sim.get_army(0)->set_use_whole_map(kind == 2);
    fighter.set_position(kind == 0 ? osc::sim::Vector3{-4.0f, 30.0f, 128.0f}
                                   : osc::sim::Vector3{32.0f, 30.0f, 80.0f});
    osc::sim::fly_attack_run(fighter, foe, w.sim, w.sim.terrain(), 0.1f);
    const bool back =
        fighter.air_combat().state == static_cast<osc::u8>(osc::sim::AirCombatMode::ReturnToMap);
    CHECK(back == (kind != 2));
}

TEST_CASE("A docked group given another order lifts off once the last of them has refuelled",
          "[air_motion][staging]") {
    osc::sim::BoneData skeleton;
    skeleton.bones.push_back({"root", {}, {}, -1, {}, {}});
    for (int i = 0; i < 4; ++i) {
        osc::sim::BoneInfo point;
        point.name = "Attachpoint0" + std::to_string(i + 1);
        point.parent_index = 0;
        point.local_position =
            point.world_position = {3.0f * static_cast<f32>(i) - 4.5f, 1.0f, 0.0f};
        skeleton.bones.push_back(point);
    }
    World w;
    Unit& pad = w.make("pad", 80.0f, 128.0f);
    pad.set_bone_data(&skeleton);
    std::vector<Unit*> planes;
    for (int i = 0; i < 4; ++i) {
        Unit& plane = w.make("gunship", 40.0f, 110.0f + 12.0f * static_cast<f32>(i));
        plane.set_air_class(true);
        planes.push_back(&plane);
    }
    Unit& straggler = *planes[2];
    // Holds the order too, behind a move it won't finish: nothing waits for it.
    Unit& busy = *planes[3];
    busy.set_speed_mult(0.01f);
    World::move(busy, 240.0f, 240.0f);
    osc::sim::UnitCommand dock;
    dock.type = osc::sim::CommandType::Dock;
    dock.command_id = 77;
    dock.target_id = pad.entity_id();
    dock.target_pos = pad.position();
    osc::sim::UnitCommand next;
    next.type = osc::sim::CommandType::Move;
    next.command_id = 78;
    next.target_pos = {200.0f, 10.0f, 128.0f};
    for (Unit* plane : planes) {
        plane->push_command(dock, plane != &busy);
        plane->push_command(next, false);
    }
    w.sim.tick();
    straggler.set_health(50.0f);

    const auto docking = [](const Unit& plane) {
        return plane.command_queue().front().type == osc::sim::CommandType::Dock;
    };
    for (int t = 0; t < 600; ++t) {
        w.sim.tick();
    }
    CHECK(straggler.transport_id() == pad.entity_id());
    for (const Unit* plane : {planes[0], planes[1]}) {
        CHECK(docking(*plane));
        CHECK(plane->transport_id() != pad.entity_id());
    }

    straggler.set_health(straggler.max_health());
    int left[3] = {0, 0, 0};
    int stopped = 0;
    int t = 0;
    tick_until(
        [&] {
            w.sim.tick();
            ++t;
            if (stopped == 0 && !straggler.has_unit_state("Refueling")) {
                stopped = t;
            }
            for (int i = 0; i < 3; ++i) {
                if (left[i] == 0 && !docking(*planes[static_cast<size_t>(i)])) {
                    left[i] = t;
                }
            }
        },
        "the group sets off", 300, [&] { return left[0] != 0 && left[1] != 0 && left[2] != 0; });
    CAPTURE(stopped, left[0], left[1], left[2]);
    CHECK(stopped == 25);
    CHECK(left[0] == 25);
    CHECK(left[1] == 25);
    CHECK(left[2] == 25);
}

TEST_CASE("An aircraft called to a staging platform waits for the others of its order to land",
          "[air_motion][staging]") {
    World w;
    Unit& pad = w.make("pad", 80.0f, 128.0f);
    Unit& landed = w.make("gunship", 40.0f, 120.0f);
    Unit& landing = w.make("gunship", 40.0f, 140.0f);
    // The pad holds the call behind a guard it never ends, so it doesn't run it.
    osc::sim::UnitCommand guard;
    guard.type = osc::sim::CommandType::Guard;
    guard.target_id = w.make("tank", 90.0f, 128.0f).entity_id();
    pad.push_command(guard, true);
    osc::sim::UnitCommand call;
    call.type = osc::sim::CommandType::TransportReverseLoad;
    call.command_id = 77;
    call.assigned_id = pad.entity_id();
    pad.push_command(call, false);
    osc::sim::UnitCommand next;
    next.type = osc::sim::CommandType::Move;
    next.target_pos = {200.0f, 10.0f, 128.0f};

    call.target_id = landing.entity_id();
    call.dock_wait = 10000;
    landing.push_command(call, true);
    call.target_id = landed.entity_id();
    call.dock_wait = 0;
    call.prepared = true;
    call.dock_phase = osc::sim::DockPhase::Docked;
    landed.push_command(call, true);
    landed.push_command(next, false);
    landing.set_unit_state("LandingOnPlatform", true);

    const auto run = [&](int ticks) {
        for (int i = 0; i < ticks; ++i) {
            pad.set_unit_state("TransportLoading", true);
            w.sim.tick();
        }
    };
    const auto waiting = [&] {
        return landed.command_queue().front().type == osc::sim::CommandType::TransportReverseLoad;
    };
    run(30);
    REQUIRE(landing.has_unit_state("LandingOnPlatform"));
    CHECK(waiting());
    landing.clear_commands();
    int t = 0;
    tick_until(
        [&] {
            run(1);
            ++t;
        },
        "the landed one sets off", 20, [&] { return !waiting(); });
    CAPTURE(t);
    CHECK(t == 7);
}

TEST_CASE("A staging platform that repairs with no order takes an aircraft to refuel, one with an "
          "order doesn't",
          "[air_motion][unit-state]") {
    osc::sim::BoneData skeleton;
    skeleton.bones.push_back({"root", {}, {}, -1, {}, {}});
    osc::sim::BoneInfo point;
    point.name = "Attachpoint01";
    point.parent_index = 0;
    point.local_position = point.world_position = {0.0f, 1.0f, 0.0f};
    skeleton.bones.push_back(point);
    const bool ordered = GENERATE(false, true);
    const bool patrols = GENERATE(false, true);
    CAPTURE(ordered, patrols);
    World w;
    // Made before the platform, whose own step ends a repair it has no order for
    Unit& plane = w.make("gunship", 30.0f, 128.0f);
    plane.set_air_class(true);
    plane.add_command_cap("RULEUCC_Dock");
    plane.set_fuel_use_time(100.0f);
    plane.set_fuel_ratio(0.1f);
    Unit& pad = w.make("pad", 80.0f, 128.0f);
    pad.set_bone_data(&skeleton);
    osc::sim::StagingRules rules;
    rules.scan_radius = 200.0f;
    pad.set_staging_rules(rules);
    const Unit& hurt = w.make("tank", 84.0f, 128.0f);
    if (ordered) {
        osc::sim::UnitCommand guard;
        guard.type = osc::sim::CommandType::Guard;
        guard.target_id = hurt.entity_id();
        pad.push_command(guard, true);
    }
    osc::sim::UnitCommand order;
    order.type = patrols ? osc::sim::CommandType::Patrol : osc::sim::CommandType::Dock;
    order.target_pos = pad.position();
    if (patrols) {
        order.target_pos = {200.0f, 10.0f, 128.0f};
    } else {
        order.target_id = pad.entity_id();
    }
    plane.push_command(order, true);
    const auto tick = [&] {
        if (!ordered) {
            pad.set_repair_target_id(hurt.entity_id());
        }
        w.sim.tick();
    };
    if (ordered) {
        bool docks = false;
        for (int t = 0; t < 150; ++t) {
            tick();
            REQUIRE_FALSE(pad.command_queue().empty());
            docks = docks || plane.has_unit_state("Refueling");
        }
        CHECK_FALSE(docks);
        CHECK_FALSE(plane.transport_id());
    } else {
        tick_until(tick, "the plane is taken aboard", 400,
                   [&] { return plane.transport_id() == pad.entity_id(); });
    }
}

TEST_CASE("An aircraft's horizontal motion event is CalcMoveAir's: near its goal it is Stopped "
          "or Stopping by its step against its top speed, far Cruise or TopSpeed",
          "[air_motion]") {
    const bool far = GENERATE(false, true);
    CAPTURE(far);
    World w;
    Unit& g = w.make("gunship", 60.0f, 128.0f);
    for (int t = 0; t < 20; ++t) {
        w.sim.tick();
    }
    World::move(g, far ? 160.0f : 63.0f, 128.0f);
    std::vector<Unit::MotionHorz> seen;
    for (int t = 0; t < 200; ++t) {
        w.sim.tick();
        const f32 dx = g.position().x - g.last_position().x;
        const f32 dz = g.position().z - g.last_position().z;
        INFO("tick " << t << " step " << std::sqrt(dx * dx + dz * dz));
        if (!far) {
            CHECK(g.motion_horz() != Unit::MotionHorz::Cruise);
            CHECK(g.motion_horz() != Unit::MotionHorz::TopSpeed);
        }
        if (seen.empty() || seen.back() != g.motion_horz()) {
            seen.push_back(g.motion_horz());
        }
    }
    CHECK(seen.back() == Unit::MotionHorz::Stopped);
    const bool topped =
        std::find(seen.begin(), seen.end(), Unit::MotionHorz::TopSpeed) != seen.end();
    CHECK(topped == far);
}
