// Projectile flight (roadmap item 3c): Moho's MotionTick and UpdateTracking
// (faf-re Projectile.cpp), and the orientation math they turn with.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/entity_registry.hpp"
#include "sim/flight_math.hpp"
#include "sim/manipulator.hpp"
#include "sim/projectile.hpp"
#include "sim/unit.hpp"
#include "support/tick_until.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <memory>
#include <utility>
#include <vector>

using Catch::Approx;
using osc::f32;
using osc::u32;
using osc::sim::EntityId;
using osc::sim::EntityRegistry;
using osc::sim::Projectile;
using osc::sim::Quaternion;
using osc::sim::Unit;
using osc::sim::Vector3;
using osc::test::tick_until;

namespace {

constexpr f32 kDeg = 0.017453292f;

f32 angle_between(const Vector3& a, const Vector3& b) {
    const f32 la = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
    const f32 lb = std::sqrt(b.x * b.x + b.y * b.y + b.z * b.z);
    const f32 c = (a.x * b.x + a.y * b.y + a.z * b.z) / (la * lb);
    return std::acos(std::clamp(c, -1.0f, 1.0f));
}

f32 length(const Vector3& v) {
    return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
}

Projectile* add_shot(EntityRegistry& reg, const Vector3& at, const Vector3& velocity) {
    auto p = std::make_unique<Projectile>();
    p->set_position(at);
    p->velocity = velocity;
    p->set_orientation(osc::sim::coords_orient_moho(velocity));
    p->collide_surface = false;
    p->collide_entity = false;
    p->set_lifetime(100.0f, 0);
    return static_cast<Projectile*>(reg.find(reg.register_entity(std::move(p))));
}

void fly(EntityRegistry& reg, Projectile& p, u32 tick = 0) {
    p.update(0.1, reg, nullptr, nullptr, tick);
    reg.advance_coords();
}

EntityId add_unit(EntityRegistry& reg, const Vector3& at) {
    auto u = std::make_unique<Unit>();
    u->set_position(at);
    u->set_army(1);
    return reg.register_entity(std::move(u));
}

} // namespace

TEST_CASE("COORDS_Orient faces along a direction, its right axis level", "[flight]") {
    for (const Vector3 dir :
         {Vector3{0, 0, 1}, Vector3{1, 0, 0}, Vector3{0.3f, 0.5f, -0.8f}, Vector3{-2, -1, 0.5f}}) {
        const Quaternion q = osc::sim::coords_orient_moho(dir);
        const Vector3 ahead = osc::sim::forward_of(q);
        CHECK(angle_between(ahead, dir) == Approx(0.0f).margin(1e-3));
        const Vector3 right = osc::sim::quat_rotate(q, Vector3{1, 0, 0});
        CHECK(right.y == Approx(0.0f).margin(1e-5));
    }
    // Straight up: a quarter turn about X
    const Vector3 up = osc::sim::forward_of(osc::sim::coords_orient_moho({0, 5, 0}));
    CHECK(up.y == Approx(1.0f));
}

TEST_CASE("QuatFromVecRot turns a facing toward a direction, at most so far", "[flight]") {
    const Quaternion ahead = osc::sim::coords_orient_moho({0, 0, 1});
    // 10 degrees at most, toward +X (90 away): 10
    const Quaternion turned = osc::sim::turned_toward(ahead, {1, 0, 0}, 10 * kDeg);
    const Vector3 f = osc::sim::forward_of(turned);
    CHECK(angle_between(f, {0, 0, 1}) == Approx(10 * kDeg).margin(1e-4));
    CHECK(f.x > 0);
    CHECK(f.y == Approx(0.0f).margin(1e-5));
    // Within reach: all the way
    const Quaternion all = osc::sim::turned_toward(ahead, {0.1f, 0, 1}, 30 * kDeg);
    CHECK(angle_between(osc::sim::forward_of(all), {0.1f, 0, 1}) == Approx(0.0f).margin(1e-3));
    // A turn of 0 doesn't turn it; a half turn or more isn't capped
    CHECK(angle_between(osc::sim::forward_of(osc::sim::turned_toward(ahead, {1, 0, 0}, 0)),
                        {0, 0, 1}) == Approx(0.0f).margin(1e-5));
    CHECK(angle_between(osc::sim::forward_of(osc::sim::turned_toward(ahead, {1, 0, 0}, 4.0f)),
                        {1, 0, 0}) == Approx(0.0f).margin(1e-3));
}

