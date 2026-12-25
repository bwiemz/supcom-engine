#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "blueprints/blueprint_store.hpp"
#include "core/dmath.hpp"
#include "core/worker_pool.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/anim_cache.hpp"
#include "sim/bone_cache.hpp"
#include "sim/bone_data.hpp"
#include "sim/manipulator.hpp"
#include "sim/sca_parser.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/state_io.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace osc;
using namespace osc::sim;
using Catch::Matchers::EndsWith;
using Catch::Matchers::WithinAbs;

namespace {

/// root, and a child one unit ahead of it (+Z).
BoneData make_two_bones() {
    BoneData bd;
    BoneInfo root;
    root.name = "root";
    root.parent_index = -1;
    bd.bones.push_back(root);
    BoneInfo child;
    child.name = "child";
    child.parent_index = 0;
    child.local_position = {0, 0, 1};
    child.world_position = {0, 0, 1};
    // Inverse bind: translate by -1 along Z (column-major).
    child.inverse_bind_pose = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, -1, 1};
    bd.bones.push_back(child);
    bd.index_names();
    return bd;
}

AimManipulator& add_gun(Unit& unit, i32 yaw_bone, i32 pitch_bone) {
    auto& aim =
        static_cast<AimManipulator&>(*unit.add_manipulator(std::make_unique<AimManipulator>()));
    aim.set_yaw_bone(yaw_bone);
    aim.set_pitch_bone(pitch_bone);
    return aim;
}

f32 unit_bone_heading(const Unit& unit, i32 bone) {
    const Vector3 ahead = unit.bone_world_forward(bone);
    return std::atan2(ahead.x, ahead.z);
}

BoneData make_master_and_slave() {
    BoneData bd;
    BoneInfo root;
    root.name = "root";
    root.parent_index = -1;
    bd.bones.push_back(root);
    BoneInfo master;
    master.name = "master";
    master.parent_index = 0;
    master.local_rotation = quat_axis_angle('z', 1.5707963f);
    master.world_rotation = master.local_rotation;
    bd.bones.push_back(master);
    BoneInfo slave;
    slave.name = "slave";
    slave.parent_index = 0;
    bd.bones.push_back(slave);
    bd.index_names();
    return bd;
}

/// Two frames moving only the root, from the origin to (1, 0, 0).
SCAData root_slide() {
    SCAData sca;
    sca.num_frames = 2;
    sca.num_bones = 1;
    sca.duration = 1.0f;
    sca.bone_names.push_back("root");
    sca.parent_indices.push_back(-1);
    const Quaternion identity{0, 0, 0, 1};
    sca.frames.push_back({0.0f, {{{0, 0, 0}, identity}}});
    sca.frames.push_back({1.0f, {{{1, 0, 0}, identity}}});
    return sca;
}

std::array<u32, 4> bits(const Quaternion& q) {
    return {std::bit_cast<u32>(q.x), std::bit_cast<u32>(q.y), std::bit_cast<u32>(q.z),
            std::bit_cast<u32>(q.w)};
}

void set_lua_handle(lua_State* L, const char* name, Entity& e) {
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, &e);
    lua_rawset(L, -3);
    lua_setglobal(L, name);
}

} // namespace

TEST_CASE("A bone the animation leaves alone follows its animated parent", "[pose]") {
    BoneData bd = make_two_bones();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();
    AnimCache cache(nullptr);
    cache.inject("/slide.sca", root_slide());

    auto& anim =
        static_cast<AnimManipulator&>(*unit.add_manipulator(std::make_unique<AnimManipulator>()));
    anim.play_anim("/slide.sca", false, &cache);
    anim.set_rate(1.0f);
    unit.tick_manipulators(1.0f, nullptr);

    const BonePose child = unit.bone_pose(1);
    CHECK_THAT(child.position.x, WithinAbs(1.0, 1e-5));
    CHECK_THAT(child.position.z, WithinAbs(1.0, 1e-5));
    // The renderer's matrix moves the child's vertices with the root.
    const auto skin = unit.animated_bone_matrices()[1];
    CHECK_THAT(skin[12], WithinAbs(1.0, 1e-5));
    CHECK_THAT(skin[14], WithinAbs(0.0, 1e-5));
}

TEST_CASE("A rotator turns its bone on top of the animation", "[pose]") {
    BoneData bd = make_two_bones();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();
    AnimCache cache(nullptr);
    cache.inject("/slide.sca", root_slide());

    auto& anim =
        static_cast<AnimManipulator&>(*unit.add_manipulator(std::make_unique<AnimManipulator>()));
    anim.play_anim("/slide.sca", false, &cache);
    anim.set_rate(1.0f);
    auto& rotator = static_cast<RotateManipulator&>(
        *unit.add_manipulator(std::make_unique<RotateManipulator>()));
    rotator.set_bone_index(1);
    rotator.set_axis({0, 1, 0});
    rotator.set_current_angle(90.0f);
    unit.tick_manipulators(1.0f, nullptr);

    // Still carried along by the root, and turned 90 deg about Y: its
    // forward (+Z) now points along +X.
    const BonePose child = unit.bone_pose(1);
    CHECK_THAT(child.position.x, WithinAbs(1.0, 1e-5));
    const Vector3 forward = quat_rotate(child.rotation, {0, 0, 1});
    CHECK_THAT(forward.x, WithinAbs(1.0, 1e-5));
    CHECK_THAT(forward.z, WithinAbs(0.0, 1e-5));
    // Its skinning matrix carries the turn: the local X column maps to -Z.
    const auto skin = unit.animated_bone_matrices()[1];
    CHECK_THAT(skin[0], WithinAbs(0.0, 1e-5));
    CHECK_THAT(skin[2], WithinAbs(-1.0, 1e-5));
}

TEST_CASE("With no manipulator moving a bone the pose is the bind pose", "[pose]") {
    BoneData bd = make_two_bones();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();
    auto& rotator = static_cast<RotateManipulator&>(
        *unit.add_manipulator(std::make_unique<RotateManipulator>()));
    rotator.set_bone_index(1);
    rotator.set_enabled(false);
    unit.tick_manipulators(0.1f, nullptr);

    CHECK_THAT(unit.bone_pose(1).position.z, WithinAbs(1.0, 1e-6));
    const auto skin = unit.animated_bone_matrices()[1];
    CHECK_THAT(skin[0], WithinAbs(1.0, 1e-6));
    CHECK_THAT(skin[14], WithinAbs(0.0, 1e-6));
}

TEST_CASE("An animator plays at rate 1, and is done as Moho's is", "[pose]") {
    // Retail's FactoryUnit.FinishBuildThread: CreateAnimator(self):PlayAnim(anim),
    // then WaitFor it. Moho's starts at rate 1 and signals done with no
    // animation, at rate 0, or at a one-shot's end (faf-re).
    AnimCache cache(nullptr);
    cache.inject("/slide.sca", root_slide()); // one second long
    AnimManipulator anim;
    CHECK_FALSE(anim.is_at_goal()); // nothing played: Moho's event starts unsignaled

    anim.play_anim("/slide.sca", false, &cache);
    CHECK(anim.rate() == 1.0f); // PlayAnim alone plays it
    CHECK_FALSE(anim.is_at_goal());
    anim.tick(0.5f);
    CHECK_THAT(anim.animation_fraction(), WithinAbs(0.5, 1e-6));
    CHECK_FALSE(anim.is_at_goal());
    anim.tick(0.5f);
    CHECK(anim.is_at_goal()); // a one-shot at its end

    // A looping one is never done while it plays...
    anim.play_anim("/slide.sca", true, &cache);
    for (int i = 0; i < 5; ++i) anim.tick(0.5f);
    CHECK_FALSE(anim.is_at_goal());
    // ...but at rate 0 (a held pose) it is.
    anim.set_rate(0.0f);
    CHECK(anim.is_at_goal());

    // An animation that doesn't load is done at once.
    anim.set_rate(1.0f);
    anim.play_anim("/missing.sca", false, &cache);
    CHECK(anim.is_at_goal());
}

TEST_CASE("A one-shot animator set back after its end is done again at its start", "[pose]") {
    AnimCache cache(nullptr);
    cache.inject("/slide.sca", root_slide());
    AnimManipulator anim;
    anim.play_anim("/slide.sca", false, &cache);
    for (int i = 0; i < 10; ++i) {
        anim.tick(0.1f);
    }
    REQUIRE(anim.is_at_goal());
    REQUIRE(anim.animation_time() == 1.0f);

    anim.set_rate(-1.0f);
    CHECK_FALSE(anim.is_at_goal());
    for (int i = 0; i < 9; ++i) {
        anim.tick(0.1f);
        CHECK_FALSE(anim.is_at_goal());
    }
    anim.tick(0.1f);
    CHECK(anim.is_at_goal());
    CHECK(anim.animation_time() == 0.0f);

    anim.set_rate(1.0f);
    CHECK_FALSE(anim.is_at_goal());
}

TEST_CASE("An animator's playhead runs in seconds, as Moho's", "[pose]") {
    SCAData slow = root_slide();
    slow.duration = 10.0f;
    AnimCache cache(nullptr);
    cache.inject("/slow.sca", slow);
    AnimManipulator anim;
    anim.play_anim("/slow.sca", false, &cache);
    for (const f32 rate : {1.0f, -1.0f}) {
        anim.set_rate(rate);
        for (int i = 0; i < 99; ++i) {
            anim.tick(0.1f);
            CHECK_FALSE(anim.is_at_goal());
        }
        anim.tick(0.1f);
        CHECK(anim.is_at_goal());
        CHECK(anim.animation_time() == (rate > 0.0f ? 10.0f : 0.0f));
    }
}

TEST_CASE("An animator's signal changes at a tick or a rate, not at a set time", "[pose]") {
    AnimCache cache(nullptr);
    cache.inject("/slide.sca", root_slide());
    AnimManipulator anim;
    anim.play_anim("/slide.sca", false, &cache);
    anim.set_animation_fraction(1.0f);
    CHECK_FALSE(anim.is_at_goal());
    anim.tick(0.1f);
    CHECK(anim.is_at_goal());

    anim.set_animation_time(0.0f);
    CHECK(anim.is_at_goal());
    anim.tick(0.1f);
    CHECK_FALSE(anim.is_at_goal());
    anim.set_rate(0.0f);
    CHECK(anim.is_at_goal());
}

TEST_CASE("A storage manipulator eases its bone with its army's stored resource", "[pose]") {
    // A mass storage's block: 0.3 down when the army's storage is empty, level when full
    // (CreateStorageManip(self, 'Block', 'MASS', 0, 0, -0.3, 0, 0, 0)).
    lua::LuaState lua;
    SimState sim(lua.raw(), nullptr);
    sim.add_army("ARMY_1", "ARMY_1");
    auto& economy = sim.get_army(0)->economy();
    economy.mass.max_storage = 1000;
    economy.mass.stored = 1000;
    economy.energy.max_storage = 1000;
    economy.energy.stored = 0;
    Unit unit;
    unit.set_army(0);
    StorageManipulator mass(&sim, true, {0, 0, -0.3f}, {0, 0, 0});
    mass.set_owner(&unit);
    CHECK(mass.current().z == -0.3f); // it starts empty

    // A tenth of the way toward full each tick, as Moho eases it.
    mass.tick(0.1f);
    CHECK_THAT(mass.current().z, WithinAbs(-0.27, 1e-6));
    for (int i = 0; i < 29; ++i) mass.tick(0.1f);
    CHECK_THAT(mass.current().z, WithinAbs(-0.3 * std::pow(0.9, 30), 1e-5));

    // An energy one follows energy, which is empty.
    StorageManipulator energy(&sim, false, {0, 0, -0.3f}, {0, 0, 0});
    energy.set_owner(&unit);
    energy.tick(0.1f);
    CHECK_THAT(energy.current().z, WithinAbs(-0.3, 1e-6));

    // Held while the unit is being built.
    const f32 held = mass.current().z;
    unit.set_is_being_built(true);
    mass.tick(0.1f);
    CHECK(mass.current().z == held);

    // An army with no storage at all reads as empty.
    unit.set_is_being_built(false);
    economy.mass.max_storage = 0;
    mass.tick(0.1f);
    CHECK_THAT(mass.current().z, WithinAbs(held * 0.9 - 0.3 * 0.1, 1e-6));

    // It moves its bone along the bone's own axes.
    PoseLocals pose;
    pose.local.resize(2);
    mass.set_bone_index(1);
    mass.apply_pose(pose);
    CHECK(pose.changed);
    CHECK_THAT(pose.local[1].position.z, WithinAbs(mass.current().z, 1e-6));
}

TEST_CASE("A directional animation runs backward while its unit backs up", "[pose]") {
    // Moho's CAnimationManipulator negates the rate while the unit's
    // velocity is against its facing (SetDirectionalAnim; the Megalith's walk).
    AnimCache cache(nullptr);
    cache.inject("/slide.sca", root_slide()); // one second long
    Unit unit;
    AnimManipulator anim;
    anim.set_owner(&unit);
    anim.play_anim("/slide.sca", true, &cache);
    anim.tick(0.5f);
    REQUIRE_THAT(anim.animation_fraction(), WithinAbs(0.5, 1e-6));

    const auto move_to = [&](f32 z) {
        unit.set_position({0, 0, z});
        unit.advance_coords();
    };
    unit.advance_coords();
    move_to(-0.1f);
    anim.tick(0.25f); // backing up, but not directional: forward
    CHECK_THAT(anim.animation_fraction(), WithinAbs(0.75, 1e-6));

    anim.set_directional(true);
    anim.tick(0.25f); // now backward
    CHECK_THAT(anim.animation_fraction(), WithinAbs(0.5, 1e-6));

    move_to(0.1f);
    anim.tick(0.25f); // moving ahead again: forward
    CHECK_THAT(anim.animation_fraction(), WithinAbs(0.75, 1e-6));

    unit.set_orientation(euler_to_quat(3.1415927f, 0, 0)); // ahead on the map is behind it now
    unit.advance_coords();
    move_to(0.3f);
    anim.tick(0.25f);
    CHECK_THAT(anim.animation_fraction(), WithinAbs(0.5, 1e-6));
}

TEST_CASE("A motion-scaled animation plays at its unit's speed over its MaxSpeed", "[pose]") {
    AnimCache cache(nullptr);
    cache.inject("/slide.sca", root_slide());
    Unit unit;
    unit.set_max_speed(4.0f);
    AnimManipulator anim;
    anim.set_owner(&unit);
    anim.set_motion_scaled(true);
    anim.play_anim("/slide.sca", true, &cache);

    // No motor: its speed is how far it was moved in the last tick.
    unit.advance_coords();
    unit.set_position({0.1f, 0, 0}); // a quarter of MaxSpeed
    unit.advance_coords();
    anim.tick(0.1f);
    CHECK_THAT(anim.animation_fraction(), WithinAbs(0.025, 1e-6));

    unit.advance_coords(); // it stood still
    anim.tick(0.1f);
    CHECK_THAT(anim.animation_fraction(), WithinAbs(0.025, 1e-6));

    unit.set_orientation(euler_to_quat(0.1f, 0, 0)); // it turned on the spot
    unit.advance_coords();
    anim.tick(0.1f);
    CHECK_THAT(anim.animation_fraction(), WithinAbs(0.05, 1e-6));

    unit.set_position({0.5f, 0, 0}); // MaxSpeed
    unit.advance_coords();
    anim.tick(0.1f);
    CHECK_THAT(anim.animation_fraction(), WithinAbs(0.15, 1e-6));
}

