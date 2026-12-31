// Hovering aircraft circling (roadmap item 6): Moho's CalcCirclingOrientation.
// A gunship handed its target circles it at its weapon's reach, facing it;
// a drone circles what it works on. HoverOverAttack aircraft, and winged
// ones, never circle.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "blueprints/footprint.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/air_combat.hpp"
#include "sim/army_brain.hpp"
#include "sim/bone_data.hpp"
#include "sim/projectile.hpp"
#include "sim/saved_game.hpp"
#include "sim/sim_random.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "support/moho_predict.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lua.h>
}

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <deque>
#include <memory>
#include <set>
#include <string>
#include <vector>

using osc::f32;
using osc::u32;
using osc::sim::AirCombatRules;
using osc::sim::AirCombatState;
using osc::sim::CirclingInput;
using osc::sim::SimRandom;
using osc::sim::Unit;
using osc::sim::Vector3;
using osc::test::tick_until;

namespace {

constexpr f32 kPi = 3.14159265f;

f32 wrap(f32 a) {
    while (a > kPi) a -= 2.0f * kPi;
    while (a < -kPi) a += 2.0f * kPi;
    return a;
}

/// `size` square, its height rising one a unit eastward (x) when `slope`,
/// else flat at 10; under `water` if that is above 0.
std::unique_ptr<osc::map::Terrain> terrain(u32 size, bool slope, f32 water = 0.0f) {
    std::vector<osc::u16> heights(static_cast<size_t>(size + 1) * (size + 1), 1280);
    if (slope)
        for (size_t z = 0; z <= size; ++z)
            for (size_t x = 0; x <= size; ++x)
                heights[z * (size + 1) + x] = static_cast<osc::u16>(x * 128);
    osc::map::Heightmap hm(size, size, 1.0f / 128.0f, std::move(heights));
    return std::make_unique<osc::map::Terrain>(std::move(hm), water, water > 0.0f);
}

/// SCMP_009 where the drone-assist probe ran, moved 600 west and 300 north.
std::unique_ptr<osc::map::Terrain> probe_ground() {
    std::vector<osc::u16> heights(static_cast<size_t>(129) * 129, 2391);
    heights[47 * 129 + 68] = 2390;
    heights[52 * 129 + 68] = 2390;
    osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
    return std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false);
}

/// A sim on a flat 128 map with Moho-like gunships ('gunship'; 'steady'
/// never changes its way round), one that hovers over its target
/// ('hoverer'), a winged one ('plane') and a drone.
struct World {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    explicit World(std::unique_ptr<osc::map::Terrain> ground = terrain(128, false)) {
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 7;
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        sim.set_terrain(std::move(ground));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_game_setup(game);
        lua_State* L = state.raw();
        const std::string airframe =
            "CanFly = true, MaxAirspeed = 12, MinAirspeed = 3, StartTurnDistance = 5,"
            " KMove = 0.8, KMoveDamping = 2, KTurn = 0.8, KTurnDamping = 1.5";
        const std::string gunship_air = airframe + ", BankFactor = 0.1";
        // return {BlueprintId = '<id>', <body>, Air = {<air>}}
        const auto blueprint = [](const char* id, const std::string& air) {
            std::string s = "return {BlueprintId = '";
            s += id;
            s += "', Categories = {'AIR', 'MOBILE'}, Defense = {MaxHealth = 100},"
                 " SizeX = 2, SizeZ = 2, Footprint = {SizeX = 2, SizeZ = 2},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 10, Elevation = 10}, Air = {";
            s += air;
            s += "}}";
            return s;
        };
        for (
            const std::string& bp : {
                blueprint("gunship", gunship_air),
                blueprint("steady", gunship_air + ", CirclingDirChange = false"),
                blueprint("hoverer", gunship_air + ", HoverOverAttack = true"),
                blueprint("plane", gunship_air + ", Winged = true"),
                blueprint("banker", airframe + ", Winged = true, BankFactor = 2"),
                blueprint("flatwing", airframe + ", Winged = true, BankFactor = 0"),
                blueprint("gunfwd", gunship_air + ", BankForward = true"),
                blueprint("nomin", "CanFly = true, MaxAirspeed = 12, StartTurnDistance = 5,"
                                   " KMove = 0.8, KMoveDamping = 2, KTurn = 0.8,"
                                   " KTurnDamping = 1.5, BankFactor = 0.1,"
                                   " CirclingDirChange = false"),
                blueprint("drone", "CanFly = true, MaxAirspeed = 4, MinAirspeed = 3,"
                                   " StartTurnDistance = 5, KMove = 1, KMoveDamping = 1.2"),
                // An engineering drone: it repairs what it guards (REPAIR, a
                // build rate), as the UEF commander's does
                std::string(
                    "return {BlueprintId = 'repairdrone', Categories = {'AIR', 'MOBILE', 'REPAIR'},"
                    " Defense = {MaxHealth = 100}, SizeX = 1, SizeZ = 1,"
                    " Footprint = {SizeX = 1, SizeZ = 1}, Economy = {BuildRate = 5,"
                    " MaxBuildDistance = 4}, Physics = {MotionType = 'RULEUMT_Air', Elevation = 10,"
                    " MaxSpeed = 6},"
                    " Air = {CanFly = true, MaxAirspeed = 6, MinAirspeed = 3, StartTurnDistance = "
                    "5,"
                    " KMove = 1, KMoveDamping = 1.2}}"),
                // Cybran's build drone, URA0001, and a structure for it to mend
                std::string(
                    "return {BlueprintId = 'buildbot', Categories = {'AIR', 'MOBILE', 'REPAIR'},"
                    " Defense = {MaxHealth = 30}, SizeX = 0.25, SizeY = 0.25, SizeZ = 0.25,"
                    " Economy = {BuildRate = 0, MaxBuildDistance = 100},"
                    " General = {CommandCaps = {RULEUCC_Guard = true, RULEUCC_Repair = true}},"
                    " Physics = {MotionType = 'RULEUMT_Air', Elevation = 3, MaxSpeed = 20.5},"
                    " Air = {CanFly = true, CirclingElevationChangeRatio = 0.5,"
                    " CirclingRadiusVsAirMult = 0.66, KLift = 3, KLiftDamping = 1, KMove = 4,"
                    " KMoveDamping = 1, KTurn = 4, KTurnDamping = 2, LiftFactor = 7,"
                    " MaxAirspeed = 8, MinAirspeed = 8, StartTurnDistance = 5, BankFactor = 0.1}}"),
                std::string(
                    "return {BlueprintId = 'offbot', Categories = {'AIR', 'MOBILE', 'REPAIR'},"
                    " Defense = {MaxHealth = 30}, SizeX = 0.25, SizeY = 0.25, SizeZ = 0.25,"
                    " CollisionOffsetX = 0.2, CollisionOffsetZ = -0.3,"
                    " Economy = {BuildRate = 0, MaxBuildDistance = 100},"
                    " General = {CommandCaps = {RULEUCC_Guard = true, RULEUCC_Repair = true}},"
                    " Physics = {MotionType = 'RULEUMT_Air', Elevation = 3, MaxSpeed = 20.5},"
                    " Air = {CanFly = true, CirclingElevationChangeRatio = 0.5,"
                    " CirclingRadiusVsAirMult = 0.66, KLift = 3, KLiftDamping = 1, KMove = 4,"
                    " KMoveDamping = 1, KTurn = 4, KTurnDamping = 2, LiftFactor = 7,"
                    " MaxAirspeed = 8, MinAirspeed = 8, StartTurnDistance = 5, BankFactor = 0.1}}"),
                std::string("return {BlueprintId = 'wall', Categories = {'STRUCTURE'},"
                            " Defense = {MaxHealth = 600}, SizeX = 0.6, SizeZ = 0.4,"
                            " Economy = {BuildTime = 125, BuildCostMass = 75,"
                            " BuildCostEnergy = 750}, Physics = {MotionType = 'RULEUMT_None'}}"),
                std::string(
                    "return {BlueprintId = 'tank', Categories = {'LAND', 'MOBILE'},"
                    " Defense = {MaxHealth = 100}, SizeX = 1, SizeZ = 1,"
                    " Economy = {BuildTime = 100, BuildCostMass = 50, BuildCostEnergy = 100},"
                    " Footprint = {SizeX = 1, SizeZ = 1},"
                    " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 2}}"),
            }) {
            REQUIRE(state.do_string(bp).ok());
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
             {"gunship", "steady", "hoverer", "plane", "banker", "flatwing", "gunfwd", "nomin",
              "drone", "repairdrone", "buildbot", "offbot", "wall", "tank"}) {
            lua_pushstring(L, id);
            lua_getglobal(L, "Plain");
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0);
    }

    /// A second army, ARMY_1's enemy, in a game no one wins.
    void foe() {
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_victory_condition("sandbox");
    }

