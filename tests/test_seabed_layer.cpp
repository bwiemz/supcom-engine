// A unit's layer over water, as Moho's CUnitMotion::UpdateCurrentLayer sets
// it (faf-re) each tick it moves: amphibious and land units walk the seabed
// under the water (on the terrain), hover and floating units ride the water
// (at its surface), each from where the ground is under the water's surface
// plus the blueprint's LayerChangeOffsetHeight.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/manipulator.hpp"
#include "sim/pose.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using osc::f32;
using osc::sim::CommandType;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::sim::Vector3;
using osc::test::tick_until;

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

constexpr f32 kWater = 5.0f;
constexpr f32 kLand = 1000.0f / 128.0f; // 7.8

/// 128 x 128: land at 7.8 east of x = 64, a lake bed at 0 west of x = 40,
/// a ramp between, and the water at 5 (so it begins at x = 55.4).
void lake(SimState& sim) {
    std::vector<osc::u16> heights(129 * 129, 1000);
    for (size_t z = 0; z <= 128; ++z)
        for (size_t x = 0; x < 64; ++x)
            heights[z * 129 + x] = x < 40 ? 0 : static_cast<osc::u16>((x - 40) * 1000 / 24);
    osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), kWater, true));
    sim.build_pathfinding_grid();
    sim.add_army("ARMY_1", "ARMY_1");
    sim.set_fog_of_war("none");
    sim.set_victory_condition("sandbox");
}

Unit* mover(SimState& sim, const std::string& motion_type, f32 x, f32 z) {
    auto u = std::make_unique<Unit>();
    u->set_army(0);
    u->set_max_speed(5.0f);
    u->set_motion_type(motion_type);
    u->set_position({x, kLand, z});
    u->set_max_health(100.0f);
    u->set_health(100.0f);
    Unit::Drive drive;
    drive.max_accel = 50.0f;
    u->set_drive(drive);
    auto* raw = u.get();
    sim.entity_registry().register_entity(std::move(u));
    return raw;
}

UnitCommand move_to(Vector3 at) {
    UnitCommand c;
    c.type = CommandType::Move;
    c.target_pos = at;
    return c;
}

void ticks(SimState& sim, int n) {
    for (int t = 0; t < n; ++t) sim.tick();
}

} // namespace

TEST_CASE("An amphibious unit walks the seabed under the water, and comes back onto land",
          "[seabed]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    lake(sim);
    Unit* u = mover(sim, "RULEUMT_Amphibious", 70.0f, 64.0f);
    u->push_command(move_to({30.0f, 0.0f, 64.0f}), true);
    tick_until([&] { sim.tick(); }, "the unit reaches the lake bed", 240,
               [&] { return std::abs(u->position().x - 30.0f) < 1.0f; });
    CHECK(u->layer() == "Seabed");
    CHECK(u->position().y < 0.5f); // on the bed, not the water at 5

    u->push_command(move_to({75.0f, 0.0f, 64.0f}), true);
    tick_until([&] { sim.tick(); }, "the unit comes back onto land", 240,
               [&] { return std::abs(u->position().x - 75.0f) < 1.0f; });
    CHECK(u->layer() == "Land");
    CHECK(std::abs(u->position().y - kLand) < 0.01f);
}

TEST_CASE("Hover and floating units ride the water's surface on the Water layer", "[seabed]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    lake(sim);
    Unit* hover = mover(sim, "RULEUMT_Hover", 70.0f, 40.0f);
    Unit* floater = mover(sim, "RULEUMT_AmphibiousFloating", 70.0f, 90.0f);
    hover->push_command(move_to({30.0f, 0.0f, 40.0f}), true);
    floater->push_command(move_to({30.0f, 0.0f, 90.0f}), true);
    tick_until([&] { sim.tick(); }, "the hover and the floater cross the lake", 240,
               [&] {
                   return std::abs(hover->position().x - 30.0f) < 1.0f &&
                          std::abs(floater->position().x - 30.0f) < 1.0f;
               });
    for (const Unit* u : {hover, floater}) {
        CHECK(u->layer() == "Water");
        CHECK(std::abs(u->position().y - kWater) < 0.01f);
    }

    hover->push_command(move_to({75.0f, 0.0f, 40.0f}), true);
    tick_until([&] { sim.tick(); }, "the hover comes back onto land", 240,
               [&] { return std::abs(hover->position().x - 75.0f) < 1.0f; });
    CHECK(hover->layer() == "Land");
}