TEST_CASE("A walk is advanced by Moho's order of arithmetic", "[pose]") {
    // Speed / MaxSpeed * 10 * rate * 0.1: a Cybran commander's numbers. By another order the clip
    // comes round to exactly 0.
    AnimCache cache(nullptr);
    cache.inject("/slide.sca", root_slide());
    Unit unit;
    unit.set_max_speed(1.7f);
    AnimManipulator anim;
    anim.set_owner(&unit);
    anim.set_motion_scaled(true);
    anim.play_anim("/slide.sca", true, &cache);
    anim.set_rate(1.7f);
    unit.advance_coords();
    for (int tick = 1; tick <= 20; ++tick) {
        unit.set_position({tick % 2 == 1 ? 0.1f : 0.0f, 0, 0});
        unit.advance_coords();
        anim.tick(0.1f);
    }
    CHECK(anim.animation_fraction() == 2.38418579e-07f);
}

TEST_CASE("A yaw-only aim controller is on target by its heading, whatever its pitch",
          "[pose][aim]") {
    // YawOnlyOnTarget (the Torrent's missile racks: pitch fixed at 55 deg):
    // Moho's CAimManipulator::CheckTracking skips the pitch lane's test. The
    // barrel still turns toward the target, within its arc.
    for (const bool yaw_only : {false, true}) {
        BoneData bd = make_two_bones();
        Unit unit;
        unit.set_bone_data(&bd);
        unit.init_animated_bones();
        auto& aim =
            static_cast<AimManipulator&>(*unit.add_manipulator(std::make_unique<AimManipulator>()));
        aim.set_yaw_bone(0);
        aim.set_pitch_bone(1);
        aim.set_firing_arc(-180.0f, 180.0f, 90.0f, 55.0f, 55.0f, 90.0f);
        aim.set_yaw_only_on_target(yaw_only);
        // Level, 100 ahead and 30 degrees to the side: the heading must turn.
        const f32 side = 100.0f * std::sin(0.5235988f);
        const f32 ahead = 100.0f * std::cos(0.5235988f);
        aim.set_target({side, 1.0f, ahead}, 2.0f * 0.0174533f);
        bool ever = false;
        bool early = false;
        for (int t = 0; t < 20; ++t) {
            unit.tick_manipulators(0.1f, nullptr);
            // 30 degrees at 90 a second takes 3-4 ticks
            if (t < 2 && aim.on_target()) early = true;
            ever = ever || aim.on_target();
        }
        CHECK(ever == yaw_only);
        CHECK_FALSE(early);
        CHECK_THAT(aim.pitch(), WithinAbs(55.0 * 0.0174533, 1e-3));
        CHECK_THAT(aim.heading(), WithinAbs(0.5235988, 2.0 * 0.0174533));
    }
}

TEST_CASE("A disabled aim controller of an AimsStraightOnDisable weapon turns back ahead",
          "[pose][aim]") {
    // Moho's CAimManipulator::ManipulatorUpdate: disabled, a controller runs
    // on only if its weapon AimsStraightOnDisable, and then takes no target:
    // its reset time over, it turns back to straight ahead (and is never on
    // target, so its weapon doesn't fire). Without, a disabled one isn't run.
    for (const bool straight : {false, true}) {
        BoneData bd = make_two_bones();
        Unit unit;
        unit.set_bone_data(&bd);
        unit.init_animated_bones();
        auto& aim =
            static_cast<AimManipulator&>(*unit.add_manipulator(std::make_unique<AimManipulator>()));
        aim.set_yaw_bone(0);
        aim.set_pitch_bone(1);
        aim.set_firing_arc(-180.0f, 180.0f, 90.0f, -90.0f, 90.0f, 90.0f);
        aim.set_reset_pose_ticks(5);
        aim.set_aims_straight_on_disable(straight);
        const f32 side = 100.0f * std::sin(0.5235988f);
        const f32 ahead = 100.0f * std::cos(0.5235988f);
        aim.set_target({side, 1.0f, ahead}, 2.0f * 0.0174533f);
        for (int t = 0; t < 10; ++t) unit.tick_manipulators(0.1f, nullptr);
        REQUIRE_THAT(aim.heading(), WithinAbs(0.5235988, 2.0 * 0.0174533));
        REQUIRE(aim.on_target());

        aim.set_enabled(false);
        // Its reset time: held where it was
        for (int t = 0; t < 4; ++t) unit.tick_manipulators(0.1f, nullptr);
        CHECK_THAT(aim.heading(), WithinAbs(0.5235988, 2.0 * 0.0174533));
        for (int t = 0; t < 10; ++t) unit.tick_manipulators(0.1f, nullptr);
        if (straight) {
            CHECK_THAT(aim.heading(), WithinAbs(0.0, 1e-4));
            CHECK_FALSE(aim.on_target());
        } else {
            CHECK_THAT(aim.heading(), WithinAbs(0.5235988, 2.0 * 0.0174533));
        }
    }
}

TEST_CASE("An aim controller holds a lost target's pose for its weapon's ticks, then turns back",
          "[pose][aim]") {
    // Moho's CAimManipulator::ManipulatorUpdate (mResetTime)
    for (const int set : {0, 3}) {
        BoneData bd = make_two_bones();
        Unit unit;
        unit.set_bone_data(&bd);
        unit.init_animated_bones();
        auto gun = std::make_unique<Weapon>();
        gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
        gun->weapon_index = 0;
        gun->aim_reset_ticks = 5;
        unit.add_weapon(std::move(gun));
        auto& aim =
            static_cast<AimManipulator&>(*unit.add_manipulator(std::make_unique<AimManipulator>()));
        aim.set_yaw_bone(0);
        aim.set_pitch_bone(1);
        aim.set_weapon(0, "Gun");
        aim.set_firing_arc(-180.0f, 180.0f, 90.0f, -90.0f, 90.0f, 90.0f);
        aim.set_reset_pose_ticks(set);
        const f32 side = 100.0f * std::sin(0.5235988f);
        const f32 ahead = 100.0f * std::cos(0.5235988f);
        aim.set_target({side, 1.0f, ahead}, 2.0f * 0.0174533f);
        for (int t = 0; t < 10; ++t) {
            unit.tick_manipulators(0.1f, nullptr);
        }
        const f32 held = aim.heading();
        REQUIRE_THAT(held, WithinAbs(0.5235988, 2.0 * 0.0174533));

        aim.clear_target();
        const int hold = set > 0 ? set : 5;
        INFO("hold " << hold);
        for (int t = 0; t < hold; ++t) {
            unit.tick_manipulators(0.1f, nullptr);
            CHECK(aim.heading() == held);
        }
        unit.tick_manipulators(0.1f, nullptr);
        CHECK(aim.heading() < held);
    }
}

TEST_CASE("An aim controller's pitch arc is measured from its barrel as the animation left it",
          "[pose][aim]") {
    constexpr f32 kDeg = 0.0174533f;
    for (const f32 tilt : {0.0f, 30.0f}) {
        BoneData bd = make_two_bones();
        bd.bones[1].local_rotation = quat_axis_angle('x', -90.0f * kDeg);
        Unit unit;
        unit.set_bone_data(&bd);
        unit.init_animated_bones();
        SCAData sca = root_slide();
        sca.num_bones = 2;
        sca.bone_names.push_back("child");
        sca.parent_indices.push_back(0);
        for (auto& frame : sca.frames) {
            frame.bones[0].position = {0, 0, 0};
            frame.bones.push_back({{0, 0, 1}, quat_axis_angle('x', -tilt * kDeg)});
        }
        AnimCache cache(nullptr);
        cache.inject("/unpack.sca", sca);
        auto& anim = static_cast<AnimManipulator&>(
            *unit.add_manipulator(std::make_unique<AnimManipulator>()));
        anim.play_anim("/unpack.sca", false, &cache);
        anim.set_rate(1.0f);
        unit.tick_manipulators(1.0f, nullptr);

        auto& aim =
            static_cast<AimManipulator&>(*unit.add_manipulator(std::make_unique<AimManipulator>()));
        aim.set_precedence(10);
        aim.set_yaw_bone(0);
        aim.set_pitch_bone(1);
        aim.set_firing_arc(-180.0f, 180.0f, 90.0f, -45.0f, 45.0f, 90.0f);
        const f32 up = 70.0f * kDeg;
        const f32 heading = 30.0f * kDeg;
        aim.set_target({1000.0f * std::cos(up) * std::sin(heading), 1000.0f * std::sin(up),
                        1000.0f * std::cos(up) * std::cos(heading)},
                       2.0f * kDeg);
        bool ever = false;
        for (int t = 0; t < 30; ++t) {
            unit.tick_manipulators(0.1f, nullptr);
            ever = ever || aim.on_target();
        }
        CHECK(ever == (tilt > 0.0f));
        const Vector3 barrel = quat_rotate(unit.bone_pose(1).rotation, {0, 0, 1});
        const f32 elevation = std::asin(barrel.y);
        CHECK_THAT(elevation, WithinAbs((tilt > 0.0f ? 70.0f : 45.0f) * kDeg, 2.0f * kDeg));
    }
}

TEST_CASE("AttachBoneToEntityBone pins the unit's bone to the entity", "[pose][lua]") {
    // sim/Unit.lua's debris: self:AttachBoneToEntityBone(partBone, boneProj, -1, false)
    lua::LuaState lua;
    SimState sim(lua.raw(), nullptr);
    lua::register_sim_bindings(lua, sim);
    lua::register_moho_bindings(lua, sim);
    BoneData bd = make_two_bones();
    bd.model_scale = 0.5f;
    auto owned = std::make_unique<Unit>();
    owned->set_bone_data(&bd);
    owned->init_animated_bones();
    owned->set_position({10, 0, 20});
    owned->set_orientation({0, 0.7071068f, 0, 0.7071068f});
    Unit& unit = *owned;
    sim.entity_registry().register_entity(std::move(owned));
    auto target_owned = std::make_unique<Entity>();
    target_owned->set_position({12, 3, 25});
    Entity& target = *target_owned;
    sim.entity_registry().register_entity(std::move(target_owned));
    lua_State* L = lua.raw();
    set_lua_handle(L, "u", unit);
    set_lua_handle(L, "proj", target);

    REQUIRE(lua.do_string("manip = moho.entity_methods.AttachBoneToEntityBone(u, 'child', proj, "
                          "-1, false)")
                .ok());
    REQUIRE(lua.do_string("assert(manip.Destroy)").ok());
    CHECK_FALSE(target.parent_entity_id());

    unit.tick_manipulators(0.1f, L);
    Vector3 at = unit.bone_world_position(1);
    CHECK_THAT(at.x, WithinAbs(12.0, 1e-4));
    CHECK_THAT(at.y, WithinAbs(3.0, 1e-4));
    CHECK_THAT(at.z, WithinAbs(25.0, 1e-4));

    target.set_position({15, 8, 30});
    target.set_orientation({0.3826834f, 0, 0, 0.9238795f});
    target.place_now();
    unit.tick_manipulators(0.1f, L);
    at = unit.bone_world_position(1);
    CHECK_THAT(at.x, WithinAbs(15.0, 1e-4));
    CHECK_THAT(at.y, WithinAbs(8.0, 1e-4));
    CHECK_THAT(at.z, WithinAbs(30.0, 1e-4));
    const Quaternion turned = unit.bone_world_rotation(1);
    CHECK_THAT(turned.x, WithinAbs(0.3826834, 1e-4));
    CHECK_THAT(turned.w, WithinAbs(0.9238795, 1e-4));
    CHECK_THAT(unit.bone_world_position(0).x, WithinAbs(10.0, 1e-4));

    target.mark_destroyed();
    unit.tick_manipulators(0.1f, L);
    CHECK(unit.bone_world_position(1).y < -1000.0f);
}

TEST_CASE("A builder arm calls its unit's builder tracking hooks as it starts and stops turning",
          "[pose][build]") {
    lua_State* L = lua_open();
    const char* code =
        "tracked = ''"
        " return {OnStartBuilderTracking = function() tracked = tracked .. 'start,' end,"
        " OnStopBuilderTracking = function() tracked = tracked .. 'stop,' end}";
    REQUIRE(luaL_loadbuffer(L, code, std::strlen(code), "unit") == 0);
    REQUIRE(lua_pcall(L, 0, 1, 0) == 0);
    const auto tracked = [&] {
        lua_getglobal(L, "tracked");
        std::string v = lua_tostring(L, -1);
        lua_pop(L, 1);
        lua_pushstring(L, "");
        lua_setglobal(L, "tracked");
        return v;
    };

    BoneData bd = make_two_bones();
    Unit unit;
    unit.set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    unit.set_bone_data(&bd);
    unit.init_animated_bones();
    auto& arm =
        static_cast<AimManipulator&>(*unit.add_manipulator(std::make_unique<AimManipulator>()));
    arm.set_builder_arm(true);
    arm.set_yaw_bone(1);
    arm.set_firing_arc(-180.0f, 180.0f, 90.0f, -90.0f, 90.0f, 90.0f);
    arm.note_pose();
    arm.set_target({10.0f, 0.0f, 11.0f}, 0.2617994f);

    unit.tick_manipulators(0.1f, L);
    CHECK(tracked() == "start,");
    for (int i = 0; i < 4; ++i) {
        unit.tick_manipulators(0.1f, L);
    }
    CHECK(tracked().empty());
    unit.tick_manipulators(0.1f, L);
    CHECK(tracked() == "stop,");

    arm.clear_target();
    unit.tick_manipulators(0.1f, L);
    CHECK(tracked() == "start,");
    CHECK_THAT(arm.heading(), WithinAbs(0.95 * 3.14159265 / 4.0, 1e-4));
    for (int i = 0; i < 19; ++i) {
        unit.tick_manipulators(0.1f, L);
    }
    CHECK(tracked().empty());
    unit.tick_manipulators(0.1f, L);
    CHECK(tracked() == "stop,");
    CHECK(arm.heading() == 0.0f);
    lua_close(L);
}

TEST_CASE("A builder arm aims in its bone's frame as the manipulators before it turned it",
          "[pose][build]") {
    BoneData bd = make_two_bones();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();
    auto& rotator = static_cast<RotateManipulator&>(
        *unit.add_manipulator(std::make_unique<RotateManipulator>()));
    rotator.set_bone_index(1);
    rotator.set_axis({0, 1, 0});
    rotator.set_current_angle(90.0f);
    rotator.set_precedence(0);
    auto& arm =
        static_cast<AimManipulator&>(*unit.add_manipulator(std::make_unique<AimManipulator>()));
    arm.set_precedence(10);
    arm.set_builder_arm(true);
    arm.set_yaw_bone(1);
    arm.set_firing_arc(-180.0f, 180.0f, 360.0f, -90.0f, 90.0f, 360.0f);
    arm.set_target({0.0f, 0.0f, 11.0f}, 0.2617994f);

    for (int i = 0; i < 3; ++i) {
        unit.tick_manipulators(0.1f, nullptr);
    }
    CHECK_THAT(arm.heading(), WithinAbs(-1.5707963, 1e-6));
    CHECK(arm.on_target());
    const Vector3 forward = quat_rotate(unit.bone_pose(1).rotation, {0, 0, 1});
    CHECK_THAT(forward.z, WithinAbs(1.0, 1e-5));
}