TEST_CASE("A torpedo rising through the surface levels off as Moho's UpdateTracking, bit for bit",
          "[flight]") {
    // (x, y, z, w) from Moho's arithmetic.
    struct Case {
        u32 start[4];
        f32 depth;
        u32 want[4];
    };
    const Case cases[] = {
        {{0xbe800000, 0x3e4ccccd, 0x3d4ccccd, 0x3f70a3d7},
         0.25f,
         {0xbe0bdee8, 0x3e514676, 0x3cec06ce, 0x3f780916}},
        {{0xbf3504f3, 0, 0, 0x3f3504f3}, 0.0f, {0, 0x3f800000, 0x33000001, 0}},
    };
    const osc::map::Terrain terrain(
        osc::map::Heightmap(128, 128, 1.0f / 128.0f, std::vector<osc::u16>(129 * 129, 0)), 20.0f,
        true);
    const auto bits = [](u32 b) { return std::bit_cast<f32>(b); };
    for (const Case& c : cases) {
        INFO("depth " << c.depth);
        EntityRegistry reg;
        Projectile* torpedo = add_shot(reg, {64, 20.0f - c.depth, 64}, {0, 0, 1});
        torpedo->set_orientation(
            {bits(c.start[0]), bits(c.start[1]), bits(c.start[2]), bits(c.start[3])});
        reg.advance_coords();
        torpedo->tracking = true;
        torpedo->has_target_position = true;
        torpedo->target_position = {100, 19.0f, 64};
        torpedo->stay_underwater = true;
        torpedo->in_water = true;
        torpedo->update(0.1, reg, nullptr, &terrain, 1);
        reg.advance_coords();
        const Quaternion q = torpedo->orientation();
        CHECK(q.x == bits(c.want[0]));
        CHECK(q.y == bits(c.want[1]));
        CHECK(q.z == bits(c.want[2]));
        CHECK(q.w == bits(c.want[3]));
    }
}

TEST_CASE("A shell falls on its parabola, as before", "[flight]") {
    EntityRegistry reg;
    Projectile* shell = add_shot(reg, {0, 10, 0}, {0, 5, 20});
    shell->ballistic_accel = -4.9f;
    for (int i = 0; i < 10; ++i) {
        fly(reg, *shell);
    }
    // One second: y = 10 + 5 - 4.9 / 2
    CHECK(shell->position().y == Approx(10 + 5 - 2.45f).margin(1e-3));
    CHECK(shell->position().z == Approx(20.0f).margin(1e-3));
    CHECK(shell->velocity.y == Approx(5 - 4.9f).margin(1e-4));
}

TEST_CASE("A shot lives to the tick nearest its lifetime, moves on it, and bursts there",
          "[flight]") {
    for (const auto& [lifetime, moves] : {std::pair{0.23f, 3.0f}, std::pair{0.27f, 4.0f}}) {
        INFO(lifetime);
        EntityRegistry reg;
        Projectile* shot = add_shot(reg, {0, 10, 0}, {0, 0, 10});
        shot->set_lifetime(lifetime, 1);
        u32 tick = 0;
        tick_until([&] { fly(reg, *shot, ++tick); }, "the shot's lifetime runs out", 10,
                   [&] { return shot->destroyed(); });
        CHECK(shot->position().z == Approx(moves));
    }
}