TEST_CASE("A unit put down in a lake stands on its bed, on the seabed layer", "[seabed]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    lake(sim);
    // The original game's Warp onto a lake's bed leaves an amphibious tank on
    // the seabed layer at once, standing as moving.
    Unit* u = mover(sim, "RULEUMT_Amphibious", 30.0f, 64.0f);
    u->warp(sim.terrain(), {30.0f, 0.0f, 64.0f});
    ticks(sim, 5);
    CHECK(u->layer() == "Seabed");
    CHECK(u->position().y == Catch::Approx(0.0f).margin(0.01));
    u->push_command(move_to({28.0f, 0.0f, 64.0f}), true);
    ticks(sim, 5);
    CHECK(u->layer() == "Seabed");
}

TEST_CASE("LayerChangeOffsetHeight moves where the water begins for a land footprint", "[seabed]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    lake(sim);
    // A deep wader: under water only where the ground is 6 below its surface,
    // never in this lake (5 deep).
    Unit* deep = mover(sim, "RULEUMT_Amphibious", 70.0f, 30.0f);
    deep->set_layer_change_offset(-6.0f);
    deep->push_command(move_to({30.0f, 0.0f, 30.0f}), true);
    // The default, -0.1: under water as soon as the ground is.
    Unit* plain = mover(sim, "RULEUMT_Amphibious", 70.0f, 100.0f);
    plain->push_command(move_to({30.0f, 0.0f, 100.0f}), true);
    tick_until([&] { sim.tick(); }, "both waders cross the lake", 240,
               [&] {
                   return std::abs(deep->position().x - 30.0f) < 1.0f &&
                          std::abs(plain->position().x - 30.0f) < 1.0f;
               });
    CHECK(deep->layer() == "Land");
    CHECK(plain->layer() == "Seabed");
}

TEST_CASE("Where a unit stands: the bed for those that walk it, else the surface", "[seabed]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    lake(sim);
    const auto* terrain = sim.terrain();
    Unit* amph = mover(sim, "RULEUMT_Amphibious", 10.0f, 10.0f);
    Unit* land = mover(sim, "RULEUMT_Land", 10.0f, 20.0f);
    Unit* hover = mover(sim, "RULEUMT_Hover", 10.0f, 30.0f);
    Unit* ship = mover(sim, "RULEUMT_Water", 10.0f, 40.0f);
    ship->set_layer("Water");
    CHECK(amph->ground_y(terrain, 30.0f, 30.0f) == 0.0f);
    CHECK(land->ground_y(terrain, 30.0f, 30.0f) == 0.0f);
    CHECK(hover->ground_y(terrain, 30.0f, 30.0f) == kWater);
    CHECK(ship->ground_y(terrain, 30.0f, 30.0f) == kWater);
    // On land, all the same.
    CHECK(amph->ground_y(terrain, 100.0f, 30.0f) == hover->ground_y(terrain, 100.0f, 30.0f));
}

TEST_CASE("A unit's layer changes on the tick after the step that takes it over the shore",
          "[seabed]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    lake(sim);
    const char* code = "changes = 0 "
                       "return { OnLayerChange = function() changes = changes + 1 end }";
    REQUIRE(luaL_loadbuffer(g.L, code, std::strlen(code), "mover") == 0);
    REQUIRE(lua_pcall(g.L, 0, 1, 0) == 0);
    Unit* u = mover(sim, "RULEUMT_Amphibious", 70.0f, 64.0f);
    u->set_lua_table_ref(luaL_ref(g.L, LUA_REGISTRYINDEX));
    const auto changes = [&] {
        lua_getglobal(g.L, "changes");
        const int n = static_cast<int>(lua_tonumber(g.L, -1));
        lua_pop(g.L, 1);
        return n;
    };
    const auto under = [&](const Vector3& at) {
        const f32 surface = kWater + u->layer_change_offset();
        return sim.terrain()->get_terrain_height(at.x, at.z) < surface;
    };
    u->push_command(move_to({30.0f, 0.0f, 64.0f}), true);
    bool crossed = false;
    tick_until(
        [&] {
            const bool was_under = under(u->position());
            sim.tick();
            crossed = !was_under && under(u->position());
        },
        "the unit steps over the shore", 120, [&] { return crossed; });
    CHECK(u->layer() == "Land");
    CHECK(changes() == 0);
    sim.tick();
    CHECK(u->layer() == "Seabed");
    CHECK(changes() == 1);
}