TEST_CASE("A builder arm aims from where its reference bone stood in the last pose",
          "[pose][build]") {
    BoneData bd = make_two_bones();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();
    auto& arm =
        static_cast<AimManipulator&>(*unit.add_manipulator(std::make_unique<AimManipulator>()));
    arm.set_builder_arm(true);
    arm.set_yaw_bone(1);
    arm.set_firing_arc(-180.0f, 180.0f, 3600.0f, -90.0f, 90.0f, 3600.0f);
    unit.tick_manipulators(0.1f, nullptr);

    arm.set_target({10.0f, 0.0f, 11.0f}, 0.2617994f);
    unit.set_position({5.0f, 0.0f, 0.0f});
    unit.tick_manipulators(0.1f, nullptr);
    CHECK_THAT(arm.heading(), WithinAbs(0.78539816, 1e-6));
    unit.tick_manipulators(0.1f, nullptr);
    CHECK_THAT(arm.heading(), WithinAbs(std::atan2(5.0, 10.0), 1e-6));
}

TEST_CASE("An idle builder arm's pitch settles where Moho's fast arc cosine puts it",
          "[pose][build]") {
    BoneData bd = make_two_bones();
    BoneInfo barrel;
    barrel.name = "barrel";
    barrel.parent_index = 1;
    bd.bones.push_back(barrel);
    bd.index_names();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();
    auto& arm =
        static_cast<AimManipulator&>(*unit.add_manipulator(std::make_unique<AimManipulator>()));
    arm.set_builder_arm(true);
    arm.set_yaw_bone(1);
    arm.set_pitch_bone(2);
    arm.set_firing_arc(-180.0f, 180.0f, 360.0f, -90.0f, 90.0f, 360.0f);

    unit.tick_manipulators(0.1f, nullptr);
    CHECK(arm.heading() == 0.0f);
    CHECK(arm.pitch() == 6.75916672e-05f);
}

TEST_CASE("A turret with no target rests where Moho's fast arc cosine puts its pitch",
          "[pose][aim]") {
    struct Arc {
        f32 centre;
        f32 range;
        f32 pitch;
    };
    // TurretPitch, TurretPitchRange: the commanders' guns and the Cybran tech 2 point defence
    for (const Arc& arc :
         {Arc{0.0f, 30.0f, 6.75916672e-05f}, Arc{10.0f, 55.0f, std::bit_cast<f32>(0x3aa31100u)}}) {
        INFO("centre " << arc.centre);
        BoneData bd = make_two_bones();
        Unit unit;
        unit.set_bone_data(&bd);
        unit.init_animated_bones();
        auto& aim = add_gun(unit, 0, 1);
        aim.set_firing_arc(-180.0f, 180.0f, 90.0f, arc.centre - arc.range, arc.centre + arc.range,
                           90.0f);
        for (int i = 0; i < 2; ++i) {
            unit.tick_manipulators(0.1f, nullptr);
            CHECK(aim.heading() == 0.0f);
            CHECK(aim.pitch() == arc.pitch);
        }
        const Quaternion barrel = unit.bone_world_rotation(1);
        CHECK(barrel.x == osc::dmath::sin(-arc.pitch * 0.5f));
        CHECK(barrel.w == osc::dmath::cos(-arc.pitch * 0.5f));
    }
}

TEST_CASE("A turret points above a target below its arc's centre by what Moho's arc cosine is off",
          "[pose][aim]") {
    constexpr f32 kDeg = 0.0174532925f;
    struct Case {
        f32 centre;
        f32 target;
        f32 off;
    };
    // degrees
    for (const Case& c :
         {Case{0.0f, 0.0f, 0.004f}, Case{0.0f, 30.0f, 0.0f}, Case{0.0f, -30.0f, 0.868f},
          Case{45.0f, 45.0f, 0.004f}, Case{45.0f, 0.0f, 2.911f}, Case{-30.0f, -45.0f, 0.157f}}) {
        INFO("centre " << c.centre << ", target " << c.target);
        BoneData bd = make_two_bones();
        Unit unit;
        unit.set_bone_data(&bd);
        unit.init_animated_bones();
        auto& aim = add_gun(unit, 0, 1);
        aim.set_firing_arc(-180.0f, 180.0f, 360.0f, c.centre - 50.0f, c.centre + 50.0f, 360.0f);
        aim.set_target({60.0f * std::cos(c.target * kDeg), 100.0f * std::sin(c.target * kDeg),
                        80.0f * std::cos(c.target * kDeg)},
                       0.1f * kDeg);
        for (int i = 0; i < 5; ++i) {
            unit.tick_manipulators(0.1f, nullptr);
        }
        CHECK(aim.on_target());
        CHECK_THAT(aim.pitch(), WithinAbs((c.target + c.off) * kDeg, 0.005 * kDeg));
        const Vector3 shot = unit.bone_world_forward(1);
        CHECK_THAT(std::asin(shot.y), WithinAbs((c.target + c.off) * kDeg, 0.005 * kDeg));
        CHECK_THAT(std::atan2(shot.x, shot.z), WithinAbs(std::atan2(0.6, 0.8), 1e-5));
    }
}

TEST_CASE("A turret at the end of its arc is on target within its tolerance", "[pose][aim]") {
    constexpr f32 kDeg = 0.0174532925f;
    for (const f32 past : {1.0f, 3.0f}) {
        for (const bool heading : {true, false}) {
            INFO((heading ? "heading" : "pitch") << " past by " << past);
            BoneData bd = make_two_bones();
            Unit unit;
            unit.set_bone_data(&bd);
            unit.init_animated_bones();
            auto& aim = add_gun(unit, 0, 1);
            aim.set_firing_arc(-20.0f, 20.0f, 360.0f, -20.0f, 20.0f, 360.0f);
            const f32 a = (20.0f + past) * kDeg;
            const f32 out = 100.0f * std::sin(a);
            aim.set_target(heading ? Vector3{out, 0.0f, 100.0f * std::cos(a)}
                                   : Vector3{0.0f, out, 100.0f * std::cos(a)},
                           2.0f * kDeg);
            for (int i = 0; i < 3; ++i) {
                unit.tick_manipulators(0.1f, nullptr);
            }
            CHECK_THAT(heading ? aim.heading() : aim.pitch(), WithinAbs(20.0f * kDeg, 1e-6));
            CHECK(aim.on_target() == (past < 2.0f));
        }
    }
}

TEST_CASE("A turret aims from its muzzle in the last pose", "[pose][aim]") {
    BoneData bd = make_two_bones();
    BoneInfo muzzle;
    muzzle.name = "muzzle";
    muzzle.parent_index = 1;
    muzzle.local_position = {10, 0, 0};
    bd.bones.push_back(muzzle);
    bd.index_names();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();
    auto& aim = add_gun(unit, 1, -1);
    aim.set_muzzle_bone(2);
    aim.set_firing_arc(-180.0f, 180.0f, 3600.0f, -90.0f, 90.0f, 3600.0f);

    aim.note_pose();
    aim.set_target({10.0f, 0.0f, 101.0f}, 0.1f);
    unit.tick_manipulators(0.1f, nullptr);
    CHECK_THAT(aim.heading(), WithinAbs(0.0, 1e-6));

    aim.set_target({20.0f, 0.0f, 11.0f}, 0.1f);
    unit.tick_manipulators(0.1f, nullptr);
    CHECK_THAT(aim.heading(), WithinAbs(0.78539816, 1e-6));
}

TEST_CASE("A turret of one bone resting on end pitches before it turns", "[pose][aim]") {
    for (const bool on_end : {false, true}) {
        INFO("on end " << on_end);
        BoneData bd = make_two_bones();
        bd.bones[1].local_rotation = quat_axis_angle('x', on_end ? -1.2f : 0.0f);
        Unit unit;
        unit.set_bone_data(&bd);
        unit.init_animated_bones();
        auto& aim = add_gun(unit, 1, 1);
        aim.set_firing_arc(-180.0f, 180.0f, 1.0f, -90.0f, 90.0f, 1.0f);
        aim.set_heading_pitch(0.5f, 0.25f);
        const Quaternion heading = quat_axis_angle('y', 0.5f);
        const Quaternion pitch = quat_axis_angle('x', -0.25f);
        const Quaternion rest = bd.bones[1].local_rotation;
        const auto turned = [&](const Quaternion& first, const Quaternion& second) {
            const Quaternion want = quat_multiply(quat_multiply(rest, first), second);
            const Quaternion got = unit.bone_world_rotation(1);
            return std::fabs(std::fabs(want.x * got.x + want.y * got.y + want.z * got.z +
                                       want.w * got.w) -
                             1.0f) < 1e-5f;
        };
        aim.set_target({0.0f, 0.0f, 100.0f}, 0.1f);
        unit.tick_manipulators(0.0f, nullptr);
        CHECK(turned(heading, pitch) != on_end);
        CHECK(turned(pitch, heading) == on_end);
    }
}

namespace {

struct TrackingGun {
    lua_State* L = lua_open();
    BoneData bd = make_two_bones();
    Unit unit;

    TrackingGun() {
        const char* code =
            "heard = ''"
            " return {OnStartTracking = function(_, l) heard = heard .. '+' .. l end,"
            " OnStopTracking = function(_, l) heard = heard .. '-' .. l end}";
        REQUIRE(luaL_loadbuffer(L, code, std::strlen(code), "gun") == 0);
        REQUIRE(lua_pcall(L, 0, 1, 0) == 0);
        unit.set_bone_data(&bd);
        unit.init_animated_bones();
        auto gun = std::make_unique<Weapon>();
        gun->weapon_index = 0;
        gun->script_class = true;
        gun->lua_table_ref = luaL_ref(L, LUA_REGISTRYINDEX);
        unit.add_weapon(std::move(gun));
    }
    ~TrackingGun() { lua_close(L); }
    TrackingGun(const TrackingGun&) = delete;
    TrackingGun& operator=(const TrackingGun&) = delete;

    AimManipulator& add_aim(const char* label, i32 yaw_bone, i32 pitch_bone) {
        auto& aim = add_gun(unit, yaw_bone, pitch_bone);
        aim.set_weapon(0, label);
        aim.set_firing_arc(-180.0f, 180.0f, 90.0f, -90.0f, 90.0f, 90.0f);
        return aim;
    }

    std::string tick(int ticks = 1) {
        for (int i = 0; i < ticks; ++i) {
            unit.tick_manipulators(0.1f, L);
        }
        lua_getglobal(L, "heard");
        std::string v = lua_tostring(L, -1);
        lua_pop(L, 1);
        lua_pushstring(L, "");
        lua_setglobal(L, "heard");
        return v;
    }
};

} // namespace

TEST_CASE("A weapon's script hears its turret start and stop turning", "[pose][aim]") {
    TrackingGun gun;
    auto& aim = gun.add_aim("Gun", 0, 1);
    aim.set_reset_pose_ticks(3);
    CHECK(gun.tick(2).empty());

    aim.set_target({0.0f, 50.0f, 100.0f}, 0.1f);
    CHECK(gun.tick(5).empty());
    aim.set_target({100.0f, 0.0f, 100.0f}, 0.1f);
    CHECK(gun.tick() == "+Gun");
    CHECK(gun.tick(4).empty());
    CHECK(gun.tick() == "-Gun");

    aim.set_target({1000.0f, 0.0f, 1001.0f}, 0.1f); // a step of 0.0005
    CHECK(gun.tick().empty());

    aim.clear_target();
    CHECK(gun.tick(3).empty());
    CHECK(gun.tick() == "+Gun");
    CHECK(gun.tick(4).empty());
    CHECK(gun.tick() == "-Gun");
}

TEST_CASE("A weapon's script hears its turrets in the order they turn", "[pose][aim]") {
    TrackingGun gun;
    auto& arm = gun.add_aim("Arm", 1, -1);
    arm.set_precedence(11);
    auto& torso = gun.add_aim("Torso", 0, -1);
    torso.set_precedence(10);
    for (AimManipulator* aim : {&arm, &torso}) {
        aim->set_target({100.0f, 0.0f, 0.0f}, 0.1f);
    }
    CHECK(gun.tick() == "+Torso+Arm");
}

TEST_CASE("A turret waits for the parallel batch only while its script has nothing to hear",
          "[pose][aim]") {
    for (const bool animated : {false, true}) {
        INFO("animated " << animated);
        TrackingGun gun;
        auto& aim = gun.add_aim("Gun", 0, 1);
        if (animated) {
            gun.unit.add_manipulator(std::make_unique<AnimManipulator>());
        }
        std::vector<Unit*> deferred;
        const auto waits = [&] {
            deferred.clear();
            Unit::set_deferred_manip_sink(&deferred);
            gun.unit.tick_manipulators(0.1f, gun.L);
            Unit::set_deferred_manip_sink(nullptr);
            for (Unit* unit : deferred) {
                unit->run_deferred_pure_manipulators(0.1f);
            }
            return !deferred.empty();
        };
        CHECK(waits());
        aim.set_target({100.0f, 0.0f, 100.0f}, 0.1f);
        CHECK_FALSE(waits());
        CHECK(gun.tick(0) == "+Gun");
        CHECK(waits() != animated);
        CHECK_THAT(aim.heading(), WithinAbs(0.31415927, 1e-6));
        for (int i = 0; i < 3; ++i) {
            CHECK(waits() != animated);
        }
        CHECK(gun.tick(0).empty());
        CHECK_FALSE(waits());
        CHECK(gun.tick(0) == "-Gun");
        CHECK(waits() != animated);
        CHECK(aim.on_target());
    }
}

namespace {

struct WaitingUnit {
    lua::LuaState lua;
    SimState sim{lua.raw(), nullptr};
    map::Terrain ground{map::Heightmap(64, 64, 1.0f / 128.0f, std::vector<u16>(65 * 65, 1000)),
                        0.0f, false};
    BoneData bd = make_two_bones();
    Unit unit;
    Weapon* weapon = nullptr;

    explicit WaitingUnit(bool on_land) {
        lua::register_moho_bindings(lua, sim);
        lua::register_sim_bindings(lua, sim);
        unit.set_bone_data(&bd);
        unit.set_motion_type(on_land ? "RULEUMT_Land" : "RULEUMT_Air");
        unit.set_layer(on_land ? "Land" : "Air");
        unit.set_velocity({200.0f, 0.0f, 0.0f});
        auto gun = std::make_unique<Weapon>();
        gun->weapon_index = 0;
        weapon = gun.get();
        unit.add_weapon(std::move(gun));
        auto& aim = add_gun(unit, 0, -1);
        aim.set_weapon(0, "Gun");
        aim.set_firing_arc(-180.0f, 180.0f, 90.0f, -90.0f, 90.0f, 90.0f);
        aim.set_target({10.0f, 0.0f, 0.0f}, 3.2f);
        set_lua_handle(lua.raw(), "u", unit);
        REQUIRE(lua.do_string("spin = CreateRotator(u, 1, 'y', nil, 50)"
                              " hatch = CreateRotator(u, 1, 'x', 5, 100)")
                    .ok());
    }

