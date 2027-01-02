// An aircraft's climb: Moho's CUnitMotion::CalcMoveAir and ComputeAirControl
// (faf-re CUnitMotion.cpp) under its blueprint's KLift, KLiftDamping and
// LiftFactor.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "map/heightmap.hpp"
#include "sim/entity_registry.hpp"
#include "sim/flight_math.hpp"
#include "sim/manipulator.hpp"
#include "sim/unit.hpp"

#include <memory>
#include <vector>

using Catch::Approx;
using osc::f32;
using osc::sim::Unit;

TEST_CASE("CalcWingedLift: tilted past 60 degrees the wings give none", "[air_lift]") {
    CHECK(osc::sim::winged_lift(8.0f, 1.0f, 7.0f, 5.0f, 10.0f) == Approx(3.5f));
    CHECK(osc::sim::winged_lift(-4.0f, 1.0f, 7.0f, 5.0f, 10.0f) == Approx(-4.0f));
    CHECK(osc::sim::winged_lift(8.0f, 0.3f, 7.0f, 5.0f, 10.0f) == Approx(-1.4f));
    CHECK(osc::sim::winged_lift(8.0f, 0.3f, 7.0f, 5.0f, 2.0f) == Approx(3.0f));
}

TEST_CASE("A transport's load factor is its mass with its cargo's over its own", "[air_lift]") {
    osc::sim::EntityRegistry registry;
    auto make = [&](f32 size) {
        auto u = std::make_unique<Unit>();
        u->set_size_xz(size, size);
        u->set_size_y(size);
        return static_cast<Unit*>(registry.find(registry.register_entity(std::move(u))));
    };
    Unit* transport = make(2.0f);
    Unit* tank = make(1.0f);
    Unit* bot = make(1.0f);
    CHECK(transport->transport_load_factor(registry) == Approx(1.0f));
    transport->add_cargo(tank->entity_id());
    transport->add_cargo(bot->entity_id());
    CHECK(transport->transport_load_factor(registry) == Approx(1.25f));
    // FAF's patched exe answers 1 whatever it carries
    // (FA-Binary-Patches hooks/RemoveTransportLoadFactor.cpp)
    registry.set_faf_exe(true);
    CHECK(transport->transport_load_factor(registry) == Approx(1.0f));
}

TEST_CASE("The ground it flies over follows the highest ground ahead, by LiftFactor a second",
          "[air_lift]") {
    std::vector<osc::u16> heights(static_cast<size_t>(65) * 65, 0);
    heights[static_cast<size_t>(10) * 65 + 13] = 50 * 128;
    const osc::map::Heightmap hm(64, 64, 1.0f / 128.0f, std::move(heights));
    CHECK(hm.look_ahead_max(10.4f, 10.0f, 0.5f) == Approx(0.0f));
    CHECK(hm.look_ahead_max(10.4f, 10.0f, 2.0f) == Approx(0.0f));
    CHECK(hm.look_ahead_max(10.4f, 10.0f, 4.0f) == Approx(0.0f));
    CHECK(hm.look_ahead_max(10.4f, 10.0f, 8.0f) == Approx(50.0f));
    CHECK(hm.look_ahead_max(2.0f, 2.0f, 40.0f) == Approx(50.0f));
    CHECK(hm.look_ahead_max(40.0f, 40.0f, 40.0f) == Approx(0.0f));

    CHECK(osc::sim::next_lift_ground(10.0f, 50.0f, 7.0f, 0.1f) == Approx(10.7f));
    CHECK(osc::sim::next_lift_ground(10.0f, 10.2f, 7.0f, 0.1f) == Approx(10.2f));
    CHECK(osc::sim::next_lift_ground(10.0f, 0.0f, 7.0f, 0.1f) == Approx(9.65f));
    CHECK(osc::sim::rising_ground_slowdown(0.0f, 10.0f) == Approx(1.0f));
    CHECK(osc::sim::rising_ground_slowdown(5.0f, 10.0f) == Approx(0.25f));
    CHECK(osc::sim::rising_ground_slowdown(20.0f, 10.0f) == Approx(0.04f));
}