TEST_CASE("A floating unit rides a quarter over the bed where the water is shallower than that",
          "[seabed]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    lake(sim);
    Unit* u = mover(sim, "RULEUMT_AmphibiousFloating", 70.0f, 64.0f);
    u->set_max_speed(1.0f);
    u->push_command(move_to({45.0f, 0.0f, 64.0f}), true);
    tick_until([&] { sim.tick(); }, "the unit is on the water", 300,
               [&] { return u->layer() == "Water"; });
    int shallow = 0;
    for (int t = 0; t < 40; ++t) {
        sim.tick();
        CAPTURE(t);
        const Vector3& at = u->position();
        const f32 over_bed = sim.terrain()->get_terrain_height(at.x, at.z) + 0.25f;
        shallow += over_bed > kWater ? 1 : 0;
        CHECK(at.y == std::max(over_bed, kWater));
    }
    CHECK(shallow > 0);
    CHECK(u->position().y == kWater);
}

TEST_CASE("A unit killed as it steps over the shore still changes its layer", "[seabed]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    lake(sim);
    const char* motion = GENERATE("RULEUMT_Amphibious", "RULEUMT_Hover");
    CAPTURE(motion);
    const char* code = "heard = '' return {"
                       "OnLayerChange = function(self, new, old) heard = heard .. new .. old end}";
    REQUIRE(luaL_loadbuffer(g.L, code, std::strlen(code), "mover") == 0);
    REQUIRE(lua_pcall(g.L, 0, 1, 0) == 0);
    Unit* u = mover(sim, motion, 70.0f, 64.0f);
    u->set_lua_table_ref(luaL_ref(g.L, LUA_REGISTRYINDEX));
    const auto under = [&] {
        const Vector3& at = u->position();
        return sim.terrain()->get_terrain_height(at.x, at.z) < kWater + u->layer_change_offset();
    };
    u->push_command(move_to({30.0f, 0.0f, 64.0f}), true);
    tick_until([&] { sim.tick(); }, "the unit steps over the shore", 120, under);
    REQUIRE(u->layer() == "Land");
    u->begin_dying();
    sim.tick();
    const std::string on = std::string(motion) == "RULEUMT_Hover" ? "Water" : "Seabed";
    CHECK(u->layer() == on);
    lua_getglobal(g.L, "heard");
    CHECK(std::string(lua_tostring(g.L, -1)) == on + "Land");
    lua_pop(g.L, 1);
}

TEST_CASE("A floating unit settles onto the water over its LayerTransitionDuration",
          "[seabed][layer-transition]") {
    // Moho's CUnitMotion::UpdateCurrentLayer and TransitionBetweenLayers (faf-re): on the tick a
    // floating unit's layer becomes Water, its motion blends it from where it stood to the
    // water's surface under it (SnapToWater: the higher of the water and 0.25 over the ground),
    // upright, over the duration's ticks (the seconds times 10), and moves it no other way
    // meanwhile; its velocity is kept. The Salem (URS0201) takes 4 s.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    lake(sim);
    Unit* slow = mover(sim, "RULEUMT_AmphibiousFloating", 70.0f, 40.0f);
    slow->set_layer_transition_duration(4.0f);
    Unit* plain = mover(sim, "RULEUMT_AmphibiousFloating", 70.0f, 90.0f);
    slow->push_command(move_to({30.0f, 0.0f, 40.0f}), true);
    plain->push_command(move_to({30.0f, 0.0f, 90.0f}), true);
    // Each tick, when each reaches the far side
    osc::u32 slow_at = 0, plain_at = 0;
    const auto step = [&] {
        sim.tick();
        if (!slow_at && std::abs(slow->position().x - 30.0f) < 1.0f) slow_at = sim.tick_count();
        if (!plain_at && std::abs(plain->position().x - 30.0f) < 1.0f) plain_at = sim.tick_count();
    };

    Vector3 from;
    tick_until(
        [&] {
            from = slow->position();
            step();
        },
        "the slow one's layer becomes Water", 200, [&] { return slow->layer() == "Water"; });
    REQUIRE(slow->in_layer_transition());
    const f32 ground = sim.terrain()->get_terrain_height(from.x, from.z);
    const f32 to_y = std::max(ground + 0.25f, kWater);
    const Vector3 kept = slow->velocity();
    CHECK(kept.x < -1.0f); // still heading west
    // The first of 39 blend ticks ran with the layer change: 38 more
    for (int k = 1; k <= 39; ++k) {
        INFO("blend tick " << k);
        REQUIRE(slow->in_layer_transition() == (k < 39));
        CHECK(slow->position().x == from.x);
        CHECK(slow->position().z == from.z);
        CHECK(std::abs(slow->position().y - (from.y + (to_y - from.y) * k / 40.0f)) < 1e-4f);
        CHECK(slow->velocity().x == kept.x);
        if (k < 39) step();
    }
    CHECK(osc::sim::quat_rotate(slow->orientation(), {0.0f, 1.0f, 0.0f}).y > 0.9999f);

    // Then it goes on, and arrives the crossing's 39 ticks or so after the other
    tick_until(step, "both reach the far side", 400, [&] { return slow_at != 0 && plain_at != 0; });
    CHECK(slow->layer() == "Water");
    CHECK(std::abs(slow->position().y - kWater) < 0.01f);
    const int late = static_cast<int>(slow_at) - static_cast<int>(plain_at);
    CHECK(late >= 34);
    CHECK(late <= 44);
}