    std::string says(const char* expression) {
        REQUIRE(lua.do_string(std::string("said = tostring(") + expression + ")").ok());
        lua_getglobal(lua.raw(), "said");
        std::string said = lua_tostring(lua.raw(), -1);
        lua_pop(lua.raw(), 1);
        return said;
    }

    std::vector<u32> pose_bits() const {
        std::vector<u32> out;
        for (const i32 bone : {0, 1}) {
            for (const u32 b : bits(unit.bone_pose(bone).rotation)) {
                out.push_back(b);
            }
        }
        return out;
    }
};

} // namespace

TEST_CASE("A unit waiting for the parallel batch ticks its manipulators before anything else "
          "reads or changes what they do",
          "[pose][aim][pool]") {
    struct Touch {
        const char* name;
        std::function<std::string(WaitingUnit&)> run;
        bool on_land = false;
    };
    const Touch touches[] = {
        {"a script waits for a manipulator",
         [](WaitingUnit& w) { return w.says("pcall(WaitFor, hatch)"); }},
        {"a weapon asks its fire control",
         [](WaitingUnit& w) {
             return std::string(w.weapon->fire_control(w.unit)->on_target() ? "on" : "off");
         }},
        {"it is turned",
         [](WaitingUnit& w) {
             w.unit.set_orientation({0.0f, 1.0f, 0.0f, 0.0f});
             return std::string();
         }},
        {"it is placed at once",
         [](WaitingUnit& w) {
             w.unit.place_now();
             return std::string();
         }},
        {"it is warped to the ground",
         [](WaitingUnit& w) {
             w.unit.warp(&w.ground, {32.0f, 0.0f, 32.0f}, nullptr);
             return w.unit.layer();
         }},
        {"it is destroyed",
         [](WaitingUnit& w) {
             w.unit.mark_destroyed();
             return std::string();
         }},
        {"it is thrown up",
         [](WaitingUnit& w) {
             w.unit.throw_up({0.0f, 50.0f, 0.0f}, &w.ground, w.sim.random(), w.lua.raw());
             return w.unit.layer();
         },
         true},
    };
    for (const Touch& touch : touches) {
        INFO(touch.name);
        WaitingUnit in_place(touch.on_land);
        in_place.unit.tick_manipulators(0.1f, in_place.lua.raw());
        const std::string want = touch.run(in_place);

        WaitingUnit waiting(touch.on_land);
        std::vector<Unit*> deferred;
        Unit::set_deferred_manip_sink(&deferred);
        waiting.unit.tick_manipulators(0.1f, waiting.lua.raw());
        Unit::set_deferred_manip_sink(nullptr);
        CHECK(waiting.unit.manipulators_deferred());
        const std::string got = touch.run(waiting);
        for (Unit* unit : deferred) {
            unit->run_deferred_pure_manipulators(0.1f);
        }
        CHECK(got == want);
        CHECK(waiting.pose_bits() == in_place.pose_bits());
        CHECK(waiting.says("spin:GetCurrentAngle()") == in_place.says("spin:GetCurrentAngle()"));
    }
}

TEST_CASE("A turret with no direction to its target holds, and its script hears nothing",
          "[pose][aim]") {
    TrackingGun gun;
    auto& aim = gun.add_aim("Gun", 0, 1);
    aim.set_target({100.0f, 50.0f, 0.0f}, 3.2f);
    REQUIRE(gun.tick(2) == "+Gun");
    const f32 heading = aim.heading();
    const f32 pitch = aim.pitch();

    aim.set_weapon_target(3.2f);
    std::vector<Unit*> deferred;
    Unit::set_deferred_manip_sink(&deferred);
    gun.unit.tick_manipulators(0.1f, gun.L);
    Unit::set_deferred_manip_sink(nullptr);
    CHECK(deferred.size() == 1);
    for (Unit* unit : deferred) {
        unit->run_deferred_pure_manipulators(0.1f);
    }
    CHECK(gun.tick(3).empty());
    CHECK(aim.heading() == heading);
    CHECK(aim.pitch() == pitch);
    CHECK_FALSE(aim.on_target());
    CHECK_THAT(unit_bone_heading(gun.unit, 0), WithinAbs(heading, 1e-6));

    aim.set_target({100.0f, 50.0f, 0.0f}, 3.2f);
    CHECK(gun.tick().empty());
    CHECK(aim.heading() > heading);
}

TEST_CASE("A stunned, unfinished or dying unit's turret stays as it is", "[pose][aim]") {
    for (const std::string state : {"stunned", "unfinished", "dying"}) {
        INFO(state);
        TrackingGun gun;
        auto& aim = gun.add_aim("Gun", 0, 1);
        aim.set_reset_pose_ticks(3);
        const auto put = [&](bool in) {
            if (state == "stunned") {
                gun.unit.set_stunned(in ? 100.0 : 0.0);
            } else if (state == "unfinished") {
                gun.unit.set_is_being_built(in);
            } else if (in) {
                gun.unit.begin_dying();
            }
        };
        aim.set_target({100.0f, 100.0f, 100.0f}, 3.2f);
        REQUIRE(gun.tick(2) == "+Gun");
        const f32 heading = aim.heading();
        const f32 pitch = aim.pitch();
        put(true);
        CHECK(gun.tick(5).empty());
        CHECK(aim.heading() == heading);
        CHECK(aim.pitch() == pitch);
        CHECK(aim.on_target() == (state == "unfinished"));
        CHECK(std::fabs(unit_bone_heading(gun.unit, 0) - heading) < 1e-6f);

        aim.clear_target();
        CHECK(gun.tick(5).empty());
        CHECK(aim.heading() == heading);
        put(false);
        if (state != "dying") {
            CHECK(gun.tick(3).empty());
            CHECK(aim.heading() == heading);
            gun.tick();
            CHECK(aim.heading() < heading);
        }
    }
}

TEST_CASE("CreateAnimator(unit, true) binds the animation's rate to the unit's motion",
          "[pose][lua]") {
    lua::LuaState lua;
    SimState sim(lua.raw(), nullptr);
    lua::register_sim_bindings(lua, sim);
    auto owned = std::make_unique<Unit>();
    Unit& unit = *owned;
    sim.entity_registry().register_entity(std::move(owned));
    set_lua_handle(lua.raw(), "u", unit);

    REQUIRE(
        lua.do_string("CreateAnimator(u, true) CreateAnimator(u) CreateAnimator(u, false)").ok());
    REQUIRE(unit.manipulators().size() == 3);
    CHECK(static_cast<const AnimManipulator&>(*unit.manipulators()[0]).motion_scaled());
    CHECK_FALSE(static_cast<const AnimManipulator&>(*unit.manipulators()[1]).motion_scaled());
    CHECK_FALSE(static_cast<const AnimManipulator&>(*unit.manipulators()[2]).motion_scaled());
}

TEST_CASE("A thrust controller turns its engine toward the unit's thrust", "[pose][lua]") {
    // retail UEA0107_Script.lua's engines
    lua::LuaState lua;
    SimState sim(lua.raw(), nullptr);
    lua::register_sim_bindings(lua, sim);
    lua::register_moho_bindings(lua, sim);
    BoneData bd = make_two_bones();
    auto owned = std::make_unique<Unit>();
    owned->set_bone_data(&bd);
    owned->init_animated_bones();
    Unit& unit = *owned;
    sim.entity_registry().register_entity(std::move(owned));
    lua_State* L = lua.raw();
    set_lua_handle(L, "u", unit);
    REQUIRE(lua.do_string("c = CreateThrustController(u, 'thruster', 'child') "
                          "c:SetThrustingParam(-0.25, 0.25, -0.75, 0.75, -0.0, 0.0, 1.0, 0.25)")
                .ok());
    const auto forward = [&] { return quat_rotate(unit.bone_pose(1).rotation, {0, 0, 1}); };

    unit.tick_manipulators(0.1f, L);
    CHECK_THAT(forward().y, WithinAbs(1.0, 1e-5));

    unit.set_velocity({1, 0, 0});
    unit.tick_manipulators(0.1f, L);
    CHECK(forward().x > 0.1f);
    CHECK(forward().x < 0.3f);

    unit.set_velocity({2, 0, 0});
    unit.tick_manipulators(0.1f, L);
    CHECK_THAT(forward().x, WithinAbs(0.25 / std::sqrt(0.625), 1e-5));
    CHECK_THAT(forward().y, WithinAbs(0.75 / std::sqrt(0.625), 1e-5));
    CHECK_THAT(forward().z, WithinAbs(0.0, 1e-5));
}

TEST_CASE("A slaved bone turns as its master has from its bind pose, a tick behind", "[pose]") {
    BoneData bd = make_master_and_slave();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();
    auto& rotator = static_cast<RotateManipulator&>(
        *unit.add_manipulator(std::make_unique<RotateManipulator>()));
    rotator.set_bone_index(1);
    rotator.set_axis({0, 1, 0});
    rotator.set_current_angle(90.0f);
    rotator.set_precedence(10);
    auto& slaver = static_cast<SlaverManipulator&>(
        *unit.add_manipulator(std::make_unique<SlaverManipulator>()));
    slaver.set_slave_bone(2);
    slaver.set_master_bone(1);
    slaver.set_precedence(9);
    const auto forward = [&] { return quat_rotate(unit.bone_pose(2).rotation, {0, 0, 1}); };

    unit.tick_manipulators(0.1f, nullptr);
    CHECK_THAT(forward().z, WithinAbs(1.0, 1e-5));

    unit.tick_manipulators(0.1f, nullptr);
    CHECK_THAT(forward().x, WithinAbs(1.0, 1e-5));
    CHECK_THAT(forward().y, WithinAbs(0.0, 1e-5));
    CHECK(slaver.is_at_goal());
}

TEST_CASE("SetMaxRate turns a slaved bone at most so many degrees a second", "[pose][lua]") {
    lua::LuaState lua;
    SimState sim(lua.raw(), nullptr);
    lua::register_sim_bindings(lua, sim);
    lua::register_moho_bindings(lua, sim);
    BoneData bd = make_master_and_slave();
    auto owned = std::make_unique<Unit>();
    owned->set_bone_data(&bd);
    owned->init_animated_bones();
    Unit& unit = *owned;
    sim.entity_registry().register_entity(std::move(owned));
    lua_State* L = lua.raw();
    set_lua_handle(L, "u", unit);
    auto& rotator = static_cast<RotateManipulator&>(
        *unit.add_manipulator(std::make_unique<RotateManipulator>()));
    rotator.set_bone_index(1);
    rotator.set_axis({0, 1, 0});
    rotator.set_current_angle(90.0f);
    REQUIRE(lua.do_string("s = CreateSlaver(u, 'slave', 'master') "
                          "assert(s:SetMaxRate(200) == s)")
                .ok());
    const auto& slaver = static_cast<const SlaverManipulator&>(*unit.manipulators()[1]);
    const auto forward = [&] { return quat_rotate(unit.bone_pose(2).rotation, {0, 0, 1}); };

    unit.tick_manipulators(0.1f, L);
    unit.tick_manipulators(0.1f, L);
    CHECK_THAT(forward().x, WithinAbs(std::sin(0.3490659), 1e-5));
    CHECK_FALSE(slaver.is_at_goal());

    for (int t = 0; t < 3; ++t) {
        unit.tick_manipulators(0.1f, L);
    }
    CHECK_THAT(forward().x, WithinAbs(std::sin(1.3962634), 1e-5));
    CHECK_FALSE(slaver.is_at_goal());

    unit.tick_manipulators(0.1f, L);
    CHECK_THAT(forward().x, WithinAbs(1.0, 1e-5));
    CHECK(slaver.is_at_goal());
}

TEST_CASE("An animation plays on top of the manipulators before it", "[pose]") {
    BoneData bd = make_two_bones();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();
    SCAData sca = root_slide();
    sca.num_bones = 2;
    sca.bone_names.push_back("child");
    sca.parent_indices.push_back(0);
    for (auto& frame : sca.frames) {
        frame.bones.push_back({{0, 0, 1}, Quaternion{}});
    }
    AnimCache cache(nullptr);
    cache.inject("/both.sca", sca);

    auto& rotator = static_cast<RotateManipulator&>(
        *unit.add_manipulator(std::make_unique<RotateManipulator>()));
    rotator.set_bone_index(1);
    rotator.set_axis({0, 1, 0});
    rotator.set_current_angle(90.0f);
    auto& anim =
        static_cast<AnimManipulator&>(*unit.add_manipulator(std::make_unique<AnimManipulator>()));
    anim.play_anim("/both.sca", false, &cache);
    anim.set_rate(1.0f);
    unit.tick_manipulators(1.0f, nullptr);

    const BonePose child = unit.bone_pose(1);
    CHECK_THAT(child.position.x, WithinAbs(1.0, 1e-5));
    const Vector3 forward = quat_rotate(child.rotation, {0, 0, 1});
    CHECK_THAT(forward.x, WithinAbs(1.0, 1e-5));
}

TEST_CASE("A build animation lays its stored key on its bone's rest, as Moho's", "[pose]") {
    // URB0101's root: its rest rotation and its AnimationBuild key, both a hair off unit length.
    const Quaternion stored{std::bit_cast<f32>(0x33b504f3u), 0.0f, 0.0f,
                            std::bit_cast<f32>(0x3f7fffffu)};
    // Retail's URL0105 is born facing so on URB0101's attach bone, turned either way.
    const std::array<std::pair<f32, std::array<u32, 4>>, 2> spins{{
        {90.0f, {0x347504f4u, 0x3f3504f4u, 0x347504f4u, 0x3f3504f4u}},
        {-90.0f, {0x347504f4u, 0xbf3504f4u, 0xb47504f4u, 0x3f3504f4u}},
    }};
    for (const auto& [spin, born] : spins) {
        BoneData bd = make_two_bones();
        bd.bones[0].local_rotation = stored;
        bd.bones[1].local_rotation = {std::bit_cast<f32>(0x34800000u), 0.0f, 0.0f, 1.0f};
        Unit unit;
        unit.set_bone_data(&bd);
        unit.init_animated_bones();
        SCAData sca = root_slide();
        for (auto& frame : sca.frames) {
            frame.bones[0] = {{0, 0, 0}, stored};
        }
        AnimCache cache(nullptr);
        cache.inject("/build.sca", sca);
        auto& rotator = static_cast<RotateManipulator&>(
            *unit.add_manipulator(std::make_unique<RotateManipulator>()));
        rotator.set_bone_index(1);
        rotator.set_axis({0, 1, 0});
        rotator.set_current_angle(spin);
        auto& anim = static_cast<AnimManipulator&>(
            *unit.add_manipulator(std::make_unique<AnimManipulator>()));
        anim.play_anim("/build.sca", true, &cache);
        unit.tick_manipulators(0.1f, nullptr);

        CHECK(bits(quat_normalized_moho(unit.bone_world_transform(1).rotation)) == born);
    }
}

