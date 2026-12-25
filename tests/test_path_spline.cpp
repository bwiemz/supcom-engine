// Moho's path spline (faf-re CAiPathSpline::Generate), against retail's drive
// grid probe: a unit's position each tick as it follows the spline.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "core/dmath.hpp"
#include "sim/path_spline.hpp"

#include <cmath>
#include <string>
#include <vector>

using osc::f32;
using osc::sim::Vector3;
using osc::sim::path::Node;
using osc::sim::path::PathType;
using osc::sim::path::Pose;
using osc::sim::path::Spline;
using osc::sim::path::SplineUnit;
using osc::sim::path::SplineWorld;

namespace {

constexpr f32 kPi = 3.14159265358979f;

/// A unit's heading as the probe logs it (degrees, 0 toward +z).
Vector3 facing(f32 degrees) {
    const f32 r = degrees * kPi / 180.0f;
    return {osc::dmath::sin(r), 0, osc::dmath::cos(r)};
}

/// The nodes a unit stands on, tick by tick, following its spline as Moho's
/// steering does: generated afresh, then again from its continuation at its
/// last node, `ticks` of them.
std::vector<Node> follow(const SplineUnit& u, const Pose& pose, const Vector3& to, int ticks) {
    Spline s;
    const SplineWorld world;
    s.generate(u, pose, to, PathType::Normal, false, false, world);
    std::vector<Node> out;
    for (int t = 0; t < ticks; ++t) {
        if (!s.empty() && s.at_end()) s.generate(u, pose, to, PathType::Normal, true, false, world);
        const Node* n = s.advance();
        if (!n) break;
        out.push_back(*n);
    }
    return out;
}

std::string near(const std::vector<Node>& got, const std::vector<f32>& want_z, f32 x, f32 tol) {
    if (got.size() < want_z.size()) return "only " + std::to_string(got.size()) + " nodes";
    for (size_t i = 0; i < want_z.size(); ++i) {
        if (std::fabs(got[i].position.z - want_z[i]) > tol ||
            std::fabs(got[i].position.x - x) > tol * 20) {
            return "node " + std::to_string(i) + ": " + std::to_string(got[i].position.x) + ", " +
                   std::to_string(got[i].position.z) + " not z " + std::to_string(want_z[i]);
        }
    }
    return "";
}

} // namespace

TEST_CASE("A Striker's spline to a goal 1.85 ahead is retail's, tick by tick", "[spline]") {
    // uel0201: pivots, so drives forward; accelerates and brakes at 3.4.
    SplineUnit u;
    u.max_speed = 3.4f;
    u.max_accel = 3.4f;
    u.max_brake = 3.4f;
    u.turn_rate = 90;
    u.rotate_on_spot = true;
    u.rotate_threshold = 0.1f;
    u.backup_distance = 2.7f;
    u.size_x = 0.7f;
    u.size_z = 0.9f;
    u.top_speed = 3.4f;
    Pose pose;
    pose.position = {657.5f, 0, 106.354f};
    pose.forward = facing(180);
    // Retail (drivegrid, uel0201 leg 3) from the tick it set off to the tick its
    // move ended in the goal's cell: 2.38, 2.48, 2.13 at the top.
    const std::vector<f32> retail{106.320f, 106.252f, 106.150f, 106.014f, 105.844f,
                                  105.640f, 105.402f, 105.154f, 104.941f};
    const auto got = follow(u, pose, {657.5f, 0, 104.5f}, 12);
    CHECK(near(got, retail, 657.5f, 0.002f).empty());
    INFO(near(got, retail, 657.5f, 0.002f));
}