    Unit* make(const char* bp, f32 x, f32 z, int army = 1) {
        REQUIRE(state
                    .do_string("made = CreateUnit('" + std::string(bp) + "', " +
                               std::to_string(army) + ", " + std::to_string(x) + ", 20, " +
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

    /// A gun of reach `range` that holds its fire (no scripts to fire it).
    static void arm(Unit& u, f32 range) {
        auto gun = std::make_unique<osc::sim::Weapon>();
        gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
        gun->max_range = range;
        gun->damage = 10.0f;
        u.add_weapon(std::move(gun));
    }

    static void attack_ground(Unit& u, Vector3 at) {
        osc::sim::UnitCommand cmd;
        cmd.type = osc::sim::CommandType::Attack;
        cmd.target_pos = at;
        u.push_command(cmd, true);
    }

    static void attack(Unit& u, const Unit& target) {
        osc::sim::UnitCommand cmd;
        cmd.type = osc::sim::CommandType::Attack;
        cmd.target_id = target.entity_id();
        cmd.target_pos = target.position();
        u.push_command(cmd, true);
    }

    void tick(Unit& u) {
        for (const auto& w : u.weapons()) w->fire_clock = 1000000;
        sim.tick();
    }
};

bool engaged(const Unit& u) {
    return !u.command_queue().empty() && u.command_queue().front().engaged;
}

f32 flat_dist(const Unit& u, Vector3 at) {
    return std::hypot(u.position().x - at.x, u.position().z - at.z);
}

} // namespace

TEST_CASE("circling_draws: Moho's re-pick, only past its timeout", "[air_circling]") {
    AirCombatRules r;
    AirCombatState st;
    SimRandom rng(11);
    st.timeout_tick = 50;
    circling_draws(st, r, 10.0f, 50, rng);
    CHECK(st.circle_radius_ratio == 1.0f); // not yet
    CHECK(st.circle_elevation == 0.0f);
    bool both_ways[2] = {false, false};
    for (u32 tick = 51; tick < 2000; ++tick) {
        const u32 before = st.timeout_tick;
        circling_draws(st, r, 10.0f, tick, rng);
        if (tick <= before) continue;
        CHECK(st.circle_radius_ratio >= 0.6f);
        CHECK(st.circle_radius_ratio < 0.9f);
        CHECK(std::abs(st.circle_elevation) <= 2.5f); // 0.25 x 10
        // CirclingFlightChangeFrequency 2: 20 to (not) 40 ticks on.
        CHECK(st.timeout_tick >= tick + 20);
        CHECK(st.timeout_tick < tick + 40);
        both_ways[st.circle_reverse ? 1 : 0] = true;
    }
    CHECK(both_ways[0]);
    CHECK(both_ways[1]);

    // The ticks are floored: 1.55 s is 15 to 31 ticks.
    r.circling_change_frequency = 1.55f;
    for (u32 i = 0; i < 200; ++i) {
        st.timeout_tick = 0;
        circling_draws(st, r, 10.0f, 1, rng);
        CHECK(st.timeout_tick >= 1 + 15);
        CHECK(st.timeout_tick < 1 + 31);
    }

    // Without CirclingDirChange the way round stays, and one draw fewer is
    // made: the next draw is the one the other stream made a draw later.
    r.circling_dir_change = false;
    SimRandom a(5);
    SimRandom b(5);
    AirCombatState sa;
    sa.circle_reverse = true;
    circling_draws(sa, r, 10.0f, 1, a);
    CHECK(sa.circle_reverse);
    for (int i = 0; i < 3; ++i) b.next_u32();
    CHECK(a.next_u32() == b.next_u32());
}

TEST_CASE("circling_draws: the height and the radius are CRandomStream::FRand's",
          "[air_circling]") {
    AirCombatRules r;
    AirCombatState st;
    SimRandom rng;
    rng.set_mt19937(true);
    rng.seed(15);
    circling_draws(st, r, 10.0f, 1, rng);
    CHECK(st.circle_reverse);
    CHECK(st.circle_elevation == 0x1.916208p+0f);
    CHECK(st.circle_radius_ratio == 0x1.4eadacp-1f);
    CHECK(st.timeout_tick == 32u);
}

TEST_CASE("circling_steer in Moho's float order: Wm3's normalizing, MultQuadVec by its yaw "
          "quaternions, VecSetLength",
          "[air_circling]") {
    const auto flat = terrain(128, false);
    CirclingInput in;
    in.position = {50.3f, 31.7f, 40.2f};
    in.center = {57.9f, 0.0f, 63.1f};
    in.radius = 11.37f;
    in.min_airspeed = 8.0f;
    in.max_airspeed = 8.0f;
    in.height = 3.2f;
    const auto right = osc::sim::circling_steer(in, flat.get());
    CHECK(right.toward.x == 0x1.428b3cp-2f);
    CHECK(right.toward.z == 0x1.e5f008p-1f);
    CHECK(right.velocity.x == 0x1.50fb18p+1f);
    CHECK(right.velocity.y == -0x1.9a50dp+2f);
    CHECK(right.velocity.z == 0x1.ff73fp+1f);
    in.reverse = true;
    const auto left = osc::sim::circling_steer(in, flat.get());
    CHECK(left.velocity.x == 0x1.1d79fp-2f);
    CHECK(left.velocity.y == -0x1.9a50dp+2f);
    CHECK(left.velocity.z == 0x1.31b924p+2f);
}

TEST_CASE("circling_steer: a step round the circle, at its height over the terrain there",
          "[air_circling]") {
    const auto slope = terrain(128, true);
    CirclingInput in;
    in.position = {50.0f, 30.0f, 40.0f};
    in.center = {50.0f, 0.0f, 60.0f}; // due north (+z)
    in.radius = 15.0f;
    in.min_airspeed = 3.0f;
    in.max_airspeed = 12.0f;
    in.height = 10.0f;

    const auto out = osc::sim::circling_steer(in, slope.get());
    // On the circle, and a step to one side of the aircraft's bearing: by
    // default Moho's +90 degree yaw of the way to the centre, (0, 1) to (1, 0).
    CHECK(std::abs(std::hypot(out.aim.x - 50.0f, out.aim.z - 60.0f) - 15.0f) < 1e-3f);
    CHECK(out.aim.x > 50.0f);
    // Nose at the centre.
    CHECK(std::abs(wrap(out.facing - 0.0f)) < 1e-5f);
    // Height: 10 over the terrain at the aim's nearest whole x.
    CHECK(out.aim.y == 10.0f + std::nearbyint(out.aim.x));
    // At most MaxAirspeed, straight at the aim.
    const f32 speed = std::sqrt(out.velocity.x * out.velocity.x + out.velocity.y * out.velocity.y +
                                out.velocity.z * out.velocity.z);
    CHECK(std::abs(speed - 12.0f) < 1e-3f);

    // The other way round (the -90 degree yaw), the other side.
    in.reverse = true;
    CHECK(osc::sim::circling_steer(in, slope.get()).aim.x < 50.0f);

    // No MinAirspeed: the circle's nearest point, no step round.
    in.min_airspeed = 0.0f;
    const auto still = osc::sim::circling_steer(in, slope.get());
    CHECK(std::abs(still.aim.x - 50.0f) < 1e-4f);
    CHECK(std::abs(still.aim.z - 45.0f) < 1e-4f);

    // Close by, slower than MaxAirspeed: just the way to the aim.
    in.position = {50.0f, still.aim.y, 44.0f};
    const auto near = osc::sim::circling_steer(in, slope.get());
    CHECK(std::abs(near.velocity.z - 1.0f) < 1e-4f);

    // Overhead, it takes due east as the way to the centre.
    in.position = in.center;
    CHECK(std::abs(wrap(osc::sim::circling_steer(in, slope.get()).facing - kPi / 2)) < 1e-5f);
}

TEST_CASE("circling_steer: over water, its height is over the surface, unless it flies in water",
          "[air_circling]") {
    const auto shore = terrain(128, true, 50.0f);
    CirclingInput in;
    in.position = {30.0f, 70.0f, 40.0f};
    in.center = {30.0f, 0.0f, 60.0f};
    in.radius = 15.0f;
    in.min_airspeed = 3.0f;
    in.max_airspeed = 12.0f;
    in.height = 10.0f;

    CHECK(osc::sim::circling_steer(in, shore.get()).aim.y == 60.0f);
    in.fly_in_water = true;
    const auto under = osc::sim::circling_steer(in, shore.get());
    CHECK(under.aim.y == 10.0f + std::nearbyint(under.aim.x));

    in.position.x = 90.0f;
    in.center.x = 90.0f;
    for (const bool fly_in_water : {false, true}) {
        in.fly_in_water = fly_in_water;
        const auto land = osc::sim::circling_steer(in, shore.get());
        CHECK(land.aim.y == 10.0f + std::nearbyint(land.aim.x));
    }
}

TEST_CASE("Only a hovering flier circles: not winged, not HoverOverAttack, not under "
          "construction",
          "[air_circling]") {
    World w;
    CHECK(osc::sim::circles(*w.make("gunship", 20.0f, 20.0f)));
    CHECK_FALSE(osc::sim::circles(*w.make("plane", 30.0f, 20.0f)));
    CHECK_FALSE(osc::sim::circles(*w.make("hoverer", 40.0f, 20.0f)));
    Unit& built = *w.make("gunship", 50.0f, 20.0f);
    built.set_is_being_built(true);
    CHECK_FALSE(osc::sim::circles(built));
    // The blueprint's fields, and Moho's defaults for those it leaves out.
    const AirCombatRules& r = w.make("steady", 60.0f, 20.0f)->air_combat_rules();
    CHECK_FALSE(r.circling_dir_change);
    CHECK(r.circling_min_airspeed == 3.0f);
    CHECK(r.circling_turn_mult == 3.0f);
    CHECK(r.circling_radius_min == 0.6f);
    CHECK(r.circling_radius_max == 0.9f);
    CHECK(r.bank_factor == 0.1f);
    CHECK(w.make("gunship", 70.0f, 20.0f)->air_combat_rules().circling_dir_change);
}

TEST_CASE("A gunship handed a ground target circles it within its weapon's reach, facing it, "
          "at its attack height",
          "[air_circling]") {
    World w;
    Unit& g = *w.make("gunship", 20.0f, 64.0f);
    World::arm(g, 22.0f);
    const Vector3 at{64.0f, 10.0f, 64.0f};
    World::attack_ground(g, at);
    tick_until([&] { w.tick(g); }, "the gunship engages", 300, [&] { return engaged(g); });

    for (int t = 0; t < 100; ++t) w.tick(g); // settle onto the circle
    f32 nearest = 1e9f;
    f32 farthest = 0.0f;
    f32 worst_facing = 0.0f;
    f32 path = 0.0f;
    f32 low = 1e9f;
    f32 high = -1e9f;
    Vector3 last = g.position();
    for (int t = 0; t < 300; ++t) {
        w.tick(g);
        const Vector3 p = g.position();
        nearest = std::min(nearest, flat_dist(g, at));
        farthest = std::max(farthest, flat_dist(g, at));
        const f32 bearing = std::atan2(at.x - p.x, at.z - p.z);
        worst_facing = std::max(worst_facing, std::abs(wrap(bearing - g.heading())));
        path += std::hypot(p.x - last.x, p.z - last.z);
        low = std::min(low, p.y);
        high = std::max(high, p.y);
        last = p;
    }
    INFO("nearest " << nearest << " farthest " << farthest << " facing " << worst_facing << " path "
                    << path << " y " << low << ".." << high);
    CHECK(engaged(g));
    CHECK(nearest > 0.6f * 22.0f - 2.0f);
    CHECK(farthest < 0.9f * 22.0f + 2.0f);
    CHECK(worst_facing < 0.35f);
    CHECK(path > 15.0f); // it moves, unlike a parked attacker
    // AttackElevation (its Elevation, 10) +- a quarter, over the ground at 10.
    CHECK(low > 20.0f - 2.5f - 0.5f);
    CHECK(high < 20.0f + 2.5f + 0.5f);
    CHECK(g.air_combat().flying);
}

TEST_CASE("Without CirclingDirChange a gunship goes round one way only", "[air_circling]") {
    World w;
    Unit& g = *w.make("steady", 20.0f, 64.0f);
    World::arm(g, 22.0f);
    const Vector3 at{64.0f, 10.0f, 64.0f};
    World::attack_ground(g, at);
    tick_until([&] { w.tick(g); }, "the gunship engages", 300, [&] { return engaged(g); });
    for (int t = 0; t < 100; ++t) w.tick(g);
    f32 net = 0.0f;
    f32 total = 0.0f;
    f32 angle = std::atan2(g.position().x - at.x, g.position().z - at.z);
    for (int t = 0; t < 300; ++t) {
        w.tick(g);
        const f32 now = std::atan2(g.position().x - at.x, g.position().z - at.z);
        const f32 step = wrap(now - angle);
        net += step;
        total += std::abs(step);
        angle = now;
    }
    INFO("net " << net << " total " << total);
    CHECK(std::abs(net) > 2.0f);
    CHECK(std::abs(net) > 0.95f * total);
}

TEST_CASE("A gunship without MinAirspeed goes round its target by a MaxAirspeed's step",
          "[air_circling]") {
    World w;
    Unit& g = *w.make("nomin", 20.0f, 64.0f);
    World::arm(g, 22.0f);
    const Vector3 at{64.0f, 10.0f, 64.0f};
    World::attack_ground(g, at);
    tick_until([&] { w.tick(g); }, "the gunship engages", 300, [&] { return engaged(g); });
    for (int t = 0; t < 100; ++t) {
        w.tick(g);
    }
    f32 net = 0.0f;
    f32 angle = std::atan2(g.position().x - at.x, g.position().z - at.z);
    for (int t = 0; t < 300; ++t) {
        w.tick(g);
        const f32 now = std::atan2(g.position().x - at.x, g.position().z - at.z);
        net += wrap(now - angle);
        angle = now;
    }
    INFO("net " << net);
    CHECK(std::abs(net) > 2.0f);
}

TEST_CASE("A HoverOverAttack aircraft flies on past its reach and hangs over its target rather "
          "than circle",
          "[air_circling]") {
    World w;
    Unit& h = *w.make("hoverer", 20.0f, 64.0f);
    World::arm(h, 22.0f);
    Vector3 at{64.5f, 10.0f, 64.5f};
    SECTION("a point on the ground") {
        World::attack_ground(h, at);
    }
    SECTION("a unit") {
        const Unit& target = *w.make("tank", 64.0f, 64.0f);
        at = target.position();
        World::attack(h, target);
    }
    tick_until([&] { w.tick(h); }, "the hoverer comes within its reach", 300,
               [&] { return flat_dist(h, at) < 22.0f; });
    f32 nearest = 1e9f;
    Vector3 last = h.position();
    for (int t = 0; t < 300; ++t) {
        last = h.position();
        w.tick(h);
        nearest = std::min(nearest, flat_dist(h, at));
    }
    INFO("nearest " << nearest << " final " << flat_dist(h, at));
    CHECK(nearest < 1.0f);
    CHECK(flat_dist(h, at) < 1.0f);
    CHECK(flat_dist(h, last) < 0.02f);
    CHECK_FALSE(h.air_combat().flying);
}

TEST_CASE("Once its attack engages, an aircraft's AutoInitiateAttackCommand weapon holds the "
          "target outside its arc",
          "[air_circling]") {
    World w;
    w.foe();
    Unit& g = *w.make("gunship", 20.0f, 64.0f);
    World::arm(g, 22.0f);
    osc::sim::Weapon& gun = *g.weapons()[0];
    gun.heading_arc_range = 30.0f;
    gun.auto_initiate_attack_command = true;
    const Unit& target = *w.make("tank", 40.0f, 64.0f, 2);
    World::attack(g, target);
    tick_until([&] { w.tick(g); }, "its attack engages", 300, [&] { return engaged(g); });
    for (int t = 0; t < 60; ++t) {
        w.tick(g);
        if (t >= 2) {
            INFO("tick " << t);
            REQUIRE(gun.target_entity_id == target.entity_id());
        }
    }
}

TEST_CASE("A unit that can't fly stops at its weapon's reach of its attack target",
          "[air_circling]") {
    World w;
    Unit& g = *w.make("tank", 20.0f, 64.0f);
    World::arm(g, 22.0f);
    Vector3 at{64.5f, 10.0f, 64.5f};
    SECTION("a point on the ground") {
        World::attack_ground(g, at);
    }
    SECTION("a unit") {
        const Unit& target = *w.make("tank", 64.0f, 64.0f);
        at = target.position();
        World::attack(g, target);
    }
    tick_until([&] { w.tick(g); }, "the tank comes within its reach", 600,
               [&] { return flat_dist(g, at) < 22.0f; });
    f32 nearest = 1e9f;
    for (int t = 0; t < 100; ++t) {
        w.tick(g);
        nearest = std::min(nearest, flat_dist(g, at));
    }
    INFO("nearest " << nearest);
    CHECK(nearest > 20.0f);
    CHECK_FALSE(g.navigator().busy());
}

namespace {

/// A skeleton whose bones past its root, at `at`, are its target bones.
osc::sim::BoneData target_bones(const std::vector<Vector3>& at) {
    osc::sim::BoneData bd;
    bd.bones.emplace_back();
    for (const Vector3& p : at) {
        osc::sim::BoneInfo b;
        b.parent_index = 0;
        b.local_position = p;
        b.world_position = p;
        bd.target_bones.push_back(static_cast<osc::i32>(bd.bones.size()));
        bd.bones.push_back(b);
    }
    return bd;
}

osc::sim::UnitCommand attack_order(const Unit& target) {
    osc::sim::UnitCommand cmd;
    cmd.type = osc::sim::CommandType::Attack;
    cmd.target_id = target.entity_id();
    cmd.target_pos = target.position();
    return cmd;
}

} // namespace

TEST_CASE("A gunship circles its order's target point on a unit, not the unit's centre",
          "[air_circling]") {
    World w;
    w.foe();
    Unit& g = *w.make("steady", 20.0f, 64.0f);
    World::arm(g, 22.0f);
    Unit& target = *w.make("tank", 64.0f, 64.0f, 2);
    const osc::sim::BoneData bones = target_bones({{8.0f, 0.0f, 0.0f}});
    target.set_bone_data(&bones);
    const Vector3 bow = target.target_point(0);
    REQUIRE(bow.x == 72.0f);
    REQUIRE(w.sim.route_command({g.entity_id()}, attack_order(target), true) != 0);
    tick_until([&] { w.tick(g); }, "the gunship engages", 300, [&] { return engaged(g); });

    for (int t = 0; t < 100; ++t) {
        w.tick(g);
    }
    f32 nearest = 1e9f;
    f32 farthest = 0.0f;
    for (int t = 0; t < 300; ++t) {
        w.tick(g);
        nearest = std::min(nearest, flat_dist(g, bow));
        farthest = std::max(farthest, flat_dist(g, bow));
    }
    INFO("nearest " << nearest << " farthest " << farthest);
    CHECK(nearest > 0.6f * 22.0f - 2.0f);
    CHECK(farthest < 0.9f * 22.0f + 2.0f);
}

TEST_CASE("An attack order draws its target point once, for all its units", "[air_circling]") {
    World w;
    w.foe();
    const Unit& a = *w.make("gunship", 20.0f, 60.0f);
    const Unit& b = *w.make("gunship", 20.0f, 68.0f);
    Unit& target = *w.make("tank", 64.0f, 64.0f, 2);
    const osc::sim::BoneData bones = target_bones(
        {{0.0f, 0.0f, 3.0f}, {0.0f, 0.0f, -3.0f}, {1.0f, 0.0f, 0.0f}, {-1.0f, 0.0f, 0.0f}});
    target.set_bone_data(&bones);
    std::set<osc::i32> drawn;
    osc::sim::UnitCommand stop;
    stop.type = osc::sim::CommandType::Stop;
    for (int i = 0; i < 8; ++i) {
        w.sim.route_command({a.entity_id(), b.entity_id()}, stop, true);
        REQUIRE(w.sim.route_command({a.entity_id(), b.entity_id()}, attack_order(target), true) !=
                0);
        const osc::i32 point = a.command_queue().front().target_point;
        CHECK(b.command_queue().front().target_point == point);
        drawn.insert(point);
    }
    CHECK(*drawn.begin() >= 0);
    CHECK(drawn.size() > 1);
}

TEST_CASE("A drone at work circles what it repairs at StartTurnDistance's ratio; it stops "
          "when the work does",
          "[air_circling]") {
    World w;
    Unit& patient = *w.make("tank", 64.0f, 64.0f);
    Unit& d = *w.make("repairdrone", 66.0f, 64.0f);
    // Its repair order: Moho repairs only under one (CUnitRepairTask).
    osc::sim::UnitCommand repair;
    repair.type = osc::sim::CommandType::Repair;
    repair.target_id = patient.entity_id();
    repair.target_pos = patient.position();
    d.push_command(repair, true);
    const auto hurt = [&] { patient.set_health(1.0f); }; // work that never ends
    for (int t = 0; t < 60; ++t) {
        hurt();
        w.tick(d);
    }
    REQUIRE(d.is_repairing());
    f32 nearest = 1e9f;
    f32 farthest = 0.0f;
    for (int t = 0; t < 200; ++t) {
        hurt();
        w.tick(d);
        nearest = std::min(nearest, flat_dist(d, patient.position()));
        farthest = std::max(farthest, flat_dist(d, patient.position()));
    }
    INFO("nearest " << nearest << " farthest " << farthest);
    CHECK(nearest > 0.6f * 5.0f - 1.0f);
    CHECK(farthest < 0.9f * 5.0f + 1.0f);
    CHECK(d.air_combat().flying);

    d.clear_commands(); // stopped: the repair ends with its order
    w.tick(d);
    w.tick(d);
    CHECK_FALSE(d.is_repairing());
    CHECK_FALSE(d.air_combat().flying);
    CHECK(d.air_combat().circle_radius_ratio == 1.0f); // drawn again next time
}

TEST_CASE("A game saved while a gunship circles loads and goes on as the original",
          "[air_circling]") {
    World a;
    Unit& g = *a.make("gunship", 20.0f, 64.0f);
    World::arm(g, 22.0f);
    World::attack_ground(g, {64.0f, 10.0f, 64.0f});
    a.sim.set_recording(true);
    tick_until([&] { a.tick(g); }, "the gunship engages", 300, [&] { return engaged(g); });
    for (int t = 0; t < 45; ++t) a.tick(g);
    REQUIRE(g.air_combat().circle_radius_ratio != 1.0f);
    const f32 saved_ratio = g.air_combat().circle_radius_ratio;
    const osc::sim::SavedGame save = osc::sim::save_game(a.sim, "circling");
    REQUIRE_FALSE(save.snapshot.empty());
    World b;
    b.make("gunship", 20.0f, 64.0f);
    const std::string err = osc::sim::load_snapshot(b.sim, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    Unit* loaded = nullptr;
    b.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
        if (e.entity_id() == g.entity_id()) loaded = static_cast<Unit*>(&e);
    });
    REQUIRE(loaded);
    for (int t = 0; t < 120; ++t) {
        a.tick(g);
        b.tick(*loaded);
        INFO("tick " << t);
        REQUIRE(b.sim.compute_sync_checksum() == a.sim.compute_sync_checksum());
    }
    CHECK(loaded->position().x == g.position().x);
    CHECK(loaded->position().z == g.position().z);
    CHECK(loaded->air_combat().circle_radius_ratio == g.air_combat().circle_radius_ratio);
    CHECK(g.air_combat().circle_radius_ratio != saved_ratio);
}

TEST_CASE("A circling gunship given a move stops circling and flies it", "[air_circling]") {
    World w;
    Unit& g = *w.make("gunship", 20.0f, 64.0f);
    World::arm(g, 22.0f);
    World::attack_ground(g, {64.0f, 10.0f, 64.0f});
    tick_until([&] { w.tick(g); }, "the gunship engages", 300, [&] { return engaged(g); });
    for (int t = 0; t < 40; ++t) w.tick(g);
    REQUIRE(g.air_combat().flying);
    osc::sim::UnitCommand move;
    move.type = osc::sim::CommandType::Move;
    move.target_pos = {110.0f, 20.0f, 110.0f};
    g.push_command(move, true); // replaces the attack
    w.tick(g);
    w.tick(g);
    CHECK_FALSE(g.air_combat().flying);
    CHECK(g.air_combat().timeout_tick == 0);
    tick_until([&] { w.tick(g); }, "the gunship finishes its move", 400,
               [&] { return g.command_queue().empty(); });
    CHECK(flat_dist(g, {110.0f, 0.0f, 110.0f}) < 6.0f);
}

namespace {

void begin_guard(Unit& u) {
    osc::sim::UnitCommand cmd;
    cmd.type = osc::sim::CommandType::Guard;
    cmd.begun = true;
    u.push_command(cmd, true);
}

void guard(Unit& u, const Unit& what) {
    osc::sim::UnitCommand cmd;
    cmd.type = osc::sim::CommandType::Guard;
    cmd.target_id = what.entity_id();
    cmd.target_pos = what.position();
    u.push_command(cmd, true);
}

} // namespace

TEST_CASE("A gunship guarding with nothing to do flies as a winged one: nose first onto what it "
          "guards, slowing to rest there, never circling",
          "[air_circling]") {
    World w;
    Unit& charge = *w.make("plane", 64.0f, 64.0f);
    charge.set_is_being_built(true); // stays put: it neither flies nor lands
    Unit& g = *w.make("gunship", 30.0f, 64.0f);
    guard(g, charge);
    w.tick(g);
    CHECK(osc::sim::flies_winged_on_guard(g));
    CHECK_FALSE(osc::sim::circles(g));
    // On its way: its nose leads, the thrust along it (no sideways drift as
    // a hovering flight would)
    f32 worst_slip = 0.0f;
    for (int t = 0; t < 40; ++t) {
        w.tick(g);
        const Vector3& v = g.air_velocity();
        const f32 speed = std::hypot(v.x, v.z);
        if (speed > 1.0f)
            worst_slip = std::max(worst_slip, std::abs(wrap(std::atan2(v.x, v.z) - g.heading())));
    }
    CHECK(worst_slip < 0.6f);
    for (int t = 0; t < 300; ++t) w.tick(g);
    // At rest by what it guards, its approach point just clear of it (not 10
    // off, as a parked guard stops), never having drawn a circle
    const f32 there = flat_dist(g, charge.position());
    INFO("there " << there);
    CHECK(there < 6.0f);
    CHECK(std::hypot(g.air_velocity().x, g.air_velocity().z) < 0.5f);
    CHECK(g.air_combat().flying);
    CHECK(g.air_combat().state == 0);                  // no attack runs
    CHECK(g.air_combat().circle_radius_ratio == 1.0f); // never drew a circle
}

TEST_CASE("A drone born turned comes round to the bit as retail's does", "[air_circling]") {
    struct Turn {
        f32 y;
        f32 w;
    };
    // Two newborn drones of retail's replays, tick by tick.
    const std::vector<Turn> turns = GENERATE(std::vector<Turn>{{-0x1.547906p-5f, 0x1.ff8ecp-1f},
                                                               {-0x1.10680cp-5f, 0x1.ffb786p-1f},
                                                               {-0x1.7d6e48p-7f, 0x1.fff722p-1f},
                                                               {0x1.df817p-7f, 0x1.fff1fap-1f},
                                                               {0x1.1f1c34p-5f, 0x1.ffaf7cp-1f},
                                                               {0x1.537e1ep-5f, 0x1.ff8f68p-1f},
                                                               {0x1.002218p-5f, 0x1.ffbfeep-1f}},
                                             std::vector<Turn>{{0x1.871162p-1f, 0x1.4a781ep-1f},
                                                               {0x1.83be64p-1f, 0x1.4e5dp-1f},
                                                               {0x1.7a3b14p-1f, 0x1.59167p-1f},
                                                               {0x1.6b4376p-1f, 0x1.68cf48p-1f},
                                                               {0x1.574a46p-1f, 0x1.7bdcecp-1f},
                                                               {0x1.3ea39ap-1f, 0x1.90c406p-1f},
                                                               {0x1.219cfcp-1f, 0x1.a637dap-1f},
                                                               {0x1.008a08p-1f, 0x1.bb17ep-1f},
                                                               {0x1.b793ccp-2f, 0x1.ce6cd2p-1f},
                                                               {0x1.67916ep-2f, 0x1.df65bp-1f}});
    World w;
    Unit& d = *w.make("buildbot", 64.0f, 64.0f);
    begin_guard(d);
    d.set_orientation({0.0f, turns.front().y, 0.0f, turns.front().w});
    const Vector3 low{64.0f, w.sim.terrain()->get_terrain_height(64.0f, 64.0f) + 1.0f, 64.0f};
    for (size_t t = 1; t < turns.size(); ++t) {
        d.set_position(low);
        osc::sim::fly_winged_to(d, low, w.sim, w.sim.terrain(), 0.1f);
        d.set_orientation(osc::sim::quat_normalized_moho(d.pending_orientation()));
        CAPTURE(t);
        CHECK(d.pending_orientation().y == turns[t].y);
        CHECK(d.pending_orientation().w == turns[t].w);
    }
}

TEST_CASE("An aircraft on guard near its goal thrusts by how far it is, half at the least",
          "[air_circling]") {
    const auto [away, thrust] =
        GENERATE(table<f32, f32>({{6.0f, 1.0f}, {4.5f, 0.9f}, {4.0f, 0.8f}, {1.0f, 0.5f}}));
    World w;
    Unit& g = *w.make("gunship", 64.0f, 64.0f);
    begin_guard(g);
    g.set_position({64.0f, w.sim.terrain()->get_terrain_height(64.0f, 64.0f) + 10.0f, 64.0f});
    const Vector3 at = g.pending_position();
    osc::sim::fly_winged_to(g, {at.x, at.y, at.z + away}, w.sim, w.sim.terrain(), 0.1f);
    CAPTURE(away);
    CHECK(g.air_velocity().z == Catch::Approx(away * thrust * 0.8f * 0.1f));
}

TEST_CASE("Only a hovering aircraft guarding with nothing to do flies winged: not a winged one, "
          "not one attacking, building or repairing; reclaiming doesn't spare it",
          "[air_circling]") {
    World w;
    Unit& charge = *w.make("plane", 64.0f, 64.0f);
    charge.set_is_being_built(true);
    Unit& plane = *w.make("plane", 30.0f, 40.0f);
    guard(plane, charge);
    CHECK_FALSE(osc::sim::flies_winged_on_guard(plane)); // Air.Winged: its own flight

    Unit& d = *w.make("drone", 30.0f, 80.0f);
    guard(d, charge);
    CHECK_FALSE(osc::sim::flies_winged_on_guard(d));
    w.tick(d);
    CHECK(osc::sim::flies_winged_on_guard(d));
    d.set_repair_target_id(charge.entity_id());
    CHECK_FALSE(osc::sim::flies_winged_on_guard(d)); // repairing: it hovers, circling
    CHECK(osc::sim::circles(d));
    d.set_repair_target_id({});
    d.set_reclaim_target_id(charge.entity_id());
    CHECK(osc::sim::flies_winged_on_guard(d)); // reclaiming doesn't count
    d.set_reclaim_target_id({});

    // The guard's attack is an order of its own at the head: it circles
    Unit& g = *w.make("gunship", 30.0f, 100.0f);
    guard(g, charge);
    osc::sim::UnitCommand attack;
    attack.type = osc::sim::CommandType::Attack;
    attack.target_pos = {80.0f, 10.0f, 100.0f};
    attack.from_guard = true;
    g.push_command(attack, false);
    std::swap(const_cast<osc::StableQueue<osc::sim::UnitCommand>&>(g.command_queue()).front(),
              const_cast<osc::StableQueue<osc::sim::UnitCommand>&>(g.command_queue()).back());
    CHECK_FALSE(osc::sim::flies_winged_on_guard(g));
    CHECK(osc::sim::circles(g));
}

TEST_CASE("A hovering aircraft reclaiming as its guard's help flies winged, but not on its walk "
          "there",
          "[air_circling]") {
    const bool walks = GENERATE(false, true);
    CAPTURE(walks);
    World w;
    Unit& d = *w.make("drone", 30.0f, 80.0f);
    osc::sim::UnitCommand reclaim;
    reclaim.type = osc::sim::CommandType::Reclaim;
    reclaim.from_guard = true;
    reclaim.approached = walks;
    d.push_command(reclaim, true);
    osc::sim::UnitCommand behind;
    behind.type = osc::sim::CommandType::Guard;
    behind.begun = true;
    d.push_command(behind, false);
    d.navigator().set_goal({90.0f, 0.0f, 80.0f});
    REQUIRE(d.navigator().is_moving());
    CHECK(osc::sim::flies_winged_on_guard(d) == !walks);
}

TEST_CASE("A game saved while a gunship flies its guard winged loads and goes on as the original",
          "[air_circling]") {
    World a;
    Unit& charge = *a.make("plane", 64.0f, 64.0f);
    charge.set_is_being_built(true);
    Unit& g = *a.make("gunship", 30.0f, 64.0f);
    guard(g, charge);
    a.sim.set_recording(true);
    for (int t = 0; t < 120; ++t) a.tick(g);
    REQUIRE(g.air_combat().flying);
    const osc::sim::SavedGame save = osc::sim::save_game(a.sim, "guard");
    REQUIRE_FALSE(save.snapshot.empty());
    World b;
    b.make("plane", 64.0f, 64.0f);
    b.make("gunship", 30.0f, 64.0f);
    const std::string err = osc::sim::load_snapshot(b.sim, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    Unit* loaded = nullptr;
    b.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
        if (e.entity_id() == g.entity_id()) loaded = static_cast<Unit*>(&e);
    });
    REQUIRE(loaded);
    for (int t = 0; t < 120; ++t) {
        a.tick(g);
        b.tick(*loaded);
        INFO("tick " << t);
        REQUIRE(b.sim.compute_sync_checksum() == a.sim.compute_sync_checksum());
    }
    CHECK(loaded->position().x == g.position().x);
    CHECK(loaded->position().z == g.position().z);
}

