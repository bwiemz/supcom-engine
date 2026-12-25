// A winged aircraft's attack runs (sim/air_combat): Moho's bomb release
// point and gate, and the combat state machine's transitions
// (docs/plans/2026-10-05-air-attack-runs-design.md).

#include <catch2/catch_test_macros.hpp>

#include "sim/air_combat.hpp"
#include "sim/flight_math.hpp"
#include "sim/manipulator.hpp"
#include "sim/sim_random.hpp"
#include "sim/unit.hpp"
#include "support/moho_predict.hpp"

#include <catch2/generators/catch_generators.hpp>

#include <cmath>
#include <optional>

using osc::f32;
using osc::u32;
using osc::sim::AirCombatMode;
using osc::sim::AirCombatRules;
using osc::sim::AirCombatState;
using osc::sim::AirTacticsInput;
using osc::sim::Quaternion;
using osc::sim::SimRandom;
using osc::sim::Unit;
using osc::sim::Vector3;

namespace {

/// A UEF T1 bomber's rules (UEA0103's blueprint).
AirCombatRules bomber_rules() {
    AirCombatRules r;
    r.winged = true;
    r.min_airspeed = 10.0f;
    r.combat_turn_speed = 0.7f;
    r.tight_turn_multiplier = 0.0f;
    r.engage_distance = 50.0f;
    r.break_off_trigger = 20.0f;
    r.break_off_distance = 18.0f;
    r.break_off_if_near_new_target = true;
    return r;
}

/// The bomber at the origin, 18 up, nose north (+z), the target `ahead`
/// along z (negative: behind), `side` across.
AirTacticsInput at_range(f32 ahead, f32 side = 0.0f, u32 tick = 100) {
    AirTacticsInput in;
    in.position = {0.0f, 18.0f, 0.0f};
    in.nose = {0.0f, 0.0f, 1.0f};
    in.target = {side, 0.0f, ahead};
    in.tick = tick;
    in.max_airspeed = 10.0f;
    in.break_off_trigger = 20.0f;
    in.break_off_distance = 18.0f;
    return in;
}

AirCombatMode mode(const AirCombatState& st) {
    return static_cast<AirCombatMode>(st.state);
}

} // namespace

TEST_CASE("calc_bomb_drop: the point a bomb with the aircraft's velocity leaves from",
          "[air_combat]") {
    // 18 up at 10 a second: t = sqrt(36 / 4.9), released 10 t short.
    const auto release = osc::sim::calc_bomb_drop({10.0f, 0.0f, 0.0f}, {0.0f, 18.0f, 0.0f},
                                                  {40.0f, 0.0f, 0.0f}, 4.9f);
    REQUIRE(release);
    CHECK(std::fabs(release->x - (40.0f - 10.0f * std::sqrt(36.0f / 4.9f))) < 1e-3f);
    CHECK(std::fabs(release->z) < 1e-6f);
    // Climbing at 2 a second takes the speed's size (Moho's |v.up|).
    const auto climbing = osc::sim::calc_bomb_drop({10.0f, 2.0f, 0.0f}, {0.0f, 18.0f, 0.0f},
                                                   {40.0f, 0.0f, 0.0f}, 4.9f);
    REQUIRE(climbing);
    const f32 t = (2.0f + std::sqrt(2.0f * 18.0f * 4.9f + 4.0f)) / 4.9f;
    CHECK(std::fabs(climbing->x - (40.0f - 10.0f * t)) < 1e-3f);
    // Below its target, nothing falls to it.
    CHECK_FALSE(osc::sim::calc_bomb_drop({10.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f},
                                         {40.0f, 18.0f, 0.0f}, 4.9f));
}