TEST_CASE("An animator takes a key as stored within a thousandth of its frame, and blends "
          "between them otherwise",
          "[pose]") {
    const Quaternion first{0.0f, 0.6f, 0.0f, 0.6f};
    const Quaternion second{0.0f, 0.0f, 0.0f, 0.9f};
    SCAData sca = root_slide();
    sca.frames[0].bones[0].rotation = first;
    sca.frames[1].bones[0].rotation = second;
    AnimCache cache(nullptr);
    cache.inject("/turn.sca", sca);
    BoneData bd = make_two_bones();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();
    auto& anim =
        static_cast<AnimManipulator&>(*unit.add_manipulator(std::make_unique<AnimManipulator>()));
    anim.play_anim("/turn.sca", false, &cache);
    anim.set_rate(0.0f);
    const auto at = [&](f32 time) {
        anim.set_animation_time(time);
        unit.tick_manipulators(0.1f, nullptr);
        return unit.bone_pose(0).rotation;
    };

    CHECK(bits(at(0.0005f)) == bits(first));
    CHECK(bits(at(0.9995f)) == bits(second));
    const Quaternion halfway = at(0.5f);
    const f32 length = std::sqrt(0.3f * 0.3f + 0.75f * 0.75f);
    CHECK_THAT(halfway.y, WithinAbs(0.3f / length, 1e-6));
    CHECK_THAT(halfway.w, WithinAbs(0.75f / length, 1e-6));
}

TEST_CASE("An animation's key is its bone's transform under the skeleton's parent, whatever "
          "parent the animation names",
          "[pose]") {
    BoneData bd = make_two_bones();
    Unit unit;
    unit.set_bone_data(&bd);
    unit.init_animated_bones();
    SCAData sca = root_slide();
    sca.num_bones = 2;
    sca.bone_names.push_back("child");
    sca.parent_indices.push_back(-1);
    for (auto& frame : sca.frames) {
        frame.bones.push_back({{0, 0, 1}, Quaternion{}});
    }
    AnimCache cache(nullptr);
    cache.inject("/loose.sca", sca);
    auto& anim =
        static_cast<AnimManipulator&>(*unit.add_manipulator(std::make_unique<AnimManipulator>()));
    anim.play_anim("/loose.sca", false, &cache);
    unit.tick_manipulators(1.0f, nullptr);

    const BonePose child = unit.bone_pose(1);
    CHECK_THAT(child.position.x, WithinAbs(1.0, 1e-6));
    CHECK_THAT(child.position.z, WithinAbs(1.0, 1e-6));
}

TEST_CASE("SetOverwriteMode sets an animator's keys as they are, over its bones' rest and the "
          "manipulators before it",
          "[pose][lua]") {
    lua::LuaState lua;
    SimState sim(lua.raw(), nullptr);
    lua::register_sim_bindings(lua, sim);
    lua::register_moho_bindings(lua, sim);
    sim.set_anim_cache(std::make_unique<AnimCache>(nullptr));
    const Quaternion key = quat_axis_angle('x', 0.5f);
    SCAData sca = root_slide();
    sca.num_bones = 2;
    sca.bone_names.push_back("child");
    sca.parent_indices.push_back(0);
    for (auto& frame : sca.frames) {
        frame.bones[0].position = {0, 0, 0};
        frame.bones.push_back({{0, 2, 0}, key});
    }
    sim.anim_cache()->inject("/pose.sca", sca);
    BoneData bd = make_two_bones();
    const Quaternion rest = quat_axis_angle('z', 1.0f);
    bd.bones[1].local_rotation = rest;
    auto owned = std::make_unique<Unit>();
    owned->set_bone_data(&bd);
    owned->init_animated_bones();
    Unit& unit = *owned;
    sim.entity_registry().register_entity(std::move(owned));
    lua_State* L = lua.raw();
    set_lua_handle(L, "u", unit);
    auto& rotator = static_cast<RotateManipulator&>(
        *unit.add_manipulator(std::make_unique<RotateManipulator>()));
    rotator.set_bone_index(1);
    rotator.set_axis({0, 1, 0});
    rotator.set_current_angle(30.0f);

    REQUIRE(lua.do_string("a = CreateAnimator(u) a:PlayAnim('/pose.sca') a:SetOverwriteMode(true)")
                .ok());
    unit.tick_manipulators(0.1f, L);
    BonePose child = unit.bone_pose(1);
    CHECK(bits(child.rotation) == bits(key));
    CHECK(child.position.y == 2.0f);

    REQUIRE(lua.do_string("a:SetOverwriteMode(false)").ok());
    unit.tick_manipulators(0.1f, L);
    child = unit.bone_pose(1);
    const Quaternion layered =
        quat_multiply(quat_multiply(quat_multiply(rest, quat_axis_angle('y', 30.0f * 0.017453292f)),
                                    quat_conjugate(rest)),
                      key);
    CHECK_THAT(child.rotation.x, WithinAbs(layered.x, 1e-6));
    CHECK_THAT(child.rotation.y, WithinAbs(layered.y, 1e-6));
    CHECK_THAT(child.rotation.z, WithinAbs(layered.z, 1e-6));
    CHECK_THAT(child.rotation.w, WithinAbs(layered.w, 1e-6));
}

TEST_CASE("SetDisableOnSignal leaves an animator's bones alone once it is done", "[pose][lua]") {
    for (const bool disable : {false, true}) {
        lua::LuaState lua;
        SimState sim(lua.raw(), nullptr);
        lua::register_sim_bindings(lua, sim);
        lua::register_moho_bindings(lua, sim);
        sim.set_anim_cache(std::make_unique<AnimCache>(nullptr));
        sim.anim_cache()->inject("/slide.sca", root_slide());
        BoneData bd = make_two_bones();
        auto owned = std::make_unique<Unit>();
        owned->set_bone_data(&bd);
        owned->init_animated_bones();
        Unit& unit = *owned;
        sim.entity_registry().register_entity(std::move(owned));
        lua_State* L = lua.raw();
        set_lua_handle(L, "u", unit);
        REQUIRE(lua.do_string(disable ? "a = CreateAnimator(u) a:PlayAnim('/slide.sca') "
                                        "a:SetDisableOnSignal(true)"
                                      : "a = CreateAnimator(u) a:PlayAnim('/slide.sca')")
                    .ok());

        for (int i = 0; i < 9; ++i) {
            unit.tick_manipulators(0.1f, L);
        }
        CHECK_THAT(unit.bone_pose(0).position.x, WithinAbs(0.9, 1e-5));
        unit.tick_manipulators(0.1f, L);
        CHECK_THAT(unit.bone_pose(0).position.x, WithinAbs(disable ? 0.0 : 1.0, 1e-5));
    }
}

TEST_CASE("An animator scales a key's offset to its unit before laying it on the bone, as "
          "Moho's pose holds its bones",
          "[pose]") {
    const std::array<std::pair<f32, u32>, 2> scales{{{1.0f, 0x3fb9999au}, {0.16f, 0x3e6d9168u}}};
    for (const auto& [scale, z] : scales) {
        BoneData bd = make_two_bones();
        bd.model_scale = scale;
        Unit unit;
        unit.set_bone_data(&bd);
        unit.init_animated_bones();
        SCAData sca;
        sca.num_frames = 2;
        sca.num_bones = 1;
        sca.duration = 1.0f;
        sca.bone_names.push_back("child");
        sca.parent_indices.push_back(-1);
        sca.frames.push_back({0.0f, {{{0.0f, 0.0f, 1.45f}, Quaternion{}}}});
        sca.frames.push_back({1.0f, {{{0.0f, 0.0f, 1.45f}, Quaternion{}}}});
        AnimCache cache(nullptr);
        cache.inject("/reach.sca", sca);
        auto& anim = static_cast<AnimManipulator&>(
            *unit.add_manipulator(std::make_unique<AnimManipulator>()));
        anim.play_anim("/reach.sca", false, &cache);
        unit.tick_manipulators(0.1f, nullptr);

        CHECK(std::bit_cast<u32>(unit.bone_world_position(1).z) == z);
        CHECK_THAT(unit.animated_bone_matrices()[1][14], WithinAbs(0.45, 1e-5));
    }
}

TEST_CASE("A slider moves its bone in model units, or in world units when SetWorldUnits comes "
          "before its goal",
          "[pose][lua]") {
    for (const f32 scale : {1.0f, 0.25f}) {
        const auto slid = [scale](const std::string& script) {
            lua::LuaState lua;
            SimState sim(lua.raw(), nullptr);
            lua::register_sim_bindings(lua, sim);
            lua::register_moho_bindings(lua, sim);
            BoneData bd = make_two_bones();
            bd.model_scale = scale;
            auto owned = std::make_unique<Unit>();
            owned->set_bone_data(&bd);
            owned->init_animated_bones();
            Unit& unit = *owned;
            sim.entity_registry().register_entity(std::move(owned));
            set_lua_handle(lua.raw(), "u", unit);
            REQUIRE(lua.do_string(script).ok());
            unit.tick_manipulators(0.1f, lua.raw());
            const Vector3 at = unit.bone_world_position(1);
            CHECK_THAT(at.z, WithinAbs(scale, 1e-6));
            return at.y;
        };
        for (const bool world : {false, true}) {
            const std::string flag = world ? "true" : "false";
            const f32 y = world ? 2.0f : 2.0f * scale;
            CHECK_THAT(slid("s = CreateSlider(u, 'child') s:SetWorldUnits(" + flag +
                            ") s:SetGoal(0, 2, 0) s:SetSpeed(-1)"),
                       WithinAbs(y, 1e-6));
            CHECK_THAT(slid("s = CreateSlider(u, 'child', 0, 2, 0, -1, " + flag + ")"),
                       WithinAbs(y, 1e-6));
        }
        CHECK_THAT(slid("s = CreateSlider(u, 'child') s:SetGoal(0, 2, 0) s:SetSpeed(-1) "
                        "s:SetWorldUnits(true)"),
                   WithinAbs(2.0f * scale, 1e-6));
    }
}

namespace {

std::vector<Vector3> child_after_each_tick(const std::string& script, int ticks) {
    lua::LuaState lua;
    SimState sim(lua.raw(), nullptr);
    lua::register_sim_bindings(lua, sim);
    lua::register_moho_bindings(lua, sim);
    BoneData bd = make_two_bones();
    auto owned = std::make_unique<Unit>();
    owned->set_bone_data(&bd);
    owned->init_animated_bones();
    Unit& unit = *owned;
    sim.entity_registry().register_entity(std::move(owned));
    set_lua_handle(lua.raw(), "u", unit);
    const auto ran = lua.do_string(script);
    INFO((ran.ok() ? std::string() : ran.error().message));
    REQUIRE(ran.ok());
    std::vector<Vector3> at;
    for (int t = 0; t < ticks; ++t) {
        unit.tick_manipulators(0.1f, lua.raw());
        at.push_back(unit.bone_world_position(1));
    }
    return at;
}

} // namespace

TEST_CASE("A rotator turns about the signed axis its script names", "[pose][lua]") {
    const auto minus_x = child_after_each_tick("CreateRotator(u, 'root', '-x', 90)", 1);
    CHECK_THAT(minus_x[0].x, WithinAbs(0.0, 1e-5));
    CHECK_THAT(minus_x[0].y, WithinAbs(1.0, 1e-5));
    CHECK_THAT(minus_x[0].z, WithinAbs(0.0, 1e-5));

    const auto plus_z = child_after_each_tick("CreateRotator(u, 'root', '+Z', 90)", 1);
    CHECK_THAT(plus_z[0].x, WithinAbs(0.0, 1e-5));
    CHECK_THAT(plus_z[0].z, WithinAbs(1.0, 1e-5));

    const std::string bad_axis = "local made, err = pcall(CreateRotator, u, 'root', 'xy') "
                                 "assert(not made and string.find(err, 'Invalid axis'), err)";
    child_after_each_tick(bad_axis, 0);
}

TEST_CASE("A rotator made with a goal and no speed turns there in one step; a slider speeds up "
          "and slows down as its script sets",
          "[pose][lua]") {
    const auto turned = child_after_each_tick("CreateRotator(u, 'root', 'y', 90)", 1);
    CHECK_THAT(turned[0].x, WithinAbs(1.0, 1e-5));
    CHECK_THAT(turned[0].z, WithinAbs(0.0, 1e-5));

    const auto sped =
        child_after_each_tick("CreateSlider(u, 'root', 0, 3, 0, 10, true):SetAcceleration(10)", 7);
    const auto slowed = child_after_each_tick(
        "CreateSlider(u, 'root', 0, 3, 0, 10, true):SetAcceleration(10):SetDeceleration(10)", 7);
    const double accelerated[] = {0.1, 0.3, 0.6, 1.0, 1.5, 2.1, 2.8};
    for (int t = 0; t < 7; ++t) {
        CHECK_THAT(sped[t].y, WithinAbs(accelerated[t], 1e-4));
    }
    for (int t = 0; t < 6; ++t) {
        CHECK_THAT(slowed[t].y, WithinAbs(accelerated[t], 1e-4));
    }
    CHECK_THAT(slowed[6].y, WithinAbs(2.6, 1e-4));
}

TEST_CASE("A storage manipulator moves its bone in world units, whatever its unit's scale",
          "[pose]") {
    for (const f32 scale : {1.0f, 0.25f}) {
        lua::LuaState lua;
        SimState sim(lua.raw(), nullptr);
        sim.add_army("ARMY_1", "ARMY_1");
        sim.get_army(0)->economy().mass.max_storage = 1000;
        BoneData bd = make_two_bones();
        bd.model_scale = scale;
        Unit unit;
        unit.set_army(0);
        unit.set_bone_data(&bd);
        unit.init_animated_bones();
        auto& storage = static_cast<StorageManipulator&>(*unit.add_manipulator(
            std::make_unique<StorageManipulator>(&sim, true, Vector3{0, 0, -0.3f}, Vector3{})));
        storage.set_bone_index(1);
        unit.tick_manipulators(0.1f, nullptr);

        CHECK_THAT(unit.bone_world_position(1).z, WithinAbs(scale - 0.3f, 1e-6));
    }
}

TEST_CASE("quat_axis_angle zero fast path is bit-exact for +0.0f and -0.0f", "[pose]") {
    for (const char axis : {'x', 'y', 'z'}) {
        for (const f32 angle : {0.0f, -0.0f}) {
            const Quaternion q = quat_axis_angle(axis, angle);
            const f32 s = osc::dmath::sin(angle * 0.5f);
            const f32 c = osc::dmath::cos(angle * 0.5f);
            const Quaternion ref = axis == 'x'   ? Quaternion{s, 0, 0, c}
                                   : axis == 'z' ? Quaternion{0, 0, s, c}
                                                 : Quaternion{0, s, 0, c};
            CHECK(std::bit_cast<u32>(q.x) == std::bit_cast<u32>(ref.x));
            CHECK(std::bit_cast<u32>(q.y) == std::bit_cast<u32>(ref.y));
            CHECK(std::bit_cast<u32>(q.z) == std::bit_cast<u32>(ref.z));
            CHECK(std::bit_cast<u32>(q.w) == std::bit_cast<u32>(ref.w));
        }
    }
}