TEST_CASE("A drone guarding a hurt unit out of its reach flies to it hovering, its walk a move "
          "task's, once a tick, then repairs it",
          "[air_circling]") {
    World w;
    Unit& hurt = *w.make("tank", 90.0f, 64.0f);
    hurt.set_health(40.0f);
    Unit& d = *w.make("repairdrone", 30.0f, 64.0f);
    guard(d, hurt);
    w.tick(d);
    CHECK(osc::sim::flies_winged_on_guard(d));
    // On its way, one flight a tick: each tick it moves by its airframe's own
    // velocity and its body's turn, nothing more (a navigator's move as well would add to it)
    f32 fastest = 0.0f;
    f32 worst_extra = 0.0f;
    int walked = 0;
    Vector3 last = d.position();
    Vector3 last_v = d.air_velocity();
    osc::sim::Quaternion last_q = d.orientation();
    const Vector3 centre = d.bone_local_transform(-1).position;
    const int t = tick_until(
        [&] {
            w.tick(d);
            const Vector3 p = d.position();
            const f32 moved = std::hypot(p.x - last.x, p.z - last.z);
            fastest = std::max(fastest, moved * 10.0f);
            const Vector3& v = d.air_velocity();
            if (d.navigator().is_moving()) {
                ++walked;
                REQUIRE_FALSE(osc::sim::flies_winged_on_guard(d));
                const Vector3 lever = osc::sim::mult_quad_vec(last_q, centre);
                const Vector3 turned = osc::sim::mult_quad_vec(d.orientation(), centre);
                const f32 x = last.x + (v.x + last_v.x) * 0.05f + lever.x - turned.x;
                const f32 z = last.z + (v.z + last_v.z) * 0.05f + lever.z - turned.z;
                worst_extra = std::max(worst_extra, std::hypot(p.x - x, p.z - z));
            }
            last = p;
            last_v = v;
            last_q = d.orientation();
        },
        "the drone starts repairing", 600, [&] { return d.is_repairing(); });
    INFO("ticks " << t << " fastest " << fastest << " worst extra " << worst_extra);
    CHECK(d.repair_target_id() == hurt.entity_id());
    CHECK(walked > 0);
    CHECK(fastest <= 6.0f * 1.05f);
    CHECK(worst_extra < 0.01f);
    // At work it hovers, circling what it repairs (Moho: Repairing)
    CHECK_FALSE(osc::sim::flies_winged_on_guard(d));
    CHECK(osc::sim::circles(d));
}