TEST_CASE("A scout backs up tail first to a goal just behind it, as retail's", "[spline]") {
    // uel0101: reverses (MaxSpeedReverse 4.5) and doesn't pivot; its goal 1.7
    // behind is inside its BackUpDistance of 2.
    SplineUnit u;
    u.max_speed = 4.5f;
    u.max_speed_reverse = 4.5f;
    u.max_accel = 4.5f;
    u.max_brake = 4.5f;
    u.turn_rate = 90;
    u.turn_radius = 5;
    u.rotate_threshold = 0.5f;
    u.backup_distance = 2;
    u.size_x = 0.35f;
    u.size_z = 0.65f;
    u.top_speed = 4.5f;
    Pose pose;
    pose.position = {615.537f, 0, 106.201f};
    pose.forward = facing(-7.13f);
    // Retail (drivegrid, uel0101 leg 3): its tail swung onto the goal in a tick
    // (heading 1.26), then straight back.
    const std::vector<f32> retail{106.156f, 106.066f, 105.931f, 105.751f,
                                  105.526f, 105.256f, 105.031f, 104.851f};
    const auto got = follow(u, pose, {615.5f, 0, 104.5f}, 12);
    CHECK(near(got, retail, 615.52f, 0.002f).empty());
    INFO(near(got, retail, 615.52f, 0.002f));
    REQUIRE(!got.empty());
    // Facing as retail's after its first tick: 1.26 degrees.
    const f32 heading = osc::dmath::atan2(got[0].direction.x, got[0].direction.z) * 180.0f / kPi;
    CHECK(std::fabs(heading - 1.26f) < 0.05f);
}

TEST_CASE("A spline holds 20 nodes and carries on from its continuation", "[spline]") {
    SplineUnit u;
    u.max_speed = 3.4f;
    u.max_accel = 3.4f;
    u.max_brake = 3.4f;
    u.turn_rate = 90;
    u.top_speed = 3.4f;
    Pose pose;
    Spline s;
    const SplineWorld world;
    s.generate(u, pose, {0, 0, 40}, PathType::Normal, false, false, world);
    REQUIRE(s.nodes().size() == 20);
    const Vector3 last = s.nodes().back().position;
    const Vector3 before = s.nodes()[18].position;
    s.generate(u, pose, {0, 0, 40}, PathType::Normal, true, false, world);
    REQUIRE(!s.nodes().empty());
    // The new spline starts again from before the old one's last node, so its
    // first node is that one.
    CHECK(std::fabs(s.nodes()[0].position.z - last.z) < 1e-5f);
    CHECK(s.nodes()[0].position.z > before.z);
}

TEST_CASE("A mode 4 spline brakes at twice its brake and ends past its sixth node", "[spline]") {
    // CAiPathSpline::Update: a Striker going 3.4 forward, told to hold for a unit crossing.
    SplineUnit u;
    u.max_speed = 3.4f;
    u.max_accel = 3.4f;
    u.max_brake = 3.4f;
    u.turn_rate = 90;
    u.top_speed = 3.4f;
    Pose pose;
    pose.velocity = {0, 0, 0.34f};
    Spline s;
    s.brake(u, pose, 4, SplineWorld{});
    const auto& n = s.nodes();
    // Steps of 0.34 less 0.068 a tick: 0.272, 0.204, 0.136, 0.068, then still; it ends on
    // the still node pushed once it has more than five (the count is taken before the push).
    REQUIRE(n.size() == 7);
    const std::vector<f32> want{0.272f, 0.476f, 0.612f, 0.680f, 0.680f, 0.680f, 0.680f};
    for (size_t i = 0; i < want.size(); ++i) CHECK(std::fabs(n[i].position.z - want[i]) < 1e-5f);
}