TEST_CASE("A rotator's quaternion is its signed axis times the half-angle sine", "[pose]") {
    struct Case {
        Vector3 axis;
        f32 radians;
        std::array<u32, 4> bits;
    };
    const Case cases[] = {
        {{1, 0, 0}, -0.5235988f, {0xbe8483ee, 0x80000000, 0x80000000, 0x3f7746ea}},
        {{0, 1, 0}, 2.0943952f, {0x00000000, 0x3f5db3d8, 0x00000000, 0x3effffff}},
        {{0, 0, 1}, -1.7453293f, {0x80000000, 0x80000000, 0xbf441b7d, 0x3f248dbb}},
        {{0, 1, 0}, 3.1415925f, {0x00000000, 0x3f800000, 0x00000000, 0x33a22169}},
        {{0, 1, 0}, -3.1415925f, {0x80000000, 0xbf800000, 0x80000000, 0x33a22169}},
        {{-1, 0, 0}, 0.7f, {0xbeaf904d, 0x00000000, 0x00000000, 0x3f707abb}},
        {{0, -1, 0}, -0.7f, {0x80000000, 0x3eaf904d, 0x80000000, 0x3f707abb}},
        {{1, 0, 0}, -0.0f, {0x80000000, 0x80000000, 0x80000000, 0x3f800000}},
        {{0, 0, 1}, 0.0f, {0x00000000, 0x00000000, 0x00000000, 0x3f800000}},
    };
    for (const Case& c : cases) {
        const Quaternion q = quat_euler_roll(c.axis, c.radians);
        INFO(c.axis.x << ' ' << c.axis.y << ' ' << c.axis.z << ' ' << c.radians);
        CHECK(std::bit_cast<u32>(q.x) == c.bits[0]);
        CHECK(std::bit_cast<u32>(q.y) == c.bits[1]);
        CHECK(std::bit_cast<u32>(q.z) == c.bits[2]);
        CHECK(std::bit_cast<u32>(q.w) == c.bits[3]);
    }
}

TEST_CASE("Manipulator::Kind and Unit capability flags stay synchronized across lifecycle and "
          "StateIO",
          "[pose][save]") {
    lua::LuaState lua;
    SimState sim(lua.raw(), nullptr);
    BoneData bd = make_master_and_slave();

    auto owned = std::make_unique<Unit>();
    Unit& u = *owned;
    u.set_bone_data(&bd);
    const EntityId id = sim.entity_registry().register_entity(std::move(owned));

    CHECK_FALSE(u.has_builder_arm());
    CHECK_FALSE(u.has_collision_detector());
    CHECK_FALSE(u.has_aim_manipulator());

    auto* rot = u.add_manipulator(std::make_unique<RotateManipulator>());
    auto* anim = u.add_manipulator(std::make_unique<AnimManipulator>());
    auto* slide = u.add_manipulator(std::make_unique<SlideManipulator>());
    auto* aim = static_cast<AimManipulator*>(u.add_manipulator(std::make_unique<AimManipulator>()));
    auto* slaver = u.add_manipulator(std::make_unique<SlaverManipulator>());
    auto* col = u.add_manipulator(std::make_unique<CollisionDetectorManipulator>());
    auto* foot = u.add_manipulator(std::make_unique<FootPlantManipulator>());
    auto* storage = u.add_manipulator(
        std::make_unique<StorageManipulator>(&sim, true, Vector3{0, 0, 0}, Vector3{0, 1, 0}));
    auto* thrust = u.add_manipulator(std::make_unique<ThrustManipulator>());
    auto* bone_ent = u.add_manipulator(std::make_unique<BoneEntityManipulator>(&sim, id, 0));

    CHECK(rot->kind() == Manipulator::Kind::Rotate);
    CHECK(anim->kind() == Manipulator::Kind::Anim);
    CHECK(slide->kind() == Manipulator::Kind::Slide);
    CHECK(aim->kind() == Manipulator::Kind::Aim);
    CHECK(slaver->kind() == Manipulator::Kind::Slaver);
    CHECK(col->kind() == Manipulator::Kind::CollisionDetector);
    CHECK(foot->kind() == Manipulator::Kind::FootPlant);
    CHECK(storage->kind() == Manipulator::Kind::Storage);
    CHECK(thrust->kind() == Manipulator::Kind::Thrust);
    CHECK(bone_ent->kind() == Manipulator::Kind::BoneEntity);

    CHECK(u.has_aim_manipulator());
    CHECK(u.has_collision_detector());
    CHECK_FALSE(u.has_builder_arm());

    // Setting builder_arm after add_manipulator updates the cached capability flag.
    aim->set_builder_arm(true);
    CHECK(u.has_builder_arm());

    // StateIO round-trip restores Kind and all transient capability flags.
    const auto bytes = save_sim_state(sim);
    lua::LuaState lua2;
    SimState loaded(lua2.raw(), nullptr);
    REQUIRE(load_sim_state(loaded, bytes).empty());
    auto* u2 = static_cast<Unit*>(loaded.entity_registry().find(id));
    REQUIRE(u2 != nullptr);
    REQUIRE(u2->manipulators().size() == 10);
    CHECK(u2->manipulators()[0]->kind() == Manipulator::Kind::Rotate);
    CHECK(u2->manipulators()[3]->kind() == Manipulator::Kind::Aim);
    CHECK(u2->manipulators()[5]->kind() == Manipulator::Kind::CollisionDetector);
    CHECK(u2->has_aim_manipulator());
    CHECK(u2->has_builder_arm());
    CHECK(u2->has_collision_detector());

    // Removing / destroying manipulators clears flags cleanly.
    col->mark_destroyed();
    aim->mark_destroyed();
    u.tick_manipulators(0.1f, nullptr);
    CHECK_FALSE(u.has_collision_detector());
    CHECK_FALSE(u.has_builder_arm());
    CHECK_FALSE(u.has_aim_manipulator());
}

TEST_CASE("A snapshot keeps what a weapon and its turret aim by", "[pose][aim][save]") {
    lua::LuaState lua;
    SimState sim(lua.raw(), nullptr);
    BoneData bd = make_two_bones();
    auto owned = std::make_unique<Unit>();
    Unit& u = *owned;
    u.set_bone_data(&bd);
    u.init_animated_bones();
    u.add_weapon(std::make_unique<Weapon>());
    const EntityId id = sim.entity_registry().register_entity(std::move(owned));
    Weapon& gun = *u.get_weapon(0);
    gun.set_target_ground({30.0f, 0.0f, 40.0f});
    auto& aim = add_gun(u, 0, 1);
    aim.set_weapon(0, "Gun");
    aim.set_firing_arc(-180.0f, 180.0f, 90.0f, -90.0f, 90.0f, 90.0f);
    aim.set_weapon_target(0.1f);
    aim.note_pose();
    u.tick_manipulators(0.1f, nullptr);
    aim.note_pose();
    REQUIRE(has_direction(gun.aiming_at));
    REQUIRE(aim.aim_forward().x > 0.1f);

    const auto bytes = save_sim_state(sim);
    lua::LuaState lua2;
    SimState loaded(lua2.raw(), nullptr);
    REQUIRE(load_sim_state(loaded, bytes).empty());
    auto* u2 = static_cast<Unit*>(loaded.entity_registry().find(id));
    REQUIRE(u2 != nullptr);
    REQUIRE(u2->manipulators().size() == 1);
    const auto& aim2 = static_cast<const AimManipulator&>(*u2->manipulators()[0]);
    CHECK(aim2.takes_direction());
    CHECK(aim2.aim_from().x == aim.aim_from().x);
    CHECK(aim2.aim_forward().x == aim.aim_forward().x);
    CHECK(aim2.aim_forward().z == aim.aim_forward().z);
    CHECK(u2->get_weapon(0)->aiming_at.x == gun.aiming_at.x);
}

TEST_CASE("A pose changed after its unit's step waits for the unit's next one, a load between",
          "[pose][save]") {
    lua::LuaState lua;
    SimState sim(lua.raw(), nullptr);
    sim.set_bone_cache(std::make_unique<BoneCache>(nullptr, nullptr));
    auto owned = std::make_unique<Unit>();
    Unit& u = *owned;
    u.set_bone_data(sim.bone_cache()->get(u.blueprint_id(), lua.raw()));
    const EntityId id = sim.entity_registry().register_entity(std::move(owned));
    auto& slide =
        static_cast<SlideManipulator&>(*u.add_manipulator(std::make_unique<SlideManipulator>()));
    slide.set_bone_index(0);
    slide.set_goal(0.0f, 0.0f, 3.0f);
    sim.tick();
    REQUIRE(u.bone_world_position(0).z == 3.0f);
    slide.set_enabled(false);
    REQUIRE(u.bone_world_position(0).z == 3.0f);

    std::vector<u8> snapshot;
    lua_settop(lua.raw(), 0);
    const std::string unsaved = save_snapshot(sim, snapshot);
    INFO(unsaved);
    REQUIRE(unsaved.empty());
    lua::LuaState lua2;
    lua_settop(lua2.raw(), 0);
    SimState restored(lua2.raw(), nullptr);
    restored.set_bone_cache(std::make_unique<BoneCache>(nullptr, nullptr));
    const std::string err = load_snapshot(restored, snapshot);
    INFO(err);
    REQUIRE(err.empty());
    const auto* u2 = static_cast<const Unit*>(restored.entity_registry().find(id));
    REQUIRE(u2);
    CHECK(u2->bone_world_position(0).z == 3.0f);

    sim.tick();
    restored.tick();
    CHECK(u.bone_world_position(0).z == 0.0f);
    CHECK(u2->bone_world_position(0).z == 0.0f);
}

TEST_CASE("Dirty-tracked pose_ updates on precedence, enable, aim, and slaver transitions",
          "[pose]") {
    BoneData bd = make_master_and_slave();
    Unit unit;
    unit.set_bone_data(&bd);

    auto& rot = static_cast<RotateManipulator&>(
        *unit.add_manipulator(std::make_unique<RotateManipulator>()));
    rot.set_bone_index(1);
    rot.set_axis({0, 1, 0});
    rot.set_goal(90.0f);
    rot.set_speed(900.0f);
    rot.set_precedence(10);

    auto& slaver = static_cast<SlaverManipulator&>(
        *unit.add_manipulator(std::make_unique<SlaverManipulator>()));
    slaver.set_slave_bone(2);
    slaver.set_master_bone(1);
    slaver.set_max_rate(450.0f); // 45 deg/tick -> takes 2 ticks after master settles
    slaver.set_precedence(5);

    // Tick 1: rotator reaches 90 deg; slaver catches master in after_pose.
    unit.tick_manipulators(0.1f, nullptr);
    CHECK(unit.has_animated_pose());
    const Vector3 fwd1 = quat_rotate(unit.bone_pose(2).rotation, {0, 0, 1});
    CHECK_THAT(fwd1.z, WithinAbs(1.0, 1e-5));

    // Tick 2: rotator is stationary (no change), but slaver steps 45 deg -> pose MUST update.
    unit.tick_manipulators(0.1f, nullptr);
    const Vector3 fwd2 = quat_rotate(unit.bone_pose(2).rotation, {0, 0, 1});
    CHECK_THAT(fwd2.x, WithinAbs(std::sin(3.14159265 / 4.0), 1e-4));

    // Tick 3..4: slaver finishes reaching 90 deg -> pose MUST update until at_goal.
    unit.tick_manipulators(0.1f, nullptr);
    const Vector3 fwd3 = quat_rotate(unit.bone_pose(2).rotation, {0, 0, 1});
    CHECK_THAT(fwd3.x, WithinAbs(1.0, 1e-4));
    if (!slaver.is_at_goal()) {
        unit.tick_manipulators(0.1f, nullptr);
    }
    REQUIRE(slaver.is_at_goal());

    // Steady-state ticks with no change keep exact pose and bone_world_position.
    const Vector3 pos_steady = unit.bone_world_position(2);
    std::vector<std::array<f32, 16>> skin_before;
    REQUIRE(unit.compute_skinning_matrices(skin_before) == 3);
    for (int i = 0; i < 5; ++i) {
        unit.tick_manipulators(0.1f, nullptr);
    }
    const Vector3 pos_after = unit.bone_world_position(2);
    CHECK(pos_after.x == pos_steady.x);
    CHECK(pos_after.y == pos_steady.y);
    CHECK(pos_after.z == pos_steady.z);
    std::vector<std::array<f32, 16>> skin_after;
    REQUIRE(unit.compute_skinning_matrices(skin_after) == 3);
    for (size_t b = 0; b < skin_before.size(); ++b) {
        for (size_t k = 0; k < 16; ++k) {
            CHECK(std::bit_cast<u32>(skin_after[b][k]) == std::bit_cast<u32>(skin_before[b][k]));
        }
    }

    // Disabling rotator & slaver resets pose_ back to bind pose (empty).
    rot.set_enabled(false);
    slaver.set_enabled(false);
    unit.tick_manipulators(0.1f, nullptr);
    CHECK_FALSE(unit.has_animated_pose());
    CHECK(unit.compute_skinning_matrices(skin_after) == 0);
}

TEST_CASE("Weapon::update_aim handles more than 8 aim manipulators without skipping",
          "[pose][aim]") {
    lua::LuaState lua;
    SimState sim(lua.raw(), nullptr);
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");
    BoneData bd = make_two_bones();

    auto enemy_owned = std::make_unique<Unit>();
    enemy_owned->set_army(1);
    enemy_owned->set_position({0.0f, 0.0f, 50.0f});
    enemy_owned->set_health(100.0f);
    enemy_owned->set_max_health(100.0f);
    enemy_owned->add_category("LAND");
    const EntityId enemy_id = sim.entity_registry().register_entity(std::move(enemy_owned));

    auto owned = std::make_unique<Unit>();
    Unit& u = *owned;
    u.set_army(0);
    u.set_bone_data(&bd);
    auto w = std::make_unique<Weapon>();
    w->weapon_index = 0;
    w->max_range = 100.0f;
    w->fire_control_label = "Turret9";
    w->target_priorities = {parse_category_list("LAND")};
    w->target_entity_id = enemy_id;
    Weapon* wp = w.get();
    u.add_weapon(std::move(w));
    sim.entity_registry().register_entity(std::move(owned));

    std::vector<AimManipulator*> aims;
    for (int i = 0; i < 10; ++i) {
        auto* aim =
            static_cast<AimManipulator*>(u.add_manipulator(std::make_unique<AimManipulator>()));
        aim->set_weapon(0, "Turret" + std::to_string(i));
        aim->set_yaw_bone(0);
        aims.push_back(aim);
    }

    CHECK(wp->fire_control(u) == aims[9]);
    wp->update(u, sim.entity_registry(), nullptr, &sim);
    for (const AimManipulator* aim : aims) {
        CHECK(aim->takes_direction());
    }
}

TEST_CASE("Threads that ask for a pose at once all read it whole", "[pose][parallel]") {
    constexpr i32 kLast = 4095;
    constexpr int kRounds = 300;
    constexpr int kThreads = 4;
    BoneData bd;
    bd.bones.resize(kLast + 1);
    bd.bones[0].parent_index = -1;
    for (size_t i = 1; i < bd.bones.size(); ++i) {
        bd.bones[i].parent_index = 0;
        bd.bones[i].local_position = {0, 0, 1};
        bd.bones[i].world_position = {0, 0, 1};
    }
    const auto spin = [&](Unit& unit) {
        unit.set_bone_data(&bd);
        auto turn = std::make_unique<RotateManipulator>();
        turn->set_bone_index(0);
        turn->set_axis({0, 1, 0});
        turn->set_speed(90.0f);
        turn->set_target_speed(90.0f);
        unit.add_manipulator(std::move(turn));
    };
    const auto same = [](const Vector3& a, const Vector3& b) {
        return a.x == b.x && a.y == b.y && a.z == b.z;
    };
    Unit shared;
    Unit reference;
    spin(shared);
    spin(reference);

    Vector3 in_model;
    Vector3 in_world;
    std::atomic<int> round{0};
    std::atomic<int> finished{0};
    std::atomic<int> torn{0};
    std::vector<std::thread> readers;
    readers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        readers.emplace_back([&, t] {
            for (int r = 1; r <= kRounds; ++r) {
                while (round.load() < r) {
                    std::this_thread::yield();
                }
                const bool whole = t % 2 == 0 ? same(shared.bone_pose(kLast).position, in_model)
                                              : same(shared.bone_world_position(kLast), in_world);
                if (!whole) {
                    ++torn;
                }
                ++finished;
            }
        });
    }
    for (int r = 1; r <= kRounds; ++r) {
        shared.tick_manipulators(0.1f, nullptr);
        reference.tick_manipulators(0.1f, nullptr);
        in_model = reference.bone_pose(kLast).position;
        in_world = reference.bone_world_position(kLast);
        finished = 0;
        round = r;
        while (finished.load() < kThreads) {
            std::this_thread::yield();
        }
    }
    for (std::thread& reader : readers) {
        reader.join();
    }
    CHECK(torn.load() == 0);
}