TEST_CASE("A winged aircraft's attack run banks into its turn by its BankFactor, as its moves do",
          "[air_circling]") {
    World w;
    Unit& banked = *w.make("banker", 20.0f, 20.0f);
    Unit& level = *w.make("flatwing", 20.0f, 90.0f);
    World::arm(banked, 200.0f);
    World::arm(level, 200.0f);
    World::attack_ground(banked, {80.0f, 10.0f, 20.0f});
    World::attack_ground(level, {80.0f, 10.0f, 90.0f});
    f32 deepest = 0.0f;
    f32 flattest = 0.0f;
    for (int t = 0; t < 30; ++t) {
        w.tick(banked);
        deepest = std::max(deepest, std::abs(banked.bank_angle()));
        flattest = std::max(flattest, std::abs(level.bank_angle()));
    }
    INFO("deepest " << deepest << " flattest " << flattest);
    REQUIRE(engaged(banked));
    REQUIRE(engaged(level));
    CHECK(deepest > 0.2f);
    CHECK(flattest < 0.01f);
}

TEST_CASE("A circling gunship leans forward as its speed changes only with BankForward",
          "[air_circling]") {
    World w;
    Unit& plain = *w.make("gunship", 20.0f, 30.0f);
    Unit& forward = *w.make("gunfwd", 20.0f, 100.0f);
    World::arm(plain, 22.0f);
    World::arm(forward, 22.0f);
    World::attack_ground(plain, {64.0f, 10.0f, 30.0f});
    World::attack_ground(forward, {64.0f, 10.0f, 100.0f});
    f32 plain_pitch = 0.0f;
    f32 forward_pitch = 0.0f;
    for (int t = 0; t < 200; ++t) {
        w.tick(plain);
        if (engaged(plain)) {
            plain_pitch = std::max(plain_pitch, std::abs(plain.pitch_angle()));
        }
        if (engaged(forward)) {
            forward_pitch = std::max(forward_pitch, std::abs(forward.pitch_angle()));
        }
    }
    INFO("plain " << plain_pitch << " forward " << forward_pitch);
    REQUIRE(engaged(plain));
    REQUIRE(engaged(forward));
    CHECK(forward_pitch > 0.1f);
    CHECK(plain_pitch < forward_pitch * 0.5f);
}