TEST_CASE("bomb_release_ok: CanFire's windows, BombDropThreshold and twice it", "[air_combat]") {
    const Vector3 pos{0.0f, 18.0f, 0.0f};
    const Vector3 north{0.0f, 0.0f, 1.0f};
    const Vector3 target{0.0f, 0.0f, 27.0f};
    const auto ok = [&](f32 release_z, const Vector3& at, const Vector3& forward) {
        return osc::sim::bomb_release_ok(pos, forward, {0.0f, 0.0f, release_z}, at, 3.0f);
    };
    CHECK(ok(2.9f, target, north));
    CHECK_FALSE(ok(3.0f, target, north));
    CHECK(ok(-3.0f, target, north));
    CHECK(ok(-5.9f, target, north));
    CHECK_FALSE(ok(-6.0f, target, north));
    CHECK(ok(-4.0f, {0.0f, 0.0f, 0.866f}, north));
    CHECK_FALSE(ok(-4.0f, {0.0f, 0.0f, 0.8f}, north));
    CHECK(ok(-4.0f, {0.0f, 0.0f, 1.0f}, north));
    CHECK_FALSE(ok(-4.0f, {0.0f, 0.0f, 1.0f}, {0.0f, 0.6f, 0.8f}));
}

TEST_CASE(
    "predict_ahead: PredictAheadBomb's sums, a tick's velocity turned each tick by its body's "
    "spin",
    "[air_combat]") {
    const f32 seconds = GENERATE(1.0f, 2.7f, 2.75f);
    const bool turning = GENERATE(true, false);
    INFO(seconds << " s, " << (turning ? "turning" : "straight"));
    Unit u;
    u.set_motion_type("RULEUMT_Air");
    u.set_layer("Air");
    u.set_air_spin(turning ? Vector3{0.013f, 0.021f, -0.008f} : Vector3{});
    osc::test::move_a_tick(u, {60.3f, 28.1f, 41.7f}, {61.55f, 28.0f, 42.36f},
                           osc::sim::euler_to_quat(1.1f, 0.2f, 0.45f));
    const Vector3 want = osc::test::predict_flier(u, seconds);
    const Vector3 got = osc::sim::predict_ahead(u, seconds);
    CHECK(got.x == want.x);
    CHECK(got.y == 28.0f);
    CHECK(got.z == want.z);
}

TEST_CASE("predict_ahead: 2.7 seconds are 27 steps, 2.75 a half one more", "[air_combat]") {
    const auto [seconds, last] = GENERATE(table<f32, f32>({{2.7f, 0.0f}, {2.75f, 0.5f}}));
    INFO(seconds << " s");
    Unit u;
    u.set_motion_type("RULEUMT_Air");
    u.set_layer("Air");
    osc::test::move_a_tick(u, {-1.3f, 18.0f, 0.0f}, {0.0f, 18.0f, 0.0f}, Quaternion{});
    f32 x = 0.0f;
    for (int step = 0; step < 27; ++step) {
        x += 1.3f;
    }
    x += 1.3f * last;
    CHECK(osc::sim::predict_ahead(u, seconds).x == x);
}

TEST_CASE("predict_ahead: a tilted body turns by GetImpulse's y, not by its yaw rate through its "
          "own axes",
          "[air_combat]") {
    int apart = 0;
    for (int i = 1; i <= 20; ++i) {
        INFO("spin " << i);
        const f32 k = 0.017f * static_cast<f32>(i);
        Unit u;
        u.set_motion_type("RULEUMT_Air");
        u.set_layer("Air");
        u.set_air_spin({0.53f * k, 0.37f * k, -0.21f * k});
        osc::test::move_a_tick(u, {-1.25f, 18.0f, -0.66f}, {0.0f, 18.0f, 0.0f},
                               osc::sim::euler_to_quat(2.3f, -0.3f, 0.7f));
        const Vector3 want = osc::test::predict_flier(u, 2.7f);
        const Vector3 by_yaw = osc::test::predict_ahead_bomb(u.position(), {1.25f, 0.0f, 0.66f},
                                                             u.air_turn_rate(), 2.7f);
        apart += want.x != by_yaw.x || want.z != by_yaw.z;
        const Vector3 got = osc::sim::predict_ahead(u, 2.7f);
        CHECK(got.x == want.x);
        CHECK(got.z == want.z);
    }
    CHECK(apart > 0);
}