TEST_CASE("What a script does to a unit's manipulators after its step comes after their tick, with "
          "the worker pool and without it",
          "[pose][lua][pool]") {
    struct PoolRestore {
        ~PoolRestore() { WorkerPool::instance().set_enabled(true); }
    } restore;
    WorkerPool::instance().set_enabled(true);

    struct Case {
        const char* make;
        const char* script;
    };
    const char* const spinner = "m = CreateRotator(u, 'master', 'y', nil, 90, 0, 90)";
    const char* const turner = "m = CreateRotator(u, 'master', 'y', 5, 90, 0, 45)";
    const char* const brake = "m = CreateRotator(u, 'master', 'y', nil, 90, 200, 0)";
    const char* const slider = "m = CreateSlider(u, 'master', 0, 0, 10, 10, true)";
    const char* const turret = "m = CreateAimController(u, 'gun', 'master', 'master') aim()";
    const Case c = GENERATE_COPY(
        Case{spinner, "m:SetSpeed(0)"}, Case{spinner, "die() m:SetSpeed(0)"},
        Case{spinner, "m:SetGoal(-45)"}, Case{spinner, "m:SetCurrentAngle(0)"},
        Case{spinner, "seen = m:GetCurrentAngle()"}, Case{turner, "m:ClearGoal()"},
        Case{brake, "m:SetTargetSpeed(90)"}, Case{brake, "m:SetAccel(100)"},
        Case{"m = CreateRotator(u, 'master', 'y', nil, 90, 200, 90)", "m:SetSpinDown(true)"},
        Case{slider, "m:SetGoal(0, 0, 0)"}, Case{slider, "m:SetSpeed(1)"},
        Case{"m = CreateSlider(u, 'master', 0, 0, 10, 10, true) m:SetAcceleration(30)",
             "m:SetAcceleration(0)"},
        Case{slider, "if acted == 1 then m:SetDeceleration(1) end"},
        Case{"CreateRotator(u, 'master', 'y', nil, 90, 0, 90)"
             " m = CreateSlaver(u, 'slave', 'master')",
             "if acted == 1 then m:SetMaxRate(10) end"},
        Case{turret, "m:SetFiringArc(-180, 180, 10, -90, 90, 10)"},
        Case{turret, "m:SetAimHeadingOffset(170)"}, Case{turret, "m:SetHeadingPitch(0, 0)"},
        Case{turret, "if acted == 0 then seen = m:GetHeadingPitch() end"},
        Case{turret, "moho.unit_methods.SetStunned(u, 10)"}, Case{turret, "die()"},
        Case{turret, "unfinish()"},
        Case{"m = CreateAimController(w, 'gun', 'root')",
             "if acted == 0 and moho.weapon_methods.CanFire(w) then seen = 1 end"});
    CAPTURE(c.make, c.script);

    const BoneData bd = make_master_and_slave();
    const auto run = [&](bool serial, const char* script) {
        lua::LuaState lua;
        lua_State* L = lua.raw();
        SimState sim(L, nullptr);
        lua::register_sim_bindings(lua, sim);
        lua::register_moho_bindings(lua, sim);
        sim.set_force_serial_units(serial);
        std::vector<u16> heights(129 * 129, 1000);
        map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");

        const auto unit = [&](int army, f32 z) -> Unit& {
            auto owned = std::make_unique<Unit>();
            owned->set_army(army);
            owned->set_position({64.0f, 7.8125f, z});
            owned->set_max_health(100.0f);
            owned->set_health(100.0f);
            Unit& made = *owned;
            sim.entity_registry().register_entity(std::move(owned));
            return made;
        };
        Unit& u = unit(0, 40.0f);
        u.set_bone_data(&bd);
        u.init_animated_bones();
        auto gun = std::make_unique<Weapon>();
        gun->owner_entity_id = u.entity_id();
        gun->firing_tolerance = 1.0f;
        gun->max_range = 50.0f;
        gun->fire_clock = 100000;
        gun->target_check_clock = 100000;
        gun->target_entity_id = unit(1, 60.0f).entity_id();
        Weapon* const w = gun.get();
        u.add_weapon(std::move(gun));
        set_lua_handle(L, "u", u);
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, w);
        lua_rawset(L, -3);
        lua_pushstring(L, "_c_unit");
        lua_pushlightuserdata(L, &u);
        lua_rawset(L, -3);
        lua_setglobal(L, "w");
        const auto global = [&](const char* name, lua_CFunction f) {
            lua_pushlightuserdata(L, &u);
            lua_pushcclosure(L, f, 1);
            lua_setglobal(L, name);
        };
        global("die", [](lua_State* state) {
            static_cast<Unit*>(lua_touserdata(state, lua_upvalueindex(1)))->begin_dying();
            return 0;
        });
        global("unfinish", [](lua_State* state) {
            static_cast<Unit*>(lua_touserdata(state, lua_upvalueindex(1)))
                ->set_is_being_built(true);
            return 0;
        });
        global("aim", [](lua_State* state) {
            const auto* owner = static_cast<Unit*>(lua_touserdata(state, lua_upvalueindex(1)));
            static_cast<AimManipulator&>(*owner->manipulators()[0])
                .set_target({164.0f, 7.8125f, 40.0f}, 0.1f);
            return 0;
        });

        // Its economy event's callback runs in the later unit's step, in the same walk.
        Unit& later = unit(0, 80.0f);
        lua_newtable(L);
        later.set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        const std::string code = std::string(c.make) + " acted = 0 seen = 0 function act() " +
                                 script + " acted = acted + 1 end";
        const auto loaded = lua.do_string(code);
        if (!loaded) {
            FAIL(loaded.error().message);
        }
        lua_getglobal(L, "act");
        sim.economy_events()
            .create(later.entity_id(), 0.0, 0.0, 0.2)
            ->set_callback_ref(luaL_ref(L, LUA_REGISTRYINDEX));

        sim.entity_registry().advance_coords();
        const auto number = [&](const char* name) {
            lua_getglobal(L, name);
            const auto v = static_cast<f32>(lua_tonumber(L, -1));
            lua_pop(L, 1);
            return v;
        };
        std::vector<u32> after;
        for (int t = 0; t < 4; ++t) {
            sim.tick();
            for (const i32 bone : {1, 2}) {
                const BonePose at = u.bone_world_transform(bone);
                for (const u32 v : bits(at.rotation)) {
                    after.push_back(v);
                }
                after.push_back(std::bit_cast<u32>(at.position.z));
            }
        }
        REQUIRE(number("acted") == 2.0f);
        after.push_back(std::bit_cast<u32>(number("seen")));
        return after;
    };

    const std::vector<u32> serial = run(true, c.script);
    CHECK(serial != run(true, ""));
    CHECK(run(false, c.script) == serial);
}

TEST_CASE("A turn goes onto its bone by Moho's order of sums", "[pose]") {
    const Quaternion bone{0.2f, 0.4f, -0.4f, 0.8f};
    const Quaternion turn{-0.5f, -0.7f, 0.5f, 0.1f};
    // CAniPoseBone::Rotate
    const Quaternion moho{((bone.x * turn.w + bone.y * turn.z) + bone.w * turn.x) - bone.z * turn.y,
                          ((bone.z * turn.x + bone.y * turn.w) + bone.w * turn.y) - bone.x * turn.z,
                          ((bone.x * turn.y + bone.z * turn.w) + bone.w * turn.z) - bone.y * turn.x,
                          ((bone.w * turn.w - bone.x * turn.x) - bone.y * turn.y) -
                              bone.z * turn.z};
    CHECK(bits(moho) == std::array<u32, 4>{0xbeeb851f, 0xbed70a3d, 0x3ed70a3e, 0x3f28f5c3});

    PoseLocals pose;
    pose.local.push_back({{}, bone});
    pose.local.push_back({});
    pose.rotate(0, {});
    CHECK_FALSE(pose.changed);
    CHECK(bits(pose.local[0].rotation) == bits(bone));

    pose.rotate(0, turn);
    CHECK(pose.changed);
    CHECK(bits(pose.local[0].rotation) == bits(moho));

    pose.rotate(1, turn);
    CHECK(bits(pose.local[1].rotation) == bits(turn));
}

TEST_CASE("A slider's and a storage manipulator's offsets are turned by their bone as Moho's "
          "MultQuadVec does",
          "[pose]") {
    const Quaternion q{0.2f, 0.4f, -0.4f, 0.8f};
    const Vector3 offset{0.1f, 0.5f, 0.25f};
    // MultQuadVec
    const f32 x2 = q.x * 2.0f, y2 = q.y * 2.0f, z2 = q.z * 2.0f;
    const f32 rows[3][3] = {
        {1.0f - (q.z * z2 + q.y * y2), q.x * y2 - q.w * z2, q.x * z2 + q.w * y2},
        {q.x * y2 + q.w * z2, 1.0f - (q.z * z2 + q.x * x2), q.y * z2 - q.w * x2},
        {q.x * z2 - q.w * y2, q.y * z2 + q.w * x2, 1.0f - (q.y * y2 + q.x * x2)}};
    std::array<u32, 3> moho{};
    for (size_t r = 0; r < 3; ++r) {
        moho[r] = std::bit_cast<u32>((offset.x * rows[r][0] + offset.y * rows[r][1]) +
                                     offset.z * rows[r][2]);
    }
    CHECK(moho == std::array<u32, 3>{0x3f0e5604, 0x3dbc6a7a, 0x3d8f5c27});
    const auto place = [](const BonePose& p) {
        return std::array<u32, 3>{std::bit_cast<u32>(p.position.x),
                                  std::bit_cast<u32>(p.position.y),
                                  std::bit_cast<u32>(p.position.z)};
    };
    const std::array<u32, 3> straight = place({offset, {}});

    SlideManipulator slider;
    slider.set_goal(offset.x, offset.y, offset.z);
    slider.tick(0.1f);
    StorageManipulator storage(nullptr, true, offset, {});
    for (Manipulator* manip :
         {static_cast<Manipulator*>(&slider), static_cast<Manipulator*>(&storage)}) {
        INFO("kind " << static_cast<int>(manip->kind()));
        PoseLocals pose;
        pose.local.push_back({{}, q});
        pose.local.push_back({});
        manip->set_bone_index(0);
        manip->apply_pose(pose);
        CHECK(place(pose.local[0]) == moho);
        manip->set_bone_index(1);
        manip->apply_pose(pose);
        CHECK(place(pose.local[1]) == straight);
    }

    PoseLocals still;
    still.local.push_back({offset, q});
    still.slide(0, {});
    CHECK_FALSE(still.changed);
    CHECK(place(still.local[0]) == straight);
}

namespace {

struct ScriptedUnit {
    lua::LuaState lua;
    blueprints::BlueprintStore store{lua.raw()};
    SimState sim{lua.raw(), &store};
    BoneData bd;
    Unit* unit = nullptr;

    explicit ScriptedUnit(BoneData bones) : bd(std::move(bones)) {
        lua::register_sim_bindings(lua, sim);
        lua::register_moho_bindings(lua, sim);
        sim.set_anim_cache(std::make_unique<AnimCache>(nullptr));
        auto owned = std::make_unique<Unit>();
        owned->set_bone_data(&bd);
        owned->init_animated_bones();
        unit = owned.get();
        sim.entity_registry().register_entity(std::move(owned));
        set_lua_handle(lua.raw(), "u", *unit);
    }

    void run(const std::string& script) {
        const auto ran = lua.do_string(script);
        INFO(script << ": " << (ran.ok() ? std::string() : ran.error().message));
        REQUIRE(ran.ok());
    }

    std::string error_of(const std::string& script) {
        const auto ran = lua.do_string(script);
        return ran.ok() ? std::string() : ran.error().message;
    }
};

} // namespace

TEST_CASE("SetHeadingPitch writes the angles it is given, outside the arc too, and returns nothing",
          "[pose][aim][lua]") {
    struct Arm {
        const char* make;
        f32 back;
    };
    for (const Arm& arm : {Arm{"a = CreateAimController(u, 'gun', 'root', 'child') "
                               "a:SetFiringArc(-30, 30, 90, -30, 30, 90)",
                               1.0f},
                           Arm{"a = CreateBuilderArmController(u, 'root', 'child') "
                               "a:SetAimingArc(-30, 30, 90, -30, 30, 90)",
                               0.25f}}) {
        INFO(arm.make);
        ScriptedUnit s(make_two_bones());
        s.run(arm.make);
        const auto& aim = static_cast<const AimManipulator&>(*s.unit->manipulators()[0]);

        s.run("a:SetHeadingPitch(0.25, -0.125)");
        CHECK(aim.heading() == 0.25f);
        CHECK(aim.pitch() == -0.125f);

        s.run("a:SetHeadingPitch(1.25, -1)");
        CHECK(aim.heading() == 1.25f);
        CHECK(aim.pitch() == -1.0f);
        s.unit->tick_manipulators(0.1f, s.lua.raw());
        CHECK_THAT(aim.heading(), WithinAbs(1.25 - 0.15707963 * arm.back, 1e-6));
        CHECK_THAT(aim.pitch(), WithinAbs(-1.0 + 0.15707963 * arm.back, 1e-6));

        s.run("a:SetFiringArc(-180, 180, 90, -90, 90, 90) a:SetHeadingPitch(4, 2)");
        CHECK(aim.heading() == 4.0f);
        CHECK(aim.pitch() == 2.0f);

        s.run("count = function(...) return arg.n end "
              "assert(count(a:SetHeadingPitch(0, 0)) == 0)");
    }
}