namespace {

Unit* made_at(World& w, const char* bp, f32 z) {
    Unit* found = nullptr;
    w.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
        auto& u = static_cast<Unit&>(e);
        if (u.blueprint_id() == bp && u.position().z == z) {
            found = &u;
        }
    });
    REQUIRE(found);
    return found;
}

} // namespace

TEST_CASE("CreateUnit's layer puts an aircraft on it at the height it was given; without one it "
          "starts at its flight height, as retail's",
          "[air_circling]") {
    World w(probe_ground());
    REQUIRE(
        w.state
            .do_string("CreateUnit('buildbot', 1, 68.5, GetSurfaceHeight(68.5, 40.5) + 1.1, 40.5,"
                       " 0, 0, 0, 1, 'Air')"
                       " CreateUnit('buildbot', 1, 68.5, GetSurfaceHeight(68.5, 52.5) + 1.1, 52.5,"
                       " 0, 0, 0, 1)")
            .ok());
    const Unit& low = *made_at(w, "buildbot", 40.5f);
    const Unit& plain = *made_at(w, "buildbot", 52.5f);
    CHECK(low.layer() == "Air");
    CHECK(std::abs(low.position().y - 19.779688f) < 1e-5f);
    CHECK(std::abs(plain.position().y - 21.677734f) < 1e-5f);
}

TEST_CASE("Build drones guarding a hurt wall stay where they were made till they repair, the one "
          "made low climbing meanwhile, then circle it at their drawn heights, as retail's",
          "[air_circling]") {
    World w(probe_ground());
    w.sim.tick(); // made after the game's first tick, as the probe's were (on tick 10)
    REQUIRE(
        w.state
            .do_string("wall = CreateUnitHPR('wall', 1, 84.5, GetSurfaceHeight(84.5, 46.5), 46.5,"
                       " 0, 0, 0)"
                       " low = CreateUnit('buildbot', 1, 68.5, GetSurfaceHeight(68.5, 40.5) + 1.1,"
                       " 40.5, 0, 0, 0, 1, 'Air')"
                       " high = CreateUnit('buildbot', 1, 68.5, GetSurfaceHeight(68.5, 46.5) + 3,"
                       " 46.5, 0, 0, 0, 1, 'Air')"
                       " IssueGuard({low}, wall) IssueGuard({high}, wall)")
            .ok());
    made_at(w, "wall", 46.5f)->set_health(100.0f);
    // Retail's drone-assist probe: each drone's heights from tick 11, the circle it drew (fitted
    // to its path), the tick its arm came on target and where it was at tick 35.
    const f32 low_heights[] = {19.808187f, 19.890409f, 20.019321f, 20.187086f, 20.385370f,
                               20.605629f, 20.839388f, 21.078485f, 21.315296f, 21.552519f,
                               21.794275f, 22.036615f, 22.276140f, 22.509418f, 22.733038f,
                               22.943783f, 23.138317f, 23.312946f, 23.464197f, 23.589844f,
                               23.688540f, 23.759365f, 23.802118f, 23.817638f, 23.807823f};
    const f32 high_heights[] = {21.677734f, 21.677734f, 21.677734f, 21.677734f, 21.677734f,
                                21.677734f, 21.677734f, 21.677734f, 21.677734f, 21.677734f,
                                21.678722f, 21.681629f, 21.686628f, 21.693735f, 21.702234f,
                                21.711378f, 21.721083f, 21.731609f, 21.742937f, 21.754421f,
                                21.765881f, 21.777462f, 21.788767f, 21.799141f, 21.808058f};
    struct Drone {
        f32 z;
        const f32* heights;
        f32 elevation;
        f32 radius;
        bool reverse;
        u32 repairs_at;
        Vector3 ends_at;
        Unit* unit;
    };
    Drone drones[] = {
        {40.5f, low_heights, 1.3502f, 0.806f, false, 10, {83.107727f, 0.0f, 42.920135f}, nullptr},
        {46.5f, high_heights, 0.108f, 0.6114f, true, 11, {82.403992f, 0.0f, 48.643677f}, nullptr},
    };
    for (Drone& d : drones) {
        d.unit = made_at(w, "buildbot", d.z);
        d.unit->set_builder_on_target(false);
        AirCombatState& st = d.unit->air_combat();
        st.circle_elevation = d.elevation;
        st.circle_radius_ratio = d.radius;
        st.circle_reverse = d.reverse;
        st.timeout_tick = 1000000;
    }
    for (u32 t = 1; t <= 25; ++t) {
        for (Drone& d : drones) {
            if (t == d.repairs_at) {
                d.unit->set_builder_on_target(true);
            }
        }
        w.sim.tick();
        for (const Drone& d : drones) {
            const Vector3& p = d.unit->position();
            INFO("tick " << t << " made at z " << d.z << " y " << p.y);
            CHECK(std::abs(p.y - d.heights[t - 1]) < 0.005f);
            CHECK(d.unit->is_repairing() == (t >= d.repairs_at));
            if (t < d.repairs_at) {
                CHECK(p.x == 68.5f);
                CHECK(p.z == d.z);
            }
        }
    }
    for (const Drone& d : drones) {
        CHECK(flat_dist(*d.unit, d.ends_at) < 0.05f);
    }
}