TEST_CASE("A rocket thrusts the way it faces, its speed capped", "[flight]") {
    EntityRegistry reg;
    // Facing +Z, drifting +X: the thrust adds along +Z only
    Projectile* rocket = add_shot(reg, {0, 10, 0}, {0, 0, 1});
    rocket->velocity = {2, 0, 0};
    rocket->acceleration = 10;
    rocket->max_speed = 0; // none: no cap
    fly(reg, *rocket);
    CHECK(rocket->velocity.x == Approx(2.0f));
    CHECK(rocket->velocity.z == Approx(1.0f));
    // The cap clamps the whole velocity
    rocket->max_speed = 1.5f;
    fly(reg, *rocket);
    CHECK(length(rocket->velocity) == Approx(1.5f));
    // At rest it sets off the way it faces (a nuke in its silo)
    Projectile* nuke = add_shot(reg, {0, 0, 0}, {0, 1, 0});
    nuke->velocity = {};
    nuke->acceleration = 3;
    fly(reg, *nuke);
    CHECK(nuke->velocity.y == Approx(0.3f));
}

TEST_CASE("A velocity-aligned shot turns after its velocity at a tenth of TurnRate a tick",
          "[flight]") {
    EntityRegistry reg;
    Projectile* shot = add_shot(reg, {0, 50, 0}, {0, 0, 10});
    shot->velocity_align = true;
    shot->ballistic_accel = -40;
    shot->turn_rate = 20;
    fly(reg, *shot);
    const Vector3 f = osc::sim::forward_of(shot->orientation());
    CHECK(angle_between(f, {0, 0, 1}) == Approx(2 * kDeg).margin(1e-4));
    // With no turn rate it keeps the facing it left with
    Projectile* still = add_shot(reg, {10, 50, 0}, {0, 0, 10});
    still->velocity_align = true;
    still->ballistic_accel = -40;
    fly(reg, *still);
    CHECK(angle_between(osc::sim::forward_of(still->orientation()), {0, 0, 1}) ==
          Approx(0.0f).margin(1e-5));
}

TEST_CASE("A velocity-aligned shot turns as retail's, bit for bit", "[flight]") {
    // Two of Inaino's fingers in retail 3599's /synclog, along the ground and rising: (w, x, y, z)
    // a tick from their first traced one.
    struct Case {
        u32 start[4];
        u32 velocity[3];
        f32 fall;
        std::vector<std::array<u32, 4>> rots;
    };
    const Case cases[] = {
        {{0xbe9e377c, 0, 0x3f737872, 0},
         {0xc10d1189, 0, 0xc1422a00},
         0.0f,
         {{0xbe9e377e, 0, 0x3f737872, 0},
          {0xbe9e3781, 0, 0x3f737872, 0},
          {0xbe9e3781, 0, 0x3f737874, 0},
          {0xbe9e3784, 0, 0x3f737874, 0},
          {0xbe9e3785, 0, 0x3f737874, 0},
          {0xbe9e3785, 0, 0x3f737876, 0},
          {0xbe9e3787, 0, 0x3f737876, 0},
          {0xbe9e378a, 0, 0x3f737876, 0},
          {0xbe9e3789, 0, 0x3f737878, 0},
          {0xbe9e378d, 0, 0x3f73787a, 0},
          {0xbe9e3791, 0, 0x3f73787c, 0},
          {0xbe9e3796, 0, 0x3f73787b, 0},
          {0xbe9e3795, 0, 0x3f73787d, 0},
          {0xbe9e3798, 0, 0x3f73787d, 0}}},
        {{0x3f4fd63d, 0xbefda0a1, 0xbe870f81, 0xbe24d12b},
         {0xc0a83be4, 0x418b1bbe, 0x40e78de0},
         -5.0f,
         {{0x3f50978d, 0xbefb22b8, 0xbe878d1e, 0xbe2332a4},
          {0x3f515ff7, 0xbef88423, 0xbe880f59, 0xbe217edf},
          {0x3f522fc5, 0xbef5c29a, 0xbe889663, 0xbe1fb463},
          {0x3f53073e, 0xbef2db96, 0xbe892265, 0xbe1dd191},
          {0x3f53e6ad, 0xbeefcc73, 0xbe89b39a, 0xbe1bd4a3},
          {0x3f54ce5e, 0xbeec9237, 0xbe8a4a29, 0xbe19bbb7},
          {0x3f55be96, 0xbee929bd, 0xbe8ae641, 0xbe1784c1},
          {0x3f56b791, 0xbee58f92, 0xbe8b880a, 0xbe152d83}}},
    };
    for (const Case& c : cases) {
        EntityRegistry reg;
        const auto bits = [](u32 b) { return std::bit_cast<f32>(b); };
        Projectile* shot = add_shot(
            reg, {0, 100, 0}, {bits(c.velocity[0]), bits(c.velocity[1]), bits(c.velocity[2])});
        shot->set_orientation(
            {bits(c.start[1]), bits(c.start[2]), bits(c.start[3]), bits(c.start[0])});
        reg.advance_coords();
        shot->velocity_align = true;
        shot->turn_rate = 360;
        shot->ballistic_accel = c.fall;
        for (const auto& want : c.rots) {
            fly(reg, *shot);
            const Quaternion q = shot->orientation();
            CHECK(std::bit_cast<u32>(q.w) == want[0]);
            CHECK(std::bit_cast<u32>(q.x) == want[1]);
            CHECK(std::bit_cast<u32>(q.y) == want[2]);
            CHECK(std::bit_cast<u32>(q.z) == want[3]);
        }
    }
}