TEST_CASE("predict_ahead: a unit without a motion stays where it is", "[air_combat]") {
    const std::string motion =
        GENERATE("RULEUMT_None", "RULEUMT_Special", "RULEUMT_Air", "RULEUMT_Land");
    INFO(motion);
    Unit u;
    u.set_motion_type(motion);
    u.set_layer(motion == "RULEUMT_Air" ? "Air" : "Land");
    osc::test::move_a_tick(u, {9.5f, 5.0f, 20.0f}, {10.0f, 5.0f, 20.0f}, Quaternion{});
    u.set_velocity({5.0f, 0.0f, 0.0f});
    const bool moves = motion == "RULEUMT_Air" || motion == "RULEUMT_Land";
    const Vector3 at = osc::sim::predict_ahead(u, 1.0f);
    CHECK(at.x == (moves ? 15.0f : 10.0f));
    CHECK(at.y == 5.0f);
    CHECK(at.z == 20.0f);
}

TEST_CASE("air_tactics: Moho's combat state machine", "[air_combat]") {
    const AirCombatRules r = bomber_rules();
    SimRandom rng(7);

    SECTION("a target ahead is a run") {
        AirCombatState st;
        osc::sim::air_tactics(st, r, at_range(40.0f), rng);
        CHECK(mode(st) == AirCombatMode::Combat);
    }
    SECTION("a target to the side is a turn, held 3 to 6 seconds") {
        AirCombatState st;
        osc::sim::air_tactics(st, r, at_range(10.0f, 40.0f), rng);
        const auto m = mode(st);
        CHECK((m == AirCombatMode::CombatTurn || m == AirCombatMode::CombatTurnB ||
               m == AirCombatMode::Realign));
        CHECK(st.timeout_tick >= 130);
        CHECK(st.timeout_tick < 160);
    }
    SECTION("closing within BreakOffTrigger (3-D) breaks off, straight on for a while") {
        AirCombatState st;
        st.state = static_cast<osc::u8>(AirCombatMode::Combat);
        osc::sim::air_tactics(st, r, at_range(5.0f), rng); // 18.7 away
        CHECK(mode(st) == AirCombatMode::BreakOff);
        // [ceil(18 / 10 * 10), int(18 * 1.5)) ticks
        CHECK(st.timeout_tick >= 118);
        CHECK(st.timeout_tick < 127);
        // It holds the break-off while it lasts, even lined up.
        osc::sim::air_tactics(st, r, at_range(40.0f, 0.0f, 110), rng);
        CHECK(mode(st) == AirCombatMode::BreakOff);
    }
    SECTION("a new target already close breaks off at once") {
        AirCombatState st;
        osc::sim::air_tactics(st, r, at_range(10.0f), rng);
        CHECK(mode(st) == AirCombatMode::BreakOff);
    }
    SECTION("ten seconds of turning force a break-off") {
        AirCombatState st;
        st.state = static_cast<osc::u8>(AirCombatMode::CombatTurnB);
        st.sustained_turn_ticks = 101;
        osc::sim::air_tactics(st, r, at_range(10.0f, 40.0f), rng);
        CHECK(mode(st) == AirCombatMode::BreakOff);
    }
    SECTION("an aircraft ahead, going its way, is a chase that ends when it falls behind") {
        AirCombatState st;
        AirTacticsInput in = at_range(60.0f);
        in.target_in_air = true;
        in.target_moved = true;
        in.target_forward = {0.0998334f, 0.0f, 0.9950042f};
        osc::sim::air_tactics(st, r, in, rng);
        CHECK(mode(st) == AirCombatMode::NormalTurn);
        osc::sim::air_tactics(st, r, at_range(-30.0f, 5.0f), rng);
        CHECK(mode(st) == AirCombatMode::BreakOff);
    }
}

TEST_CASE(
    "air_tactics: a target is before the nose by Moho's sums, a last bit either side of 0.866",
    "[air_combat]") {
    const auto [target, nose, ahead] = GENERATE(table<Vector3, Vector3, bool>(
        {{{48.4f, 2.3f, 8.8f}, {0x1.8670fcp-1f, 0.0f, 0x1.4b359p-1f}, true},
         {{-57.2f, 2.8f, 55.9f}, {-0x1.f00d06p-1f, 0.0f, 0x1.fb306p-3f}, false}}));
    INFO((ahead ? "just over" : "at it"));
    const AirCombatRules r = bomber_rules();
    SimRandom rng(7);
    AirCombatState st;
    AirTacticsInput in = at_range(0.0f);
    in.target = target;
    in.nose = nose;
    osc::sim::air_tactics(st, r, in, rng);
    CHECK((mode(st) == AirCombatMode::Combat) == ahead);
}