TEST_CASE("A hovering guard waiting for its work turns its nose toward heading 0, as Moho flies a "
          "guard winged with nowhere to go",
          "[air_circling]") {
    f32 made_y = 0.0f;
    SECTION("climbing to its height") {
        made_y = 11.14f;
    }
    SECTION("at its height, nothing asked of its flight") {
        made_y = 13.0f;
    }
    World w;
    w.sim.tick();
    REQUIRE(w.state
                .do_string("wall = CreateUnitHPR('wall', 1, 72.5, 10, 62.5, 0, 0, 0)"
                           " d = CreateUnit('buildbot', 1, 64, " +
                           std::to_string(made_y) +
                           ", 64, 0, -0.230198, 0, 0.973144, 'Air') IssueGuard({d}, wall)")
                .ok());
    made_at(w, "wall", 62.5f)->set_health(100.0f);
    Unit& d = *made_at(w, "buildbot", 64.0f);
    d.set_builder_on_target(false);
    REQUIRE(std::abs(osc::sim::quat_yaw(d.orientation()) + 0.46456f) < 1e-4f);
    for (int t = 0; t < 10; ++t) {
        w.sim.tick();
    }
    // Retail's five drones in lucky(1), made facing their commander, had heading 0.1983 on
    // their tenth tick (their arms' aim at the factory, less its bearing).
    INFO("made at " << made_y << " heading " << osc::sim::quat_yaw(d.orientation()));
    CHECK(std::abs(osc::sim::quat_yaw(d.orientation()) - 0.1983f) < 0.01f);
    CHECK(d.position().x == 64.0f);
    CHECK(d.position().z == 64.0f);
    if (made_y == 13.0f) {
        CHECK(d.position().y == 13.0f);
    }
    CHECK_FALSE(d.is_repairing());
}

TEST_CASE("A drone a script makes mid-tick takes its first step before its guard begins: it keeps "
          "its heading, not Guarding, its speed-through off, and turns from its next tick",
          "[air_circling]") {
    World w;
    w.sim.tick();
    REQUIRE(w.state
                .do_string("wall = CreateUnitHPR('wall', 1, 72.5, 10, 62.5, 0, 0, 0)"
                           " ForkThread(function()"
                           "   d = CreateUnit('buildbot', 1, 64, 13, 64, 0, -0.230198, 0, 0.973144,"
                           "                  'Air')"
                           "   IssueGuard({d}, wall)"
                           "   guarding_at_once = d:IsUnitState('Guarding')"
                           " end)")
                .ok());
    made_at(w, "wall", 62.5f)->set_health(100.0f);
    lua_State* L = w.state.raw();
    const auto guarding_now = [&] {
        REQUIRE(w.state.do_string("guarding_now = d:IsUnitState('Guarding')").ok());
        lua_getglobal(L, "guarding_now");
        const bool on = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        return on;
    };
    w.sim.tick();
    Unit& d = *made_at(w, "buildbot", 64.0f);
    lua_getglobal(L, "guarding_at_once");
    CHECK_FALSE(lua_toboolean(L, -1));
    lua_pop(L, 1);
    INFO("heading after its first step " << osc::sim::quat_yaw(d.orientation()));
    CHECK(std::abs(osc::sim::quat_yaw(d.orientation()) + 0.46456f) < 1e-4f);
    CHECK_FALSE(guarding_now());
    CHECK_FALSE(osc::sim::flies_winged_on_guard(d));
    CHECK_FALSE(d.navigator().speed_through_goal());
    d.set_builder_on_target(false);
    w.sim.tick();
    CHECK(guarding_now());
    CHECK(osc::sim::flies_winged_on_guard(d));
    CHECK(osc::sim::quat_yaw(d.orientation()) > -0.46356f);
}

TEST_CASE("A drone that finds work as its guard begins goes to it with its speed-through off; one "
          "with none gets it with its goal to follow",
          "[air_circling][speed_through]") {
    const bool work = GENERATE(false, true);
    CAPTURE(work);
    World w;
    w.sim.tick();
    Unit& wall = *w.make("wall", 72.5f, 62.5f);
    if (work) {
        wall.set_health(100.0f);
    }
    Unit& d = *w.make("buildbot", 64.0f, 64.0f);
    d.set_builder_on_target(true);
    osc::sim::UnitCommand guard;
    guard.type = osc::sim::CommandType::Guard;
    guard.target_id = wall.entity_id();
    guard.target_pos = wall.position();
    d.push_command(guard, true);
    CHECK_FALSE(d.navigator().speed_through_goal());
    for (int t = 0; t < 12; ++t) {
        w.sim.tick();
        INFO("tick " << t);
        CHECK(d.guarding());
        CHECK(d.navigator().speed_through_goal() == !work);
    }
    CHECK(d.is_repairing() == work);
}

TEST_CASE("A flier moves its collision box's centre by its velocity and stands that far from it "
          "as it is turned after, as Moho's SPhysBody",
          "[air_circling]") {
    const char* bp = nullptr;
    SECTION("its centre over it") {
        bp = "buildbot";
    }
    SECTION("its centre to one side and behind too") {
        bp = "offbot";
    }
    World w;
    Unit& patient = *w.make("tank", 64.0f, 64.0f);
    Unit& d = *w.make(bp, 66.0f, 64.0f);
    osc::sim::UnitCommand repair;
    repair.type = osc::sim::CommandType::Repair;
    repair.target_id = patient.entity_id();
    repair.target_pos = patient.position();
    d.push_command(repair, true);
    const Vector3 centre = d.bone_local_transform(-1).position;
    f32 turned_most = 0.0f;
    for (int t = 0; t < 80; ++t) {
        patient.set_health(1.0f);
        const Vector3 was = d.position();
        const osc::sim::Quaternion q = d.orientation();
        const Vector3 v = d.air_velocity();
        w.tick(d);
        const Vector3 lever = osc::sim::mult_quad_vec(q, centre);
        const Vector3 turned = osc::sim::mult_quad_vec(d.orientation(), centre);
        const Vector3 now = d.position();
        const Vector3 v1 = d.air_velocity();
        INFO("tick " << t);
        CHECK(std::abs(was.x + (v1.x + v.x) * 0.05f + lever.x - turned.x - now.x) < 1e-4f);
        CHECK(std::abs(was.z + (v1.z + v.z) * 0.05f + lever.z - turned.z - now.z) < 1e-4f);
        turned_most = std::max(turned_most, std::hypot(lever.x - turned.x, lever.z - turned.z));
    }
    CHECK(d.is_repairing());
    CHECK(turned_most > 0.002f);
}

namespace {

/// Flat at 10, with a hill of `hill` on the points 70..71: in a look ahead of 8 or more from
/// 66.3, 66.3, not of 4.
std::unique_ptr<osc::map::Terrain> hill_ground(f32 hill) {
    std::vector<osc::u16> heights(static_cast<size_t>(129) * 129, 1280);
    if (hill > 0.0f) {
        for (size_t z = 70; z <= 71; ++z) {
            for (size_t x = 70; x <= 71; ++x) {
                heights[z * 129 + x] = static_cast<osc::u16>(hill * 128.0f);
            }
        }
    }
    osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
    return std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false);
}

/// A build drone's velocity after one circling step round 63, 63 from 66.3, 66.3, `above` its
/// height, at 2 a second west; its move's goal is `off` west.
Vector3 drone_circles(f32 hill, f32 off, f32 above) {
    World w(hill_ground(hill));
    Unit& d = *w.make("buildbot", 66.3f, 66.3f);
    d.set_position({66.3f, 13.0f + above, 66.3f});
    d.set_current_altitude(3.0f + above);
    d.set_air_velocity({-2.0f, 0.0f, 0.0f});
    osc::sim::CircleAround around;
    around.center = {63.0f, 10.0f, 63.0f};
    around.move_goal = {66.3f - off, 10.0f, 66.3f};
    osc::sim::fly_circling(d, around, w.sim, w.sim.terrain(), 0.1f);
    return d.air_velocity();
}

} // namespace

TEST_CASE("A circling drone damps by CalcMoveAir's move: by its height over the ground ahead of "
          "it, toward its move's goal, and slowed short of rising ground",
          "[air_circling]") {
    f32 off = 0.0f;
    f32 above = 0.0f;
    f32 hill = 0.0f;
    SECTION("a goal 7.79 off, 1.81 over its height, the ground ahead 10 higher (Lainelas)") {
        off = 7.7928f;
        above = 1.8135f;
        hill = 20.0f;
    }
    SECTION("a goal 7.89 off, 1.5 over its height, the ground ahead 10 higher (great_game)") {
        off = 7.8869f;
        above = 1.4955f;
        hill = 20.0f;
    }
    SECTION("a goal 20 off, 1.39 under its height, the ground ahead 15 higher (Setons_Fungame)") {
        off = 20.0f;
        above = -1.3889f;
        hill = 25.0f;
    }
    const Vector3 flat = drone_circles(0.0f, off, above);
    const Vector3 rising = drone_circles(hill, off, above);
    INFO("flat " << flat.x << " " << flat.z << ", rising ground ahead " << rising.x << " "
                 << rising.z);
    CHECK(flat.x - rising.x == Catch::Approx(0.6f).margin(0.01f));
    CHECK(flat.z == rising.z);
}

TEST_CASE("A circling gunship with an order after its attack damps as one flying through at its "
          "top speed",
          "[air_circling]") {
    const auto circling = [](bool then_move) {
        auto w = std::make_unique<World>();
        Unit& g = *w->make("gunship", 40.0f, 64.0f);
        World::arm(g, 8.0f);
        World::attack_ground(g, {60.0f, 10.0f, 64.0f});
        tick_until([&] { w->tick(g); }, "the gunship circles its target", 200,
                   [&] { return engaged(g) && g.air_combat().flying; });
        for (int t = 0; t < 5; ++t) {
            w->tick(g);
        }
        if (then_move) {
            osc::sim::UnitCommand move;
            move.type = osc::sim::CommandType::Move;
            move.target_pos = {90.0f, 10.0f, 64.0f};
            g.push_command(move, false);
        }
        w->tick(g);
        const Vector3 v = g.air_velocity();
        return std::hypot(v.x, v.z);
    };
    const f32 alone = circling(false);
    const f32 then_moving = circling(true);
    INFO("speed with the attack alone " << alone << ", with a move after " << then_moving);
    CHECK(then_moving > alone + 0.05f);
}

