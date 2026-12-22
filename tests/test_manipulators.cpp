#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "sim/manipulator.hpp"

#include <cmath>

using Catch::Matchers::WithinAbs;
using osc::sim::RotateManipulator;
using osc::sim::SlideManipulator;

namespace {

int ticks_to_signal(RotateManipulator& rotator, int limit) {
    for (int t = 1; t <= limit; ++t) {
        rotator.tick(0.1f);
        if (rotator.is_at_goal()) {
            return t;
        }
    }
    return -1;
}

} // namespace

TEST_CASE("A slider without a speed, or with one not above zero, is at its goal in one step",
          "[manip]") {
    SlideManipulator fresh;
    fresh.set_goal(0, -2, 0);
    CHECK_FALSE(fresh.is_at_goal());
    fresh.tick(0.1f);
    CHECK(fresh.is_at_goal());
    CHECK(fresh.current().y == -2.0f);

    for (const float speed : {0.0f, -1.0f}) {
        SlideManipulator slider;
        slider.set_speed(5);
        slider.set_goal(0, 3, 0);
        slider.tick(0.1f);
        REQUIRE_FALSE(slider.is_at_goal());
        slider.set_speed(speed);
        slider.tick(0.1f);
        CHECK(slider.is_at_goal());
        CHECK(slider.current().y == 3.0f);
    }
}

TEST_CASE("A slider signals only at its goal exactly", "[manip]") {
    SlideManipulator slider;
    slider.set_speed(10);
    slider.set_goal(0, 0, 0);
    CHECK(slider.is_at_goal());
    slider.set_goal(0, 0, 0.0005f);
    CHECK_FALSE(slider.is_at_goal());
    slider.tick(0.1f);
    CHECK(slider.is_at_goal());
    CHECK(slider.current().z == 0.0005f);

    slider.set_goal(0, 0, 2.5f);
    for (int t = 0; t < 2; ++t) {
        slider.tick(0.1f);
        CHECK_FALSE(slider.is_at_goal());
    }
    slider.tick(0.1f);
    CHECK(slider.is_at_goal());
    CHECK(slider.current().z == 2.5f);
}

TEST_CASE("A rotator spinning freely signals once its speed is its target speed", "[manip]") {
    // URB3101's dishes: SetAccel(5), then SetTargetSpeed(-15), WaitFor, SetTargetSpeed(0), WaitFor.
    RotateManipulator dish;
    dish.set_speed(5);
    dish.set_goal(0);
    CHECK(dish.is_at_goal());
    dish.set_speed(0);
    dish.clear_goal();
    dish.set_accel(5);
    for (const float target : {-15.0f, 0.0f, 15.0f}) {
        dish.set_target_speed(target);
        CHECK_FALSE(dish.is_at_goal());
        CHECK(ticks_to_signal(dish, 100) == 31);
        dish.tick(0.1f);
        CHECK(dish.is_at_goal());
    }
}

TEST_CASE("A rotator without acceleration spins at the speed it was given", "[manip]") {
    // UES0202's CreateRotator(self, 'Spinner01', 'y', nil, 45, 0, 0).
    RotateManipulator spinner;
    spinner.set_speed(45);
    spinner.set_accel(0);
    spinner.set_target_speed(0);
    CHECK_FALSE(spinner.is_at_goal());
    for (int t = 1; t <= 10; ++t) {
        spinner.tick(0.1f);
        CHECK_FALSE(spinner.is_at_goal());
        CHECK_THAT(spinner.current_angle(), WithinAbs(4.5 * t, 1e-3));
    }

    spinner.set_target_speed(45);
    CHECK(spinner.is_at_goal());
}

TEST_CASE("A rotator spinning down slows to a fifth of its target speed, turns home and signals",
          "[manip]") {
    // UEB1101's spinners: CreateRotator(self, 'B01', 'y', nil, 0, 60, 360):SetTargetSpeed(0);
    // opened with SetTargetSpeed(180), closed with SetSpinDown(true), SetTargetSpeed(360), WaitFor.
    RotateManipulator spinner;
    spinner.set_speed(0);
    spinner.set_accel(60);
    spinner.set_target_speed(360);
    spinner.set_target_speed(0);
    REQUIRE(spinner.is_at_goal());
    spinner.set_target_speed(180);
    REQUIRE(ticks_to_signal(spinner, 100) > 0);
    for (int t = 0; t < 17; ++t) {
        spinner.tick(0.1f);
    }

    spinner.set_spin_down(true);
    spinner.set_target_speed(360);
    CHECK_FALSE(spinner.is_at_goal());
    float last = spinner.current_angle();
    int slow_steps = 0;
    int t = 0;
    for (; t < 200 && !spinner.is_at_goal(); ++t) {
        spinner.tick(0.1f);
        const float turned = std::remainder(spinner.current_angle() - last, 360.0f);
        last = spinner.current_angle();
        if (std::fabs(turned - 7.2f) < 1e-3f) {
            ++slow_steps;
        }
    }
    REQUIRE(spinner.is_at_goal());
    CHECK(t == 54);
    CHECK(slow_steps > 0);
    const float home = spinner.current_angle();
    CHECK(std::fabs(home) <= 3.6f);
    spinner.tick(0.1f);
    CHECK(spinner.is_at_goal());
    CHECK(spinner.current_angle() == home * 0.5f);
}

TEST_CASE("A rotator signals at its goal exactly, and goes there in one step when fast enough",
          "[manip]") {
    RotateManipulator rotator;
    rotator.set_current_angle(10);
    rotator.set_goal(10.005f);
    CHECK_FALSE(rotator.is_at_goal());
    rotator.set_speed(0.1f);
    rotator.tick(0.1f);
    CHECK(rotator.is_at_goal());
    CHECK_THAT(rotator.current_angle(), WithinAbs(10.005, 1e-5));

    rotator.set_goal(10.005f);
    CHECK(rotator.is_at_goal());
    rotator.set_speed(10);
    rotator.set_goal(15.005f);
    CHECK_FALSE(rotator.is_at_goal());
    CHECK(ticks_to_signal(rotator, 10) == 5);
}