TEST_CASE("A shot whose velocity is opposite its facing swings round about Y as retail's",
          "[flight]") {
    // Retail 3599, a TDFGauss01 facing +Z sent at (0, 0, -5) with TurnRate 100: (y, w) a tick.
    const u32 yw[][2] = {{0x3db27eb5, 0x3f7f069e}, {0x3e31d0d2, 0x3f7c1c5d},
                         {0x3e8483ed, 0x3f7746eb}, {0x3eaf1d43, 0x3f708fb3},
                         {0x3ed8616c, 0x3f6803cb}, {0x3f000000, 0x3f5db3d9},
                         {0x3f12d5e8, 0x3f51b3f5}, {0x3f248dbb, 0x3f441b80}};
    EntityRegistry reg;
    Projectile* shot = add_shot(reg, {0, 50, 0}, {0, 0, 5});
    shot->velocity = {0, 0, -5};
    shot->velocity_align = true;
    shot->turn_rate = 100;
    for (const auto& want : yw) {
        fly(reg, *shot);
        const Quaternion q = shot->orientation();
        CHECK(q.x == 0.0f);
        CHECK(std::bit_cast<u32>(q.y) == want[0]);
        CHECK(q.z == 0.0f);
        CHECK(std::bit_cast<u32>(q.w) == want[1]);
    }
}

TEST_CASE("A homing shot turns toward its target at a tenth of TurnRate a tick", "[flight]") {
    EntityRegistry reg;
    const EntityId target = add_unit(reg, {100, 10, 0});
    Projectile* missile = add_shot(reg, {0, 10, 0}, {0, 0, 20});
    missile->tracking = true;
    missile->target_entity_id = target;
    missile->has_target_position = true;
    missile->turn_rate = 90; // 9 degrees a tick
    missile->acceleration = 0;
    fly(reg, *missile);
    const Vector3 f = osc::sim::forward_of(missile->orientation());
    CHECK(angle_between(f, {0, 0, 1}) == Approx(9 * kDeg).margin(1e-4));
    CHECK(f.x > 0);
    // Not a velocity-aligned one: its velocity is as it was (no thrust)
    CHECK(missile->velocity.z == Approx(20.0f));
    // A velocity-aligned one keeps what of its velocity lies along its facing
    missile->velocity_align = true;
    const Vector3 before = missile->velocity;
    fly(reg, *missile);
    const Vector3 g = osc::sim::forward_of(missile->orientation());
    const f32 along = before.x * g.x + before.y * g.y + before.z * g.z;
    CHECK(missile->velocity.x == Approx(g.x * along).margin(1e-4));
    CHECK(missile->velocity.z == Approx(g.z * along).margin(1e-4));
}