TEST_CASE("A hovering aircraft's guard and attack hand its flight a goal kept to the playable "
          "area, or to the map for an army that ignores the area",
          "[air_circling][playable]") {
    const bool whole_map = GENERATE(false, true);
    const int order = GENERATE(0, 1, 2, 3);
    const char* const names[] = {"guarding a point", "guarding a unit", "attacking a unit",
                                 "attacking the ground"};
    INFO(names[order] << (whole_map ? ", an army that ignores the area" : ""));
    World w;
    w.foe();
    Unit& g = *w.make("gunship", 64.0f, 56.0f);
    World::arm(g, 40.0f);
    const Vector3 there{64.0f, 10.0f, 90.0f};
    if (order == 0) {
        osc::sim::UnitCommand cmd;
        cmd.type = osc::sim::CommandType::Guard;
        cmd.target_pos = there;
        g.push_command(cmd, true);
    } else if (order == 1) {
        Unit& charge = *w.make("plane", there.x, there.z);
        charge.set_is_being_built(true);
        guard(g, charge);
    } else if (order == 2) {
        World::attack(g, *w.make("tank", there.x, there.z, 2));
    } else {
        World::attack_ground(g, there);
    }
    w.sim.set_playable_rect(0.0f, 0.0f, 128.0f, 64.0f);
    w.sim.get_army(0)->set_use_whole_map(whole_map);
    w.tick(g);
    tick_until([&] { w.tick(g); }, "the gunship engages", 100,
               [&] { return order < 2 || engaged(g); });
    osc::sim::SimContext ctx = w.sim.sim_context();
    g.tick_commands(0.1, ctx);
    const osc::sim::AirCourse& course = g.air_course();
    REQUIRE(course.kind ==
            (order < 2 ? osc::sim::AirCourse::Kind::Winged : osc::sim::AirCourse::Kind::Circle));
    const Vector3 goal = order < 2 ? course.at : course.around.move_goal;
    if (whole_map) {
        CHECK(goal.z > 80.0f);
    } else {
        CHECK(goal.z == 64.0f);
    }
}

namespace {

/// A 1x1 tank's footprint class, so its motion keeps its velocity (Moho's pathing).
void path_tables(World& w) {
    osc::blueprints::NamedFootprint f;
    f.name = "Vehicle1x1";
    f.size_x = 1;
    f.size_z = 1;
    f.caps = osc::blueprints::occupancy::kLand;
    w.store.add_footprint_class(f);
    w.sim.build_pathfinding_grid();
    REQUIRE(w.sim.path_tables());
}

/// A plane at (30, 60) heading east whose run predicts `ahead` seconds.
Unit& runner(World& w, f32 ahead) {
    Unit& a = *w.make("plane", 30.0f, 60.0f);
    AirCombatRules rules = a.air_combat_rules();
    rules.predict_ahead_for_bomb_drop = ahead;
    a.set_air_combat_rules(rules);
    osc::test::move_a_tick(a, {28.9f, 20.0f, 60.0f}, {30.0f, 20.0f, 60.0f},
                           osc::sim::euler_to_quat(kPi / 2.0f, 0.0f, 0.0f));
    a.set_air_velocity({11.0f, 0.0f, 0.0f});
    return a;
}

/// A whole tank that lays a missile too long to finish.
Unit& missile_silo(World& w, f32 x, f32 z) {
    REQUIRE(w.state
                .do_string("__blueprints.missile = {Economy = {BuildTime = 100000,"
                           " BuildCostEnergy = 1, BuildCostMass = 1}}")
                .ok());
    w.sim.get_army(0)->set_extra_storage(1000.0, 1000.0);
    w.sim.get_army(0)->set_stored_resources(1000.0, 1000.0);
    Unit& silo = *w.make("tank", x, z);
    silo.set_build_rate(1.0f);
    auto launcher = std::make_unique<osc::sim::Weapon>();
    launcher->counted_projectile = true;
    launcher->nuke_weapon = true;
    launcher->max_projectile_storage = 5;
    launcher->projectile_bp_id = "missile";
    silo.add_weapon(std::move(launcher));
    silo.order_silo_build(true);
    tick_until([&] { w.tick(silo); }, "the missile is laid", 10,
               [&] { return silo.silo_building(); });
    return silo;
}

void help_missile(Unit& u, const Unit& silo) {
    osc::sim::UnitCommand cmd;
    cmd.type = osc::sim::CommandType::Repair;
    cmd.target_id = silo.entity_id();
    cmd.target_pos = silo.position();
    cmd.silo_assist = true;
    u.push_command(cmd, true);
}

} // namespace

TEST_CASE("A run at a moving unit flies as one at a still unit where PredictAheadBomb puts it: a "
          "second on, or PredictAheadForBombDrop off the air",
          "[air_circling]") {
    const auto [in_air, rule, seconds] = GENERATE(
        table<bool, f32, f32>({{true, 2.7f, 1.0f}, {false, 2.7f, 2.7f}, {false, 0.0f, 1.0f}}));
    INFO((in_air ? "aircraft" : "tank") << ", PredictAheadForBombDrop " << rule);
    const Vector3 was{88.3f, 20.0f, 66.2f};
    const Vector3 now{87.4f, 20.0f, 65.9f};
    const auto west = osc::sim::euler_to_quat(-1.8f, 0.0f, 0.3f);
    const auto fly = [&, in_air = in_air, rule = rule](bool moving, Vector3 at, Vector3& ahead) {
        World w;
        w.foe();
        Unit& a = runner(w, rule);
        Unit& target = *w.make(in_air ? "plane" : "tank", 100.0f, 100.0f, 2);
        osc::test::move_a_tick(target, moving ? was : at, at, west);
        if (moving && in_air) {
            target.set_air_spin({0.0f, 1.4f, 0.0f});
            ahead = osc::test::predict_flier(target, seconds);
        } else if (moving) {
            target.set_velocity({-9.1f, 0.0f, -3.3f});
            ahead = osc::test::predict_ahead_bomb(at, target.tick_velocity(), 0.0f, seconds);
        }
        osc::sim::fly_attack_run(a, target, w.sim, w.sim.terrain(), 0.1f);
        CHECK(a.air_combat().state == static_cast<osc::u8>(osc::sim::AirCombatMode::Combat));
        return std::array{a.air_spin().x, a.air_spin().y, a.air_spin().z, a.air_velocity().x,
                          a.air_velocity().z};
    };
    Vector3 ahead{};
    Vector3 unused{};
    const auto moving = fly(true, now, ahead);
    const auto still = fly(false, ahead, unused);
    CHECK(moving == still);
}

TEST_CASE("A bomb leaves by where PredictAheadBomb puts a mobile target, by an immobile one's "
          "target point",
          "[air_circling]") {
    const int kind = GENERATE(0, 1, 2);
    INFO((kind == 0 ? "a turning aircraft" : kind == 1 ? "a tank" : "a wall"));
    World w;
    w.foe();
    Unit& a = runner(w, 2.7f);
    a.set_velocity({11.0f, 0.0f, 0.0f});
    a.set_unit_state("MakingAttackRun", true);
    Unit& target = *w.make(kind == 0 ? "plane" : kind == 1 ? "tank" : "wall", 100.0f, 100.0f, 2);
    osc::test::move_a_tick(target, {70.3f, 10.0f, 61.2f}, {70.9f, 10.0f, 61.5f},
                           osc::sim::euler_to_quat(1.1f, 0.0f, 0.2f));
    Vector3 aim;
    if (kind == 0) {
        target.set_air_spin({0.0f, 1.4f, 0.0f});
        aim = osc::test::predict_flier(target, 2.7f);
    } else if (kind == 1) {
        target.set_velocity({5.3f, 0.0f, 3.1f});
        aim = osc::test::predict_ahead_bomb(target.position(), target.tick_velocity(), 0.0f, 2.7f);
    } else {
        aim = target.target_point(-1);
    }
    const auto release =
        osc::sim::calc_bomb_drop(a.velocity(), a.position(), aim, osc::sim::Projectile::GRAVITY);
    REQUIRE(release);
    const f32 dx = release->x - a.position().x;
    const f32 dz = release->z - a.position().z;
    REQUIRE(dx > 1.0f);
    const f32 dist = std::sqrt(dx * dx + dz * dz);
    osc::sim::Weapon bomb;
    bomb.need_compute_bomb_drop = true;
    bomb.target_entity_id = target.entity_id();
    bomb.bomb_drop_threshold = std::nextafter(dist, 2.0f * dist);
    CHECK(bomb.bomb_ready(a, target.position(), w.sim.entity_registry()));
    bomb.bomb_drop_threshold = dist;
    CHECK_FALSE(bomb.bomb_ready(a, target.position(), w.sim.entity_registry()));
}

TEST_CASE("A bomber's release reads its nose as the tick began, whatever its own step has turned "
          "it to",
          "[air_circling]") {
    const bool east = GENERATE(true, false);
    INFO((east ? "faced east" : "faced west"));
    World w;
    w.foe();
    Unit& a = runner(w, 0.0f);
    const auto facing = [](bool to_east) {
        return osc::sim::euler_to_quat(to_east ? kPi / 2.0f : -kPi / 2.0f, 0.0f, 0.0f);
    };
    osc::test::move_a_tick(a, {28.9f, 20.0f, 60.0f}, {30.0f, 20.0f, 60.0f}, facing(east));
    a.set_flight_orientation(facing(!east));
    a.set_velocity({11.0f, 0.0f, 0.0f});
    a.set_unit_state("MakingAttackRun", true);
    Unit& wall = *w.make("wall", 40.0f, 60.0f, 2);
    osc::test::move_a_tick(wall, {40.0f, 10.0f, 60.0f}, {40.0f, 10.0f, 60.0f},
                           osc::sim::Quaternion{});
    const auto release = osc::sim::calc_bomb_drop(a.velocity(), a.position(), wall.target_point(-1),
                                                  osc::sim::Projectile::GRAVITY);
    REQUIRE(release);
    const f32 behind = a.position().x - release->x;
    REQUIRE(behind > 1.0f);
    osc::sim::Weapon bomb;
    bomb.need_compute_bomb_drop = true;
    bomb.target_entity_id = wall.entity_id();
    bomb.bomb_drop_threshold = behind * 0.75f;
    CHECK(bomb.bomb_ready(a, wall.position(), w.sim.entity_registry()) == east);
}

