// A stopped surface unit turns its hull to its weapons' work, as Moho's
// CUnitMotion::CalcMoveCommon does (faf-re): toward its first SlavedToBody
// weapon's target with hysteresis (SlavedToBodyArcRange), or AttackAngle off
// it; a parked attack's AttackAngle facing without one. A mobile unit's
// slaved weapon may hold a target outside its heading arc, and fires only
// once it is in it. See ~/.cache/osc-design-drafts/2026-10-05-hull-facing-design.md.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "core/dmath.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/bone_data.hpp"
#include "sim/manipulator.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"

extern "C" {
#include <lua.h>
}

#include <cmath>
#include <memory>
#include <string>
#include <vector>

using osc::f32;
using osc::sim::CommandType;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::sim::Vector3;
using osc::sim::Weapon;

namespace {

constexpr f32 kPi = 3.14159265358979f;
constexpr f32 kDeg = kPi / 180.0f;

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

void flat(SimState& sim) {
    std::vector<osc::u16> heights(129 * 129, 1000);
    osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    sim.build_pathfinding_grid();
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");
    sim.set_fog_of_war("none");
    sim.set_victory_condition("sandbox");
}

/// A land unit facing +Z (heading 0) that turns 90 degrees a second (9 a
/// tick), with one gun of range 40 and no damage.
Unit* hull(SimState& sim, f32 x, f32 z, const std::string& motion = "RULEUMT_Land") {
    auto u = std::make_unique<Unit>();
    u->set_army(0);
    u->set_max_speed(motion == "RULEUMT_None" ? 0.0f : 5.0f);
    u->set_motion_type(motion);
    u->set_position({x, 7.8f, z});
    u->set_motion_target({x, 7.8f, z});
    u->set_max_health(100.0f);
    u->set_health(100.0f);
    Unit::Drive drive;
    drive.max_accel = 50.0f;
    drive.max_brake = 50.0f;
    drive.turn_rate = 90.0f * kDeg;
    drive.turn_degrees = 90.0f;
    u->set_drive(drive);
    auto gun = std::make_unique<Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 40.0f;
    u->add_weapon(std::move(gun));
    auto* raw = u.get();
    sim.entity_registry().register_entity(std::move(u));
    return raw;
}

Unit* dummy(SimState& sim, f32 x, f32 z) {
    auto u = std::make_unique<Unit>();
    u->set_army(1);
    u->set_position({x, 7.8f, z});
    u->set_max_health(100.0f);
    u->set_health(100.0f);
    auto* raw = u.get();
    sim.entity_registry().register_entity(std::move(u));
    return raw;
}

Weapon& gun(Unit& u, size_t i = 0) {
    return *u.weapons()[i];
}

/// The point `dist` away from `u` on the bearing `deg` (0: +Z, 90: +X).
Vector3 at_bearing(const Unit& u, f32 deg, f32 dist) {
    return {u.position().x + dist * osc::dmath::sin(deg * kDeg), 7.8f,
            u.position().z + dist * osc::dmath::cos(deg * kDeg)};
}

f32 heading_deg(const Unit& u) {
    return osc::sim::quat_yaw(u.orientation()) / kDeg;
}

void ticks(SimState& sim, int n) {
    for (int t = 0; t < n; ++t) sim.tick();
}

/// `deg` brought into (-180, 180].
f32 wrap_deg(f32 deg) {
    while (deg > 180.0f) deg -= 360.0f;
    while (deg <= -180.0f) deg += 360.0f;
    return deg;
}

} // namespace

TEST_CASE("Held still or stunned it turns only once let go; an aircraft doesn't", "[hull-facing]") {
    const bool stun = GENERATE(false, true);
    CAPTURE(stun);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* held = hull(sim, 30.0f, 30.0f);
    if (stun) {
        held->set_stunned(1.1);
    } else {
        held->set_immobile(true);
    }
    Unit* plane = hull(sim, 80.0f, 30.0f, "RULEUMT_Air");
    plane->set_layer("Air");
    for (Unit* u : {held, plane}) {
        gun(*u).slaved_to_body = true;
        Unit* foe = dummy(sim, 0, 0);
        foe->set_position(at_bearing(*u, 45.0f, 20.0f));
        foe->place_now();
        gun(*u).set_target_entity(foe->entity_id());
    }
    ticks(sim, 10);
    CHECK(std::abs(heading_deg(*held)) < 0.01f);
    held->set_immobile(false);
    ticks(sim, 10);
    CHECK(std::abs(heading_deg(*held) - 45.0f) < 0.5f);
    CHECK(std::abs(heading_deg(*plane)) < 0.01f);
}