TEST_CASE("air_tactics: BreakOffTrigger is met by Moho's distance, (x + z) + y", "[air_combat]") {
    const bool nearer = GENERATE(false, true);
    INFO((nearer ? "a bit nearer" : "at 20"));
    const AirCombatRules r = bomber_rules();
    SimRandom rng(7);
    AirCombatState st;
    st.state = static_cast<osc::u8>(AirCombatMode::Combat);
    AirTacticsInput in = at_range(0.0f);
    in.target = {4.9f, 2.5f, nearer ? 11.65f : 0x1.74d2f2p+3f};
    in.nose = osc::sim::normalized_moho({in.target.x, 0.0f, in.target.z});
    osc::sim::air_tactics(st, r, in, rng);
    CHECK(mode(st) == (nearer ? AirCombatMode::BreakOff : AirCombatMode::Combat));
}

TEST_CASE("air_run_want: a run asks its direction times its distance, each in Moho's order, and a "
          "mobile target's predicted place",
          "[air_combat]") {
    AirCombatRules r = bomber_rules();
    AirTacticsInput in = at_range(0.0f);
    in.position = {30.7f, 18.3f, 41.9f};
    in.target = {77.13f, 2.9f, 12.61f};
    in.max_airspeed = 12.5f;
    const f32 dx = in.target.x - in.position.x;
    const f32 dy = in.target.y - in.position.y;
    const f32 dz = in.target.z - in.position.z;
    const f32 dist = std::sqrt((dx * dx + dz * dz) + dy * dy);
    const f32 inv = 1.0f / dist;
    const Vector3 way{dx * inv * dist, 0.0f, dz * inv * dist};
    REQUIRE((way.x != dx || way.z != dz));
    const auto asks = [&](AirCombatMode m, const std::optional<Vector3>& ahead, Vector3 want,
                          f32 length) {
        INFO("state " << static_cast<int>(m));
        const osc::sim::AirRunWant got = osc::sim::air_run_want(m, r, in, ahead);
        CHECK(got.velocity.x == want.x);
        CHECK(got.velocity.z == want.z);
        CHECK(got.length == length);
    };
    const Vector3 there{80.2f, 2.9f, 15.7f};
    const Vector3 to{there.x - in.position.x, 0.0f, there.z - in.position.z};
    asks(AirCombatMode::Combat, std::nullopt, way, 12.5f);
    asks(AirCombatMode::Combat, there, to, 12.5f);
    asks(AirCombatMode::NormalTurn, there, to, 12.5f);
    asks(AirCombatMode::CombatTurn, there, way, 10.0f);
    asks(AirCombatMode::CombatTurnB, there, way, 10.0f);
    asks(AirCombatMode::Realign, there, way, 12.5f);
}

TEST_CASE("air_run_want: a chase flies as fast as its target is far, at least MinAirspeed",
          "[air_combat]") {
    const bool near = GENERATE(false, true);
    INFO((near ? "near" : "20 away"));
    const AirCombatRules r = bomber_rules();
    AirTacticsInput in = at_range(0.0f);
    in.target = near ? Vector3{1.0f, 18.0f, 5.0f} : Vector3{4.9f, 2.5f, 0x1.74d2f2p+3f};
    in.target_in_air = true;
    const auto length = [&](AirCombatMode m) {
        return osc::sim::air_run_want(m, r, in, in.target).length;
    };
    in.max_airspeed = 15.0f;
    CHECK(length(AirCombatMode::NormalTurn) == 15.0f);
    in.target_moved = true;
    CHECK(length(AirCombatMode::NormalTurn) == (near ? 10.0f : 20.0f));
    CHECK(length(AirCombatMode::Combat) == 15.0f);
}