TEST_CASE("A floating unit climbs onto the land it is heading for over its LayerTransitionDuration",
          "[seabed][layer-transition]") {
    // Leaving the water, the blend ends on the ground ten ticks of its velocity ahead
    // (SnapToGround there), so it moves on up the shore as it climbs.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    lake(sim);
    Unit* u = mover(sim, "RULEUMT_AmphibiousFloating", 30.0f, 64.0f);
    u->set_layer("Water");
    u->set_position({30.0f, kWater, 64.0f});
    u->set_layer_transition_duration(2.0f);
    u->push_command(move_to({80.0f, 0.0f, 64.0f}), true);

    Vector3 from;
    tick_until(
        [&] {
            from = u->position();
            sim.tick();
        },
        "the unit's layer becomes Land", 200, [&] { return u->layer() == "Land"; });
    REQUIRE(u->in_layer_transition());
    const Vector3 v = u->velocity();
    REQUIRE(v.x > 1.0f);
    const f32 lead_x = from.x + v.x * 1.0f; // 10 ticks of 0.1 s
    f32 last_x = u->position().x;
    for (int k = 1; k <= 19; ++k) {
        INFO("blend tick " << k);
        REQUIRE(u->in_layer_transition() == (k < 19));
        CHECK(std::abs(u->position().x - (from.x + (lead_x - from.x) * k / 20.0f)) < 1e-4f);
        CHECK(u->position().x >= last_x);
        last_x = u->position().x;
        if (k < 19) sim.tick();
    }
    // On the ramp's ground there, nearly
    const f32 lead_ground = sim.terrain()->get_terrain_height(lead_x, from.z);
    CHECK(std::abs(u->position().y - (from.y + (lead_ground - from.y) * 19 / 20.0f)) < 0.05f);
    CHECK(u->layer() == "Land");
}

TEST_CASE("Without a LayerTransitionDuration a floating unit crosses the shore at once",
          "[seabed][layer-transition]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    lake(sim);
    Unit* u = mover(sim, "RULEUMT_AmphibiousFloating", 70.0f, 64.0f);
    u->push_command(move_to({30.0f, 0.0f, 64.0f}), true);
    Vector3 from;
    tick_until(
        [&] {
            from = u->position();
            sim.tick();
        },
        "the unit's layer becomes Water", 200, [&] { return u->layer() == "Water"; });
    CHECK_FALSE(u->in_layer_transition());
    CHECK(u->position().x != from.x); // it moved on the same tick
}