TEST_CASE("A landed aircraft doesn't turn to its slaved weapon's target", "[hull-facing]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* plane = hull(sim, 64.0f, 40.0f, "RULEUMT_Air");
    plane->set_layer("Land");
    REQUIRE_FALSE(plane->is_air_unit());
    gun(*plane).slaved_to_body = true;
    gun(*plane).slaved_arc_range = 50.0f;
    Unit* foe = dummy(sim, 0, 0);
    foe->set_position(at_bearing(*plane, 120.0f, 20.0f));
    foe->place_now();
    gun(*plane).set_target_entity(foe->entity_id());
    Unit* tank = hull(sim, 20.0f, 40.0f);
    gun(*tank).slaved_to_body = true;
    gun(*tank).slaved_arc_range = 50.0f;
    Unit* tank_foe = dummy(sim, 0, 0);
    tank_foe->set_position(at_bearing(*tank, 120.0f, 20.0f));
    tank_foe->place_now();
    gun(*tank).set_target_entity(tank_foe->entity_id());
    ticks(sim, 20);
    CHECK(std::abs(heading_deg(*plane)) < 0.01f);
    CHECK(heading_deg(*tank) > 90.0f);
}

TEST_CASE("attack_angle_heading: Moho's side rule", "[hull-facing]") {
    const auto deg = [](f32 r) { return r / kDeg; };
    CHECK(std::abs(deg(osc::sim::attack_angle_heading(30 * kDeg, 0, 60 * kDeg)) + 30.0f) < 1e-3f);
    CHECK(std::abs(deg(osc::sim::attack_angle_heading(-30 * kDeg, 0, 60 * kDeg)) - 30.0f) < 1e-3f);
    CHECK(std::abs(deg(osc::sim::attack_angle_heading(0, 0, 60 * kDeg)) + 60.0f) < 1e-3f);
    // Across the wrap: heading 170, target at -170 (20 to the right).
    CHECK(
        std::abs(wrap_deg(deg(osc::sim::attack_angle_heading(-170 * kDeg, 170 * kDeg, 60 * kDeg))) -
                 130.0f) < 1e-3f);
}

TEST_CASE("A turret leads a target that steps before its unit by one tick more",
          "[hull-facing][weapons]") {
    for (const bool older : {true, false}) {
        INFO("older target " << older);
        LuaGuard g;
        SimState sim(g.L, nullptr);
        flat(sim);
        Unit* foe = older ? hull(sim, 30.0f, 84.0f) : nullptr;
        Unit* u = hull(sim, 64.0f, 64.0f, "RULEUMT_None");
        if (!foe) {
            foe = hull(sim, 30.0f, 84.0f);
        }
        foe->set_army(1);
        gun(*foe).enabled = false;
        UnitCommand move;
        move.type = CommandType::Move;
        move.target_pos = {120.0f, 7.8f, 84.0f};
        foe->push_command(move, true);

        osc::sim::BoneData bones;
        osc::sim::BoneInfo turret;
        turret.name = "turret";
        bones.bones.push_back(turret);
        bones.index_names();
        u->set_bone_data(&bones);
        u->init_animated_bones();
        auto* aim = static_cast<osc::sim::AimManipulator*>(
            u->add_manipulator(std::make_unique<osc::sim::AimManipulator>()));
        aim->set_weapon(0, "Gun");
        aim->set_yaw_bone(0);
        aim->set_firing_arc(-180.0f, 180.0f, 3600.0f, 0.0f, 0.0f, 0.0f);
        gun(*u).enabled = false;
        gun(*u).lead_target = false;
        gun(*u).set_target_entity(foe->entity_id());

        ticks(sim, 60);
        REQUIRE(foe->tick_velocity().x > 0.4f);
        for (int t = 0; t < 10; ++t) {
            sim.tick();
            const Vector3& at = foe->position();
            const Vector3 more = older ? foe->tick_velocity() : Vector3{};
            const f32 bearing =
                osc::dmath::atan2(at.x + more.x - u->position().x, at.z + more.z - u->position().z);
            CHECK(std::abs(aim->heading() - bearing) / kDeg < 0.1f);
        }
    }
}