TEST_CASE("A homing shot whose target is gone stops tracking", "[flight]") {
    EntityRegistry reg;
    const EntityId target = add_unit(reg, {100, 10, 0});
    Projectile* missile = add_shot(reg, {0, 10, 0}, {0, 0, 20});
    missile->tracking = true;
    missile->target_entity_id = target;
    missile->has_target_position = true;
    missile->turn_rate = 90;
    fly(reg, *missile);
    reg.destroy(*reg.find(target));
    reg.purge_destroyed();
    const Quaternion facing = missile->orientation();
    fly(reg, *missile);
    CHECK_FALSE(missile->tracking);
    CHECK_FALSE(missile->has_live_target(reg));
    // Without the latch it turned no further
    CHECK(angle_between(osc::sim::forward_of(missile->orientation()),
                        osc::sim::forward_of(facing)) == Approx(0.0f).margin(1e-5));

    // With it (a target on the ground), it turned once more at the last aim
    const EntityId tank = add_unit(reg, {100, 10, 0});
    static_cast<Unit*>(reg.find(tank))->set_layer("Land");
    Projectile* second = add_shot(reg, {0, 10, 0}, {0, 0, 20});
    second->tracking = true;
    second->target_entity_id = tank;
    second->has_target_position = true;
    second->turn_rate = 90;
    second->arm_lost_target_aim(reg);
    CHECK(second->keep_last_aim);
    fly(reg, *second);
    reg.destroy(*reg.find(tank));
    reg.purge_destroyed();
    const Quaternion was = second->orientation();
    fly(reg, *second);
    CHECK_FALSE(second->tracking);
    CHECK(angle_between(osc::sim::forward_of(second->orientation()), osc::sim::forward_of(was)) ==
          Approx(9 * kDeg).margin(1e-3));
}

TEST_CASE("Only a target neither in the air nor under the water arms the latch", "[flight]") {
    EntityRegistry reg;
    const EntityId plane = add_unit(reg, {100, 30, 0});
    static_cast<Unit*>(reg.find(plane))->set_layer("Air");
    Projectile* aa = add_shot(reg, {0, 10, 0}, {0, 0, 20});
    aa->tracking = true;
    aa->target_entity_id = plane;
    aa->arm_lost_target_aim(reg);
    CHECK_FALSE(aa->keep_last_aim);
    // Nor does a shot that doesn't track
    const EntityId tank = add_unit(reg, {100, 10, 0});
    Projectile* shell = add_shot(reg, {0, 10, 0}, {0, 0, 20});
    shell->target_entity_id = tank;
    shell->arm_lost_target_aim(reg);
    CHECK_FALSE(shell->keep_last_aim);
}

TEST_CASE("A leading shot aims where its target will be", "[flight]") {
    EntityRegistry reg;
    // Its target 100 ahead, crossing at 10/s; the shot's top speed 50:
    // about 2 s to get there, so about 20 to the side
    const EntityId target = add_unit(reg, {0, 10, 100});
    static_cast<Unit*>(reg.find(target))->set_velocity({10, 0, 0});
    Projectile* missile = add_shot(reg, {0, 10, 0}, {0, 0, 20});
    missile->tracking = true;
    missile->lead_target = true;
    missile->target_entity_id = target;
    missile->has_target_position = true;
    missile->turn_rate = 3600; // turns all the way
    missile->max_speed = 50;
    fly(reg, *missile);
    const Vector3 f = osc::sim::forward_of(missile->orientation());
    // t1 = 100 / 50 = 2 -> (20, 10, 100); t2 = |P - that| / 50
    const f32 t2 = std::sqrt(20.0f * 20.0f + 100.0f * 100.0f) / 50.0f;
    CHECK(f.x / f.z == Approx(10.0f * t2 / 100.0f).margin(1e-3));
}

TEST_CASE("Zig-zag: an offset redrawn every ZigZagFrequency, kept above the ground", "[flight]") {
    EntityRegistry reg;
    const EntityId target = add_unit(reg, {0, 10, 1000});
    Projectile* missile = add_shot(reg, {0, 10, 0}, {0, 0, 20});
    missile->tracking = true;
    missile->target_entity_id = target;
    missile->has_target_position = true;
    missile->turn_rate = 3600;
    missile->max_speed = 20;
    missile->max_zig_zag = 5;
    missile->zig_zag_freq = 0.2f; // 2 ticks
    fly(reg, *missile, 7);
    const Vector3 first = missile->zig_zag_offset;
    CHECK(missile->zig_zag_next_tick == 9);
    CHECK(std::abs(first.x) <= 5.0f);
    CHECK(std::abs(first.z) <= 5.0f);
    CHECK((first.x != 0.0f || first.z != 0.0f));
    // Not redrawn before its tick, redrawn on it
    fly(reg, *missile, 8);
    CHECK(missile->zig_zag_offset.x == first.x);
    fly(reg, *missile, 9);
    CHECK(missile->zig_zag_offset.x != first.x);
    CHECK(missile->zig_zag_next_tick == 11);
    // It steered at a point its top speed ahead plus the offset; never
    // lower than that point
    const Vector3 f = osc::sim::forward_of(missile->orientation());
    CHECK(f.y >= -1e-4f);
}