TEST_CASE("A floating unit is stopped while it crosses the shore", "[seabed][layer-transition]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    lake(sim);
    // (a bare lua_open state has no table library)
    const char* code = "heard = {} "
                       "return { OnMotionHorzEventChange = function(self, new, old) "
                       "local n = 1 while heard[n] do n = n + 1 end heard[n] = new .. '<' .. old "
                       "end }";
    REQUIRE(luaL_loadbuffer(g.L, code, std::strlen(code), "mover") == 0);
    REQUIRE(lua_pcall(g.L, 0, 1, 0) == 0);
    Unit* u = mover(sim, "RULEUMT_AmphibiousFloating", 70.0f, 64.0f);
    u->set_lua_table_ref(luaL_ref(g.L, LUA_REGISTRYINDEX));
    u->set_layer_transition_duration(4.0f);
    const auto heard = [&] {
        std::vector<std::string> out;
        lua_getglobal(g.L, "heard");
        for (int i = 1;; ++i) {
            lua_rawgeti(g.L, -1, i);
            if (lua_isnil(g.L, -1)) {
                lua_pop(g.L, 1);
                break;
            }
            out.emplace_back(lua_tostring(g.L, -1));
            lua_pop(g.L, 1);
        }
        lua_pop(g.L, 1);
        return out;
    };
    u->push_command(move_to({30.0f, 0.0f, 64.0f}), true);
    tick_until([&] { sim.tick(); }, "the unit's layer becomes Water", 200,
               [&] { return u->layer() == "Water"; });
    REQUIRE(u->in_layer_transition());
    std::vector<std::string> events = heard();
    REQUIRE_FALSE(events.empty());
    CHECK(events.back().rfind("Stopped<", 0) == 0);
    const size_t at_crossing = events.size();

    for (int k = 1; k < 39; ++k) {
        sim.tick();
    }
    REQUIRE_FALSE(u->in_layer_transition());
    CHECK(heard().size() == at_crossing);
    sim.tick();
    events = heard();
    REQUIRE(events.size() == at_crossing + 1);
    CHECK((events.back() == "Cruise<Stopped" || events.back() == "TopSpeed<Stopped"));
}

TEST_CASE("A floating unit reaching the water settles on the tilt of its rock, stepped once more",
          "[seabed][layer-transition]") {
    // Moho's SnapToWater and CalcRollHack, with RollDamping 0.5 and RollStability 0.2.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    lake(sim);
    const bool rocks = GENERATE(false, true);
    CAPTURE(rocks);
    Unit* u = mover(sim, "RULEUMT_AmphibiousFloating", 70.0f, 40.0f);
    u->set_layer_transition_duration(4.0f);
    u->push_command(move_to({30.0f, 0.0f, 40.0f}), true);
    ticks(sim, 5);
    if (rocks) {
        u->add_recoil_impulse({0.5f, 0.0f, 4.0f});
    }
    const Vector3 recoil = u->recoil_impulse();
    REQUIRE((std::abs(recoil.z) > 0.1f) == rocks);

    osc::sim::Quaternion facing;
    tick_until(
        [&] {
            facing = u->orientation();
            REQUIRE(u->recoil_impulse().z == recoil.z);
            sim.tick();
        },
        "the unit's layer becomes Water", 200, [&] { return u->layer() == "Water"; });
    REQUIRE(u->in_layer_transition());

    const f32 tilt_x = recoil.x * 0.5f;
    const f32 tilt_z = recoil.z * 0.5f;
    const auto stepped_once = [&] {
        CHECK(u->body_tilt().x == Catch::Approx(tilt_x));
        CHECK(u->body_tilt().z == Catch::Approx(tilt_z));
        CHECK(u->recoil_impulse().x == Catch::Approx(tilt_x - tilt_x * 0.2f));
        CHECK(u->recoil_impulse().z == Catch::Approx(tilt_z - tilt_z * 0.2f));
    };
    stepped_once();

    ticks(sim, 38);
    REQUIRE_FALSE(u->in_layer_transition());
    stepped_once();
    const auto target = osc::sim::tilt_to(facing, {tilt_x, 1.0f, tilt_z});
    const Vector3 up = osc::sim::quat_rotate(osc::sim::quat_nlerp(facing, target, 39.0f / 40.0f),
                                             {0.0f, 1.0f, 0.0f});
    const Vector3 got = osc::sim::quat_rotate(u->orientation(), {0.0f, 1.0f, 0.0f});
    CHECK(got.x == Catch::Approx(up.x).margin(1e-5));
    CHECK(got.y == Catch::Approx(up.y).margin(1e-5));
    CHECK(got.z == Catch::Approx(up.z).margin(1e-5));
    CHECK((got.y < 0.999f) == rocks);
}