TEST_CASE("SplineWorld function-pointer callbacks set node heights and handle blocking",
          "[spline]") {
    struct WorldCtx {
        f32 wall_z = 1000.0f;
        int height_calls = 0;
        int wont_fit_calls = 0;
        int blocked_calls = 0;
    };
    const auto height_fn = [](const void* raw, f32 x, f32 z) -> f32 {
        auto* ctx = const_cast<WorldCtx*>(static_cast<const WorldCtx*>(raw));
        ++ctx->height_calls;
        return 5.0f + 0.1f * x + 0.05f * z;
    };
    const auto wont_fit_fn = [](const void* raw, f32 /*x*/, f32 z) -> bool {
        auto* ctx = const_cast<WorldCtx*>(static_cast<const WorldCtx*>(raw));
        ++ctx->wont_fit_calls;
        return z >= ctx->wall_z;
    };
    const auto blocked_fn = [](const void* raw, f32 /*x*/, f32 z) -> bool {
        auto* ctx = const_cast<WorldCtx*>(static_cast<const WorldCtx*>(raw));
        ++ctx->blocked_calls;
        return z >= ctx->wall_z;
    };

    SplineUnit u;
    u.max_speed = 3.4f;
    u.max_accel = 3.4f;
    u.max_brake = 3.4f;
    u.turn_rate = 90.0f;
    u.turn_radius = 4.0f;
    u.rotate_on_spot = false;
    u.size_x = 0.7f;
    u.size_z = 0.9f;
    u.top_speed = 3.4f;

    Pose pose;
    pose.position = {10.0f, 0.0f, 10.0f};
    pose.forward = {0.0f, 0.0f, 1.0f};
    pose.velocity = {0.0f, 0.0f, 0.34f};

    WorldCtx ctx;
    ctx.wall_z = 11.2f;
    SplineWorld world;
    world.ctx = &ctx;
    world.wont_fit = wont_fit_fn;
    world.blocked = blocked_fn;
    world.height = height_fn;

    // Destination off to the side so alignment < kForwardAlignedCos and wont_fit/blocked are
    // queried.
    Spline s;
    s.generate(u, pose, {30.0f, 0.0f, 10.0f}, PathType::Normal, false, false, world);
    REQUIRE_FALSE(s.nodes().empty());
    CHECK(ctx.height_calls > 0);
    CHECK(ctx.wont_fit_calls > 0);
    for (const Node& node : s.nodes()) {
        const f32 expected_y = 5.0f + 0.1f * node.position.x + 0.05f * node.position.z;
        CHECK(std::fabs(node.position.y - expected_y) < 1e-5f);
    }

    // With wont_fit passing and a wide-turning unit (turn_radius > turn_rate), blocked is queried.
    SplineUnit u_wide = u;
    u_wide.turn_rate = 20.0f;
    u_wide.turn_radius = 25.0f;
    WorldCtx blk_ctx;
    blk_ctx.wall_z = 10.5f;
    SplineWorld blk_world;
    blk_world.ctx = &blk_ctx;
    blk_world.wont_fit = [](const void* raw, f32, f32) -> bool {
        auto* c = const_cast<WorldCtx*>(static_cast<const WorldCtx*>(raw));
        ++c->wont_fit_calls;
        return false;
    };
    blk_world.blocked = blocked_fn;
    blk_world.height = height_fn;
    Spline sb;
    sb.generate(u_wide, pose, {30.0f, 0.0f, 10.0f}, PathType::Normal, false, false, blk_world);
    REQUIRE_FALSE(sb.nodes().empty());
    CHECK(blk_ctx.wont_fit_calls > 0);
    CHECK(blk_ctx.blocked_calls > 0);

    // Brake with height-only callback (null wont_fit and blocked).
    WorldCtx brake_ctx;
    SplineWorld brake_world;
    brake_world.ctx = &brake_ctx;
    brake_world.height = height_fn;
    Spline b;
    b.brake(u, pose, 4, brake_world);
    REQUIRE(b.nodes().size() == 7);
    CHECK(brake_ctx.height_calls == 7);
    for (const Node& node : b.nodes()) {
        const f32 expected_y = 5.0f + 0.1f * node.position.x + 0.05f * node.position.z;
        CHECK(std::fabs(node.position.y - expected_y) < 1e-5f);
    }
}

TEST_CASE("Spline::brake terminates cleanly when accel_mult is zero", "[path][spline]") {
    SplineUnit u;
    u.max_speed = 4.0f;
    u.top_speed = 4.0f;
    u.max_accel = 2.0f;
    u.max_brake = 2.0f;
    u.accel_mult = 0.0f; // simulates SetAccMult(0)

    Pose pose;
    pose.position = {10.0f, 0.0f, 10.0f};
    pose.forward = {0.0f, 0.0f, 1.0f};
    pose.velocity = {0.0f, 0.0f, 0.4f};

    Spline s;
    s.brake(u, pose, 3, SplineWorld{});
    REQUIRE_FALSE(s.nodes().empty());
    CHECK(s.nodes().size() <= 512);
}