TEST_CASE(
    "SetBoneEnabled switches a bone's descendants with it, unless its fourth argument is true",
    "[pose][lua]") {
    BoneData bones;
    const std::array<std::pair<const char*, i32>, 5> tree{
        {{"root", -1}, {"arm", 0}, {"hand", 1}, {"finger", 2}, {"leg", 0}}};
    for (const auto& [name, parent] : tree) {
        BoneInfo bone;
        bone.name = name;
        bone.parent_index = parent;
        bones.bones.push_back(bone);
    }
    bones.index_names();
    struct Call {
        const char* rest;
        bool descendants;
    };
    for (const Call& call : {Call{")", true}, Call{", false)", true}, Call{", true)", false}}) {
        INFO(call.rest);
        ScriptedUnit s(bones);
        s.run("a = CreateAnimator(u)");
        const auto& anim = static_cast<const AnimManipulator&>(*s.unit->manipulators()[0]);
        const auto enabled = [&] {
            std::string on;
            for (i32 b = 0; b < s.bd.bone_count(); ++b) {
                on += anim.is_bone_enabled(b) ? '1' : '0';
            }
            return on;
        };
        const std::string rest = call.rest;

        s.run("assert(a:SetBoneEnabled('arm', false" + rest + " == a)");
        CHECK(enabled() == (call.descendants ? "10001" : "10111"));
        s.run("a:SetBoneEnabled('arm', true" + rest);
        CHECK(enabled() == "11111");

        s.run("a:SetBoneEnabled('root', false) a:SetBoneEnabled('arm', true" + rest);
        CHECK(enabled() == (call.descendants ? "01110" : "01000"));
        s.run("a:SetBoneEnabled('root', true)");
        CHECK(enabled() == "11111");

        // A bone out of range reads as the root, which it switches alone.
        s.run("a:SetBoneEnabled(9, false" + rest);
        CHECK(enabled() == "01111");
    }
}

TEST_CASE("An animation's track and a script find only the bone of exactly the name they give",
          "[pose][anim][lua]") {
    BoneData bones = make_two_bones();
    bones.bones[1].name = "Torso";
    bones.index_names();
    for (const char* track : {"Torso", "torso"}) {
        INFO(track);
        const bool same = std::string(track) == "Torso";
        ScriptedUnit s(bones);
        SCAData sca = root_slide();
        sca.bone_names[0] = track;
        s.sim.anim_cache()->inject("/slide.sca", sca);
        CHECK(
            s.sim.anim_cache()->bone_map(s.sim.anim_cache()->get("/slide.sca"), s.bd).sca_to_scm ==
            std::vector<i32>{same ? 1 : -1});

        s.run("CreateAnimator(u):PlayAnim('/slide.sca')");
        s.unit->tick_manipulators(1.0f, s.lua.raw());
        CHECK_THAT(s.unit->bone_pose(1).position.x, WithinAbs(same ? 1.0 : 0.0, 1e-6));

        const std::string slider = std::string("CreateSlider(u, '") + track + "', 0, 5, 0)";
        if (same) {
            s.run(slider);
            CHECK(s.unit->manipulators()[1]->bone_index() == 1);
        } else {
            CHECK_THAT(s.error_of(slider), EndsWith("Arg 2: unit has no bone \"torso\"."));
            CHECK(s.unit->manipulators().size() == 1);
        }
    }

    BoneInfo other = bones.bones[1];
    other.name = "torso";
    bones.bones.push_back(other);
    bones.index_names();
    SCAData sca = root_slide();
    sca.num_bones = 2;
    sca.bone_names = {"Torso", "torso"};
    AnimCache cache(nullptr);
    CHECK(cache.bone_map(&sca, bones).sca_to_scm == std::vector<i32>{1, 2});
}

TEST_CASE("SetAnimationFraction and SetAnimationTime return the number they were given",
          "[pose][lua]") {
    ScriptedUnit s(make_two_bones());
    s.sim.anim_cache()->inject("/slide.sca", root_slide());
    s.run("a = CreateAnimator(u) a:PlayAnim('/slide.sca')");
    const auto& anim = static_cast<const AnimManipulator&>(*s.unit->manipulators()[0]);

    SECTION("SetAnimationFraction") {
        s.run("assert(a:SetAnimationFraction(0.25) == 0.25)");
        CHECK(anim.animation_fraction() == 0.25f);
        s.run("assert(a:SetAnimationFraction(2.5) == 2.5)");
        CHECK(anim.animation_fraction() == 1.0f);
        s.run("assert(a:SetAnimationFraction(-3) == -3)");
        CHECK(anim.animation_fraction() == 0.0f);
    }
    SECTION("SetAnimationTime") {
        s.run("assert(a:SetAnimationTime(0.5) == 0.5)");
        CHECK(anim.animation_time() == 0.5f);
        s.run("assert(a:SetAnimationTime(7) == 7)");
        s.run("assert(a:SetAnimationTime(-7) == -7)");
    }
}

namespace {

/// Bones each a child of the first, one unit higher than the one before.
BoneData named_bones(const std::vector<const char*>& names) {
    BoneData bd;
    for (const char* name : names) {
        BoneInfo bone;
        bone.name = name;
        bone.parent_index = bd.bones.empty() ? -1 : 0;
        bone.local_position = {0, static_cast<f32>(bd.bone_count()), 0};
        bone.world_position = bone.local_position;
        bone.inverse_bind_pose[13] = -bone.local_position.y;
        bd.bones.push_back(bone);
    }
    bd.index_names();
    return bd;
}

} // namespace

TEST_CASE("Scripts tell apart two bones whose names differ by case", "[pose][lua]") {
    for (const auto& [first, second] :
         {std::pair{"Attachpoint", "AttachPoint"}, std::pair{"AttachPoint", "Attachpoint"}}) {
        INFO(first << " before " << second);
        ScriptedUnit s(named_bones({"Root", first, second}));
        s.run(std::string("first, second = '") + first + "', '" + second + "'");
        s.run("EM = moho.entity_methods assert(EM.GetPosition(u, first)[2] == 1)");
        s.run("assert(EM.GetPosition(u, second)[2] == 2)");
        s.run("CreateSlider(u, first) CreateSlider(u, second)");
        CHECK(s.unit->manipulators()[0]->bone_index() == 1);
        CHECK(s.unit->manipulators()[1]->bone_index() == 2);
        s.run("assert(EM.IsValidBone(u, first) == true)");
        s.run("assert(EM.IsValidBone(u, second) == true)");
        s.run("assert(EM.IsValidBone(u, 'ATTACHPOINT') == false)");
    }
}

namespace {

/// A unit `u` with a weapon `w`, an animator `a`, a collision detector `d` and a beam `b`, and
/// another entity `other`.
struct BoneCalls : ScriptedUnit {
    explicit BoneCalls(const BoneData* bones) : ScriptedUnit({}) {
        unit->set_bone_data(bones);
        unit->init_animated_bones();
        unit->set_position({10, 20, 30});
        unit->place_now();
        unit->add_weapon(std::make_unique<Weapon>());
        auto entity = std::make_unique<Entity>();
        set_lua_handle(lua.raw(), "other", *entity);
        sim.entity_registry().register_entity(std::move(entity));
        lua_State* L = lua.raw();
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, unit->get_weapon(0));
        lua_rawset(L, -3);
        lua_pushstring(L, "_c_unit");
        lua_pushlightuserdata(L, unit);
        lua_rawset(L, -3);
        lua_setglobal(L, "w");
        using blueprints::BlueprintType;
        for (const auto& [type, id] :
             {std::pair{BlueprintType::Emitter, "/emit"}, std::pair{BlueprintType::Beam, "/beam"},
              std::pair{BlueprintType::TrailEmitter, "/trail"}}) {
            run(std::string("return {BlueprintId = '") + id + "'}");
            store.register_blueprint(L, type, lua_gettop(L));
            lua_pop(L, 1);
        }
        run("EM, UM, WM = moho.entity_methods, moho.unit_methods, moho.weapon_methods "
            "w.unit = u a = CreateAnimator(u) d = CreateCollisionDetector(u) "
            "b = CreateBeamEmitter('/beam', 1)");
    }

    struct Made {
        size_t manipulators;
        size_t effects;
        size_t entities;
        bool operator==(const Made&) const = default;
    };
    Made made() const {
        size_t entities = 0;
        sim.entity_registry().for_each([&](const Entity&) { ++entities; });
        return {unit->manipulators().size(), sim.effect_registry().count(), entities};
    }
};

std::string naming(std::string text, const std::string& bone) {
    return text.replace(text.find('$'), 1, bone);
}

struct BoneCall {
    const char* call;
    const char* error;
};

constexpr const char* kEntityError = "Invalid bone name \"$\".";
constexpr const char* kArg2Error = "Arg 2: unit has no bone \"$\".";
constexpr const char* kArg3Error = "Arg 3: unit has no bone \"$\".";
constexpr const char* kArg4Error = "Arg 4: unit has no bone \"$\".";
constexpr const char* kArg5Error = "Arg 5: unit has no bone \"$\".";

const std::vector<BoneCall>& bone_calls() {
    static const std::vector<BoneCall> calls = {
        // ENTSCR_ResolveBoneIndex
        {"assert(EM.GetPosition(u, '$')[2] == 21)", kEntityError},
        {"local x, y, z = EM.GetBoneDirection(u, '$') assert(z == 1)", kEntityError},
        {"assert(EM.CreateProjectileAtBone(u, '/shell', '$'))", kEntityError},
        {"EM.AttachTo(other, u, '$')", kEntityError},
        {"EM.AttachBoneTo(u, '$', other, -1)", kEntityError},
        {"EM.AttachBoneTo(other, -1, u, '$')", kEntityError},
        {"assert(EM.AttachBoneToEntityBone(u, '$', other, -1, false))", kEntityError},
        {"assert(EM.AttachBoneToEntityBone(u, 0, u, '$', false))", kEntityError},
        {"EM.DetachAll(u, '$')", kEntityError},
        {"moho.prop_methods.CreatePropAtBone(u, '$', '/prop')", kEntityError},
        {"UM.ShowBone(u, '$', true)", kEntityError},
        {"UM.HideBone(u, '$', true)", kEntityError},
        {"WM.CreateProjectile(w, '$')", kEntityError},
        {"moho.CollisionBeamEntity.__init({}, {Weapon = w, BeamBone = 0, OtherBone = '$', "
         "CollisionCheckInterval = 1})",
         kEntityError},
        {"assert(CreateRotator(u, '$', 'y'))", kEntityError},
        {"assert(CreateEmitterAtBone(u, '$', 1, '/emit'))", kEntityError},
        {"assert(CreateAttachedEmitter(u, '$', 1, '/emit'))", kEntityError},
        {"assert(CreateBeamEmitterOnEntity(u, '$', 1, '/beam'))", kEntityError},
        {"assert(CreateTrail(u, '$', 1, '/trail'))", kEntityError},
        {"assert(CreateAttachedBeam(u, '$', 1, 2, 1, '/beam.dds'))", kEntityError},
        {"AttachBeamToEntity(b, u, '$', 1)", kEntityError},
        {"assert(AttachBeamEntityToEntity(u, '$', other, -1, 1, '/beam'))", kEntityError},
        {"assert(AttachBeamEntityToEntity(other, -1, u, '$', 1, '/beam'))", kEntityError},
        {"assert(CreateBeamEntityToEntity(u, '$', other, -1, 1, '/beam'))", kEntityError},
        {"assert(CreateBeamEntityToEntity(other, -1, u, '$', 1, '/beam'))", kEntityError},
        {"CreateLightParticle(u, '$', 1, 4, 5, 'glow_03', 'ramp_flare_02')", kEntityError},
        {"CreateLightParticleIntel(u, '$', 1, 4, 5, 'glow_03', 'ramp_flare_02')", kEntityError},
        {"CreateSplatOnBone(u, {0, 0, 0}, '$', 'mark', 1, 1, 100, 10, 1)", kEntityError},
        // CAniActor::ResolveBoneIndex
        {"d:WatchBone('$')", kArg2Error},
        {"assert(CreateSlider(u, '$'))", kArg2Error},
        {"assert(CreateAimController(w, 'gun', '$'))", kArg3Error},
        {"assert(CreateAimController(w, 'gun', 0, '$'))", kArg4Error},
        {"assert(CreateAimController(w, 'gun', 0, 0, '$'))", kArg5Error},
        {"assert(CreateBuilderArmController(u, '$'))", kArg2Error},
        {"assert(CreateBuilderArmController(u, 0, '$'))", kArg3Error},
        {"assert(CreateBuilderArmController(u, 0, 0, '$'))", kArg4Error},
        {"assert(CreateFootPlantController(u, '$', 0, 0))", kArg2Error},
        {"assert(CreateFootPlantController(u, 0, '$', 0))", kArg3Error},
        {"assert(CreateFootPlantController(u, 0, 0, '$'))", kArg4Error},
        {"assert(CreateSlaver(u, '$', 0))", kArg2Error},
        {"assert(CreateSlaver(u, 0, '$'))", kArg3Error},
        {"assert(CreateStorageManip(u, '$', 'MASS', 0, 0, 0, 0, 0, 1))", kArg2Error},
        {"assert(CreateThrustController(u, 'thruster', '$'))", kArg3Error},
        // func_GetAnimationBone
        {"a:SetBoneEnabled('$', false)", "Unknown bone $"},
    };
    return calls;
}

} // namespace

TEST_CASE("A script that names a bone the model lacks, or in another case, gets Moho's error",
          "[pose][lua]") {
    const BoneData bones = named_bones({"Root", "Arm"});
    for (const BoneCall& call : bone_calls()) {
        INFO(call.call);
        BoneCalls right(&bones);
        right.run(naming(call.call, "Arm"));

        BoneCalls wrong(&bones);
        const BoneCalls::Made before = wrong.made();
        wrong.run("EM.GetPosition(u, 'Arm')");
        for (const char* name : {"arm", "Leg", "arm", "Leg"}) {
            CHECK_THAT(wrong.error_of(naming(call.call, name)), EndsWith(naming(call.error, name)));
        }
        CHECK(wrong.made() == before);
        CHECK_FALSE(wrong.unit->get_weapon(0)->beam);
        CHECK(wrong.unit->builder_on_target());
    }
}

TEST_CASE("A thread that names a bone the model lacks ends there", "[pose][lua]") {
    const BoneData bones = named_bones({"Root", "Arm"});
    BoneCalls s(&bones);
    s.run("reached = {} "
          "for _, name in {'Arm', 'arm', 'Leg'} do "
          "  local bone = name "
          "  ForkThread(function() "
          "    reached[bone] = 'called' EM.GetPosition(u, bone) reached[bone] = 'went on' "
          "  end) "
          "end");
    s.sim.tick();
    s.run("assert(reached.Arm == 'went on')");
    s.run("assert(reached.arm == 'called')");
    s.run("assert(reached.Leg == 'called')");
}

TEST_CASE("Where a unit has no model to look in, a bone's name raises nothing", "[pose][lua]") {
    BoneCache cache(nullptr, nullptr);
    const BoneData* stand_in = cache.get("unread", nullptr);
    REQUIRE(stand_in);
    for (const BoneData* bones : {stand_in, static_cast<const BoneData*>(nullptr)}) {
        INFO((bones ? "the stand-in skeleton" : "no skeleton"));
        for (const BoneCall& call : bone_calls()) {
            const std::string named = naming(call.call, "Leg");
            INFO(named);
            if (named.find("== 21") == std::string::npos) {
                BoneCalls(bones).run(named);
            }
        }
        BoneCalls s(bones);
        s.run("assert(EM.GetPosition(u, 'Leg')[2] == 20)");
        s.run("assert(EM.IsValidBone(u, 'Leg') == false)");
        s.run("CreateSlider(u, 'Leg')");
        CHECK(s.unit->manipulators()[2]->bone_index() == 0);
        s.run("CreateAttachedEmitter(u, 'Leg', 1, '/emit')");
        CHECK(s.sim.effect_registry().all().back()->bone_index() == -1);
    }
}