TEST_CASE("PredictAheadBomb takes a ground unit's velocity from its motion as it stands, a push "
          "since the last commit and all",
          "[air_circling]") {
    World w;
    path_tables(w);
    Unit& tank = *w.make("tank", 60.0f, 60.0f);
    osc::sim::UnitCommand move;
    move.type = osc::sim::CommandType::Move;
    move.target_pos = {60.0f, 10.0f, 100.0f};
    tank.push_command(move, true);
    tick_until([&] { w.sim.tick(); }, "the tank drives", 40,
               [&] { return tank.motion_velocity().z > 0.05f; });
    const auto ahead = [&] {
        return osc::test::predict_ahead_bomb(tank.position(), tank.motion_velocity(), 0.0f, 2.7f);
    };
    const auto same = [](Vector3 a, Vector3 b) { return a.x == b.x && a.y == b.y && a.z == b.z; };
    CHECK(same(osc::sim::predict_ahead(tank, 2.7f), ahead()));
    tank.add_impulse({0.03f, 0.0f, 0.0f}, true);
    REQUIRE(tank.motion_velocity().x != tank.tick_velocity().x);
    CHECK(same(osc::sim::predict_ahead(tank, 2.7f), ahead()));
}

TEST_CASE("An aircraft told to stop holds where PredictAheadBomb puts it in a second",
          "[air_circling]") {
    const bool turning = GENERATE(true, false);
    INFO((turning ? "turning" : "straight"));
    World w;
    Unit& a = *w.make("plane", 60.0f, 30.0f);
    osc::sim::UnitCommand move;
    move.type = osc::sim::CommandType::Move;
    move.target_pos = {turning ? 110.0f : 60.0f, 10.0f, 100.0f};
    a.push_command(move, true);
    for (int t = 0; t < 12; ++t) {
        w.sim.tick();
    }
    REQUIRE((std::abs(a.air_turn_rate()) > 0.05f) == turning);
    REQUIRE(flat_dist(a, a.last_position()) > 0.1f);
    const Vector3 want = osc::test::predict_flier(a, 1.0f);
    a.abort_move();
    REQUIRE(a.navigator().air_hold());
    const Vector3 held = *a.navigator().air_hold();
    CHECK(held.x == want.x);
    CHECK(held.y == want.y);
    CHECK(held.z == want.z);
}

TEST_CASE("A run chases an aircraft by the way it faced as the tick began, whatever its own step "
          "has turned it to",
          "[air_circling]") {
    const bool away = GENERATE(true, false);
    INFO((away ? "faced away" : "faced it"));
    World w;
    w.foe();
    Unit& a = runner(w, 0.0f);
    Unit& target = *w.make("plane", 100.0f, 100.0f, 2);
    const auto facing = [](bool east) {
        return osc::sim::euler_to_quat(east ? kPi / 2.0f : -kPi / 2.0f, 0.0f, 0.0f);
    };
    osc::test::move_a_tick(target, {89.0f, 20.0f, 60.0f}, {90.0f, 20.0f, 60.0f}, facing(away));
    target.set_flight_orientation(facing(!away));
    osc::sim::fly_attack_run(a, target, w.sim, w.sim.terrain(), 0.1f);
    CHECK(a.air_combat().state == static_cast<osc::u8>(away ? osc::sim::AirCombatMode::NormalTurn
                                                            : osc::sim::AirCombatMode::Combat));
}

TEST_CASE("Attack runs at a turning aircraft and at a driving tank, stepped before and after their "
          "attackers, are the same with and without the workers",
          "[air_circling][parallel]") {
    const auto fly = [](bool serial) {
        World w;
        path_tables(w);
        w.foe();
        w.sim.set_fog_of_war("none");
        w.sim.set_force_serial_units(serial);
        w.sim.build_spatial_grid();
        std::vector<Unit*> targets;
        std::vector<Unit*> planes;
        const auto add_targets = [&](f32 z) {
            targets.push_back(w.make("plane", 90.0f, z, 2));
            targets.push_back(w.make("tank", 100.0f, z, 2));
        };
        const auto add_planes = [&](f32 x) {
            for (int i = 0; i < 20; ++i) {
                Unit& a = runner(w, 2.7f);
                a.set_position({x + static_cast<f32>(i % 4) * 6.0f, 20.0f,
                                20.0f + static_cast<f32>(i) * 4.0f});
                a.advance_coords();
                World::arm(a, 200.0f);
                planes.push_back(&a);
            }
        };
        add_targets(40.0f);
        add_planes(10.0f);
        add_targets(80.0f);
        add_planes(13.0f);
        const auto send = [](Unit& u, Vector3 to, bool clear) {
            osc::sim::UnitCommand move;
            move.type = osc::sim::CommandType::Patrol;
            move.target_pos = to;
            u.push_command(move, clear);
        };
        for (Unit* t : targets) {
            const f32 z = t->position().z;
            send(*t, {60.0f, 10.0f, z + 10.0f}, true);
            send(*t, {110.0f, 10.0f, z - 10.0f}, false);
        }
        for (size_t i = 0; i < planes.size(); ++i) {
            World::attack(*planes[i], *targets[i % targets.size()]);
        }
        std::vector<u32> sums;
        bool turned = false;
        bool ran = false;
        for (int t = 0; t < 60; ++t) {
            for (const Unit* p : planes) {
                for (const auto& gun : p->weapons()) {
                    gun->fire_clock = 1000000;
                }
                ran |= p->has_unit_state("MakingAttackRun");
            }
            w.sim.tick();
            turned |= std::abs(targets[0]->air_turn_rate()) > 0.1f;
            sums.push_back(w.sim.beat_checksum().total());
            for (const Unit* p : planes) {
                for (const f32 v : {p->position().x, p->position().y, p->position().z,
                                    p->air_spin().y, p->air_velocity().x}) {
                    sums.push_back(std::bit_cast<u32>(v));
                }
            }
        }
        CHECK(turned);
        CHECK(ran);
        CHECK(targets[1]->motion_velocity().x != 0.0f);
        return sums;
    };
    CHECK(fly(false) == fly(true));
}

TEST_CASE("A hovering builder helping a silo's missile circles the silo, a winged one doesn't",
          "[air_circling]") {
    World w;
    Unit& silo = missile_silo(w, 64.0f, 64.0f);
    SECTION("hovering") {
        Unit& d = *w.make("repairdrone", 66.0f, 64.0f);
        const bool guards = GENERATE(false, true);
        CAPTURE(guards);
        if (guards) {
            guard(d, silo);
        } else {
            help_missile(d, silo);
        }
        tick_until([&] { w.tick(d); }, "the help starts", 60, [&] { return d.has_silo_assist(); });
        for (int t = 0; t < 100; ++t) {
            w.tick(d);
        }
        f32 nearest = 1e9f;
        f32 farthest = 0.0f;
        f32 path = 0.0f;
        Vector3 last = d.position();
        for (int t = 0; t < 200; ++t) {
            w.tick(d);
            nearest = std::min(nearest, flat_dist(d, silo.position()));
            farthest = std::max(farthest, flat_dist(d, silo.position()));
            path += flat_dist(d, last);
            last = d.position();
        }
        INFO("nearest " << nearest << " farthest " << farthest << " path " << path);
        REQUIRE(d.has_silo_assist());
        CHECK(d.air_combat().flying);
        CHECK(nearest > 0.6f * 5.0f - 1.0f);
        CHECK(farthest < 0.9f * 5.0f + 1.0f);
        CHECK(path > 15.0f);

        d.clear_commands();
        w.tick(d);
        w.tick(d);
        CHECK_FALSE(d.has_silo_assist());
        CHECK_FALSE(d.air_combat().flying);
    }
    SECTION("winged") {
        Unit& p = *w.make("plane", 66.0f, 64.0f);
        p.set_build_rate(5.0f);
        p.set_max_build_distance(100.0f);
        help_missile(p, silo);
        tick_until([&] { w.tick(p); }, "the help starts", 60, [&] { return p.has_silo_assist(); });
        w.tick(p);
        CHECK_FALSE(p.air_combat().flying);
    }
}

TEST_CASE("A hovering builder guarding a silo with no missile to help doesn't circle it",
          "[air_circling]") {
    World w;
    Unit& idle = *w.make("tank", 64.0f, 64.0f);
    Unit& d = *w.make("repairdrone", 66.0f, 64.0f);
    guard(d, idle);
    for (int t = 0; t < 60; ++t) {
        w.tick(d);
        REQUIRE(osc::sim::flies_winged_on_guard(d));
        REQUIRE(d.air_combat().timeout_tick == 0);
    }
}

TEST_CASE("An aircraft attacking a jammer's fake makes its runs at, or circles, the fake's place",
          "[air_circling][blip]") {
    const bool winged = GENERATE(false, true);
    CAPTURE(winged);
    World w;
    w.foe();
    w.sim.set_fog_of_war("explored");
    REQUIRE(w.state
                .do_string("BlipClass = setmetatable({}, {__index = moho.blip_methods})"
                           " BlipClass.__index = BlipClass"
                           " function import(path) return {Blip = BlipClass} end")
                .ok());
    Unit& eye = *w.make("tank", 40.0f, 64.0f);
    eye.add_intel("Radar", 120.0f);
    eye.set_intel_radius("Radar", 120.0f);
    eye.enable_intel("Radar");
    Unit& jammer = *w.make("tank", 80.0f, 64.0f, 2);
    jammer.add_category("VISIBLETORECON");
    jammer.set_jammer(1, 5.0f, 10.0f);
    jammer.add_intel("Jammer", 0.0f);
    jammer.enable_intel("Jammer");
    tick_until([&] { w.sim.tick(); }, "army 1 holds the fake", 20,
               [&] { return w.sim.held_fakes(0).size() == 1; });
    const osc::sim::EntityId fake = w.sim.held_fakes(0).front().blip;
    const Vector3 off = w.sim.find_blip(fake)->jam_offset;
    Unit& g = *w.make(winged ? "plane" : "gunship", 64.0f, 40.0f);
    World::arm(g, 60.0f);
    osc::sim::UnitCommand cmd;
    cmd.type = osc::sim::CommandType::Attack;
    cmd.target_id = fake;
    cmd.blip = fake;
    cmd.target_pos = w.sim.find_blip(fake)->position;
    g.push_command(cmd, true);
    tick_until([&] { w.tick(g); }, "the aircraft engages", 100, [&] { return engaged(g); });
    osc::sim::SimContext ctx = w.sim.sim_context();
    g.tick_commands(0.1, ctx);
    const osc::sim::AirCourse& course = g.air_course();
    const Vector3 at = jammer.position();
    const Vector3 aim = jammer.target_point(-1);
    if (winged) {
        REQUIRE(course.kind == osc::sim::AirCourse::Kind::Run);
        CHECK_FALSE(course.target_id);
        CHECK(course.at.x == at.x + off.x);
        CHECK(course.at.z == at.z + off.z);
    } else {
        REQUIRE(course.kind == osc::sim::AirCourse::Kind::Circle);
        CHECK(course.around.center.x == aim.x + off.x);
        CHECK(course.around.center.y == aim.y + off.y);
        CHECK(course.around.center.z == aim.z + off.z);
    }
}