namespace {

/// Ground at `at_origin` rising `slope` a unit along z, under water at 20.
struct Shore {
    f32 at_origin = 0;
    f32 slope = 0;
};

SplineWorld shore_world(const Shore& shore) {
    SplineWorld world;
    world.ctx = &shore;
    world.ground = [](const void* raw, f32 /*x*/, f32 z) -> f32 {
        const auto& s = *static_cast<const Shore*>(raw);
        return s.at_origin + s.slope * z;
    };
    world.water_level = 20.0f;
    return world;
}

SplineUnit floater(f32 layer_change_offset) {
    SplineUnit u;
    u.max_speed = 4.0f;
    u.max_accel = 100.0f;
    u.max_brake = 100.0f;
    u.turn_rate = 90.0f;
    u.top_speed = 4.0f;
    u.amphibious_floater = true;
    u.layer_change_offset = layer_change_offset;
    return u;
}

/// Its nodes' steps along z, from the origin toward a goal straight ahead.
std::vector<f32> steps(const SplineUnit& u, const Shore& shore, PathType type) {
    Spline s;
    s.generate(u, Pose{}, {0.0f, 0.0f, 60.0f}, type, false, false, shore_world(shore));
    std::vector<f32> out;
    f32 z = 0.0f;
    for (const Node& n : s.nodes()) {
        out.push_back(n.position.z - z);
        z = n.position.z;
    }
    REQUIRE(out.size() == 20);
    return out;
}

} // namespace

TEST_CASE("An amphibious floater's spline slows in water shallower than three times its "
          "LayerChangeOffsetHeight",
          "[spline]") {
    struct Case {
        f32 offset;
        f32 depth; // the ground less the water's level
        f32 share;
    };
    const std::vector<Case> cases{
        {-1.0f, -2.25f, 0.75f}, {-1.0f, -1.0f, 0.5f}, {-1.0f, -0.125f, 0.5f}, {-1.0f, -3.0f, 1.0f},
        {-1.0f, -5.0f, 1.0f},   {-1.0f, 0.0f, 1.0f},  {-1.0f, 2.0f, 1.0f},    {-2.0f, -4.5f, 0.75f},
        {-0.625f, -1.5f, 0.8f}, {-0.5f, -1.0f, 1.0f}, {-0.1f, -0.125f, 1.0f}, {1.0f, -1.0f, 1.0f},
    };
    for (const Case& c : cases) {
        CAPTURE(c.offset, c.depth);
        const Shore shore{20.0f + c.depth, 0.0f};
        for (const f32 step : steps(floater(c.offset), shore, PathType::Normal)) {
            CHECK(step == Catch::Approx(0.4f * c.share).epsilon(1e-4));
        }
        SplineUnit other = floater(c.offset);
        other.amphibious_floater = false;
        for (const f32 step : steps(other, shore, PathType::Normal)) {
            CHECK(step == Catch::Approx(0.4f).epsilon(1e-4));
        }
    }
}

TEST_CASE("Each node of an amphibious floater's spline takes its speed from the depth it starts at",
          "[spline]") {
    const Shore shore{16.0f, 0.8f};
    f32 z = 0.0f;
    int full = 0;
    int between = 0;
    int half = 0;
    for (const f32 step : steps(floater(-1.0f), shore, PathType::Normal)) {
        CAPTURE(z);
        const f32 depth = shore.at_origin + shore.slope * z - 20.0f;
        f32 share = 1.0f;
        if (depth > -3.0f && depth < 0.0f) {
            share = depth < -1.5f ? depth / -3.0f : 0.5f;
        }
        CHECK(step == Catch::Approx(0.4f * share).epsilon(1e-3));
        full += share == 1.0f ? 1 : 0;
        half += share == 0.5f ? 1 : 0;
        between += share < 1.0f && share > 0.5f ? 1 : 0;
        z += step;
    }
    CHECK(full > 0);
    CHECK(between > 0);
    CHECK(half > 0);
}

TEST_CASE("A sidestep in shallow water keeps its doubled acceleration under the lower speed",
          "[spline]") {
    SplineUnit u = floater(-1.0f);
    u.max_accel = 5.0f;
    u.max_brake = 5.0f; // from a standstill, it is the brake that limits it
    const Shore shallow{19.0f, 0.0f};
    const Shore deep{10.0f, 0.0f};
    const auto slow = steps(u, shallow, PathType::Sidestep);
    const auto fast = steps(u, deep, PathType::Sidestep);
    const std::vector<f32> want_slow{0.1f, 0.2f, 0.2f, 0.2f, 0.2f, 0.2f};
    const std::vector<f32> want_fast{0.1f, 0.2f, 0.3f, 0.4f, 0.4f, 0.4f};
    for (size_t i = 0; i < want_slow.size(); ++i) {
        CAPTURE(i);
        CHECK(slow[i] == Catch::Approx(want_slow[i]).epsilon(1e-4));
        CHECK(fast[i] == Catch::Approx(want_fast[i]).epsilon(1e-4));
    }
}