TEST_CASE("A spinning shot turns in its own frame, about its forward axis if aligned", "[flight]") {
    EntityRegistry reg;
    Projectile* shot = add_shot(reg, {0, 10, 0}, {0, 0, 20});
    shot->velocity_align = true;
    shot->angular_velocity = {3, 4, 0}; // rate 5, reprojected onto forward
    fly(reg, *shot);
    CHECK(shot->angular_velocity.x == Approx(0.0f));
    CHECK(shot->angular_velocity.z == Approx(5.0f));
    // It still faces ahead, rolled half a radian
    CHECK(angle_between(osc::sim::forward_of(shot->orientation()), {0, 0, 1}) ==
          Approx(0.0f).margin(1e-4));
    const Vector3 up = osc::sim::quat_rotate(shot->orientation(), Vector3{0, 1, 0});
    CHECK(std::atan2(-up.x, up.y) == Approx(0.5f).margin(1e-4));
}

TEST_CASE("An upright spinning shot faces as retail's, bit for bit", "[flight]") {
    // UnitTeleport01_proj (RotationalVelocity 50, StayUpright) in retail 3599's /synclog: its
    // (w, y) after 21, 71, 121 and 171 ticks, at the two rates its draws come to.
    struct Case {
        u32 rate;
        u32 wy[4][2];
    };
    const Case cases[] = {
        {0x3f5f66f3,
         {{0x3f1bd7c4, 0x3f4b1939},
          {0x3f7fc1a1, 0xbd32a93a},
          {0x3f098c8b, 0xbf57e874},
          {0x3ec3eee8, 0x3f6c8368}}},
        {0x3f5f66f2,
         {{0x3f1bd7ca, 0x3f4b1936},
          {0x3f7fc1a1, 0xbd32aaa2},
          {0xbf098c73, 0x3f57e883},
          {0x3ec3ef27, 0x3f6c835b}}},
    };
    for (const Case& c : cases) {
        EntityRegistry reg;
        Projectile* shot = add_shot(reg, {0, 10, 0}, {0, 0, 0});
        shot->stay_upright = true;
        shot->angular_velocity = {0, std::bit_cast<f32>(c.rate), 0};
        const u32 at[] = {21, 71, 121, 171};
        size_t k = 0;
        for (u32 tick = 1; tick <= 171; ++tick) {
            fly(reg, *shot, tick);
            if (tick != at[k]) {
                continue;
            }
            const Quaternion q = shot->orientation();
            CHECK(std::bit_cast<u32>(q.w) == c.wy[k][0]);
            CHECK(std::bit_cast<u32>(q.y) == c.wy[k][1]);
            CHECK(std::bit_cast<u32>(q.x) == 0u);
            CHECK(std::bit_cast<u32>(q.z) == 0u);
            ++k;
        }
    }
}

TEST_CASE("A free spin turns the facing lane by lane as MotionTick's", "[flight]") {
    EntityRegistry reg;
    Projectile* shot = add_shot(reg, {0, 10, 0}, {0, 0, 0});
    shot->angular_velocity = {2.0f, -3.0f, 4.5f};
    for (u32 tick = 1; tick <= 10; ++tick) {
        fly(reg, *shot, tick);
    }
    const Quaternion q = shot->orientation();
    CHECK(std::bit_cast<u32>(q.w) == 0xbf777f5bu);
    CHECK(std::bit_cast<u32>(q.x) == 0x3db58d00u);
    CHECK(std::bit_cast<u32>(q.y) == 0xbe0829bcu);
    CHECK(std::bit_cast<u32>(q.z) == 0x3e4c3ea1u);
}
