#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "renderer/camera.hpp"
#include "renderer/frustum.hpp"
#include "renderer/input_handler.hpp"
#include "renderer/selection_renderer.hpp"
#include "sim/bone_data.hpp"
#include "sim/manipulator.hpp"
#include "sim/unit.hpp"

#include <cmath>
#include <string>
#include <vector>

using osc::renderer::bracket_quads;
using osc::renderer::inside_ground_quad;
using osc::renderer::SelectionBox;
using osc::sim::Vector3;

TEST_CASE("A selection box's bracket tiles are centred on its corners, along the unit",
          "[selection]") {
    SelectionBox box;
    box.center = {10, 2, 20};
    box.right = {0, 0, 1};
    box.forward = {-1, 0, 0};
    box.half_x = 3;
    box.half_z = 1;
    const auto quads = bracket_quads(box, 0.5f);
    CHECK(quads[0][0].x == Catch::Approx(11.5f));
    CHECK(quads[0][0].z == Catch::Approx(16.5f));
    CHECK(quads[0][2].x == Catch::Approx(10.5f));
    CHECK(quads[0][2].z == Catch::Approx(17.5f));
    CHECK(quads[2][0].x == Catch::Approx(9.5f));
    CHECK(quads[2][0].z == Catch::Approx(22.5f));
    CHECK(quads[2][2].x == Catch::Approx(8.5f));
    CHECK(quads[2][2].z == Catch::Approx(23.5f));
    for (const auto& q : quads) {
        for (const Vector3& p : q) {
            CHECK(p.y == Catch::Approx(2.0f));
        }
    }
}

TEST_CASE("A unit's selection box: its blueprint's size scaled, round its mesh's centre",
          "[selection]") {
    osc::renderer::SelectionBlueprint bp;
    bp.size_x = 0.7f;
    bp.size_z = 0.6f;
    bp.offset = {0.1f, 0.0f, -0.4f};
    const Vector3 mesh_min{-1.15f, 0.0f, -0.52f};
    const Vector3 mesh_max{0.95f, 2.0f, 1.42f};
    const osc::sim::Quaternion level{};
    const SelectionBox box =
        osc::renderer::selection_box(bp, mesh_min, mesh_max, {10, 2, 20}, level);
    CHECK(box.half_x == Catch::Approx(0.525f));
    CHECK(box.half_z == Catch::Approx(0.45f));
    CHECK(box.center.x == Catch::Approx(10.0f));
    CHECK(box.center.y == Catch::Approx(2.12f));
    CHECK(box.center.z == Catch::Approx(20.05f));

    const osc::sim::Quaternion quarter{0, 0.70710678f, 0, 0.70710678f};
    const SelectionBox turned =
        osc::renderer::selection_box(bp, mesh_min, mesh_max, {10, 2, 20}, quarter);
    CHECK(turned.center.x == Catch::Approx(10.05f));
    CHECK(turned.center.z == Catch::Approx(20.0f).margin(1e-4));

    const osc::renderer::SelectionBlueprint none;
    const SelectionBox fudged =
        osc::renderer::selection_box(none, mesh_min, mesh_max, {10, 2, 20}, level);
    CHECK(fudged.half_x == Catch::Approx(1.85f * 1.05f));
    CHECK(fudged.half_z == Catch::Approx(1.85f * 0.97f));
}

TEST_CASE("A drag box on the ground holds what is inside it", "[selection]") {
    // A turned camera's box: a rhombus on the ground
    const std::array<Vector3, 4> quad = {{{0, 0, -5}, {5, 0, 0}, {0, 0, 5}, {-5, 0, 0}}};
    CHECK(inside_ground_quad(quad, 0, 0));
    CHECK(inside_ground_quad(quad, 2, 2));
    CHECK_FALSE(inside_ground_quad(quad, 4, 4));
    const std::array<Vector3, 4> back = {quad[3], quad[2], quad[1], quad[0]};
    CHECK(inside_ground_quad(back, 2, 2));
    CHECK_FALSE(inside_ground_quad(back, -4, 4));
}

TEST_CASE("A bracket tile is its box's longer half times its thickness, a few pixels at least",
          "[selection]") {
    SelectionBox box;
    box.half_x = 2.3f;
    box.half_z = 2.4f;
    CHECK(osc::renderer::bracket_corner(box, 0.3f, 3.0f, 0.01f) == Catch::Approx(0.72f));
    CHECK(osc::renderer::bracket_corner(box, 0.3f, 3.0f, 0.1f) == Catch::Approx(0.72f));
    CHECK(osc::renderer::bracket_corner(box, 0.3f, 3.0f, 0.5f) == Catch::Approx(1.5f));
}

TEST_CASE("A drag box keeps the units of the highest selection priority", "[selection]") {
    using osc::renderer::highest_selection_priority;
    using Ids = std::vector<osc::sim::EntityId>;
    const auto eid = [](osc::u32 n) { return osc::sim::EntityId::of(n, 1); };
    CHECK(highest_selection_priority({{eid(1), 3}, {eid(2), 1}, {eid(3), 5}}) == Ids{eid(2)});
    CHECK(highest_selection_priority({{eid(1), 3}, {eid(3), 5}, {eid(4), 3}}) ==
          Ids{eid(1), eid(4)});
    CHECK(highest_selection_priority({{eid(3), 5}}) == Ids{eid(3)});
    CHECK(highest_selection_priority({}).empty());
}

TEST_CASE("On FAF's data an unfinished LOWSELECTPRIO unit is last in a drag box", "[selection]") {
    // FA-Binary-Patches section/selectionPriority.cpp: priority 6 for it,
    // its blueprint's SelectionPriority for the rest and on retail's data
    osc::sim::Unit mex;
    mex.set_selection_priority(3);
    mex.add_category("LOWSELECTPRIO");
    mex.set_is_being_built(true);
    CHECK(osc::renderer::drag_selection_priority(mex, false) == 3);
    CHECK(osc::renderer::drag_selection_priority(mex, true) == 6);
    mex.set_is_being_built(false);
    CHECK(osc::renderer::drag_selection_priority(mex, true) == 3);
    osc::sim::Unit tank;
    tank.set_selection_priority(3);
    tank.set_is_being_built(true);
    CHECK(osc::renderer::drag_selection_priority(tank, true) == 3);
}

TEST_CASE("A ray meets a turned box where it enters, or not at all", "[selection]") {
    using osc::renderer::PickRay;
    using osc::renderer::ray_box_distance;
    const osc::sim::Quaternion level{};
    const Vector3 half{1, 0.5f, 2};
    // Straight down onto its top, 0.5 above its centre.
    const PickRay down{{0, 10, 0}, {0, -1, 0}};
    REQUIRE(ray_box_distance(down, {0, 0, 0}, level, half));
    CHECK(*ray_box_distance(down, {0, 0, 0}, level, half) == Catch::Approx(9.5f));
    // Beside it: past its x half size of 1, within its z of 2.
    CHECK_FALSE(ray_box_distance({{1.5f, 10, 0}, {0, -1, 0}}, {0, 0, 0}, level, half));
    CHECK(ray_box_distance({{0, 10, 1.5f}, {0, -1, 0}}, {0, 0, 0}, level, half));
    // Turned a quarter about y, its long side lies along x.
    const osc::sim::Quaternion quarter{0, 0.70710678f, 0, 0.70710678f};
    CHECK(ray_box_distance({{1.5f, 10, 0}, {0, -1, 0}}, {0, 0, 0}, quarter, half));
    CHECK_FALSE(ray_box_distance({{0, 10, 1.5f}, {0, -1, 0}}, {0, 0, 0}, quarter, half));
    // A slanting ray from the side; one going away; one from inside.
    const PickRay slant{{-10, 10.5f, 0}, {0.70710678f, -0.70710678f, 0}};
    REQUIRE(ray_box_distance(slant, {0, 0, 0}, level, half));
    CHECK(*ray_box_distance(slant, {0, 0, 0}, level, half) == Catch::Approx(14.142f).epsilon(1e-3));
    CHECK_FALSE(ray_box_distance({{0, 10, 0}, {0, 1, 0}}, {0, 0, 0}, level, half));
    CHECK(*ray_box_distance({{0, 0, 0}, {1, 0, 0}}, {0, 0, 0}, level, half) == 0.0f);
}

TEST_CASE("A world point lands on the screen as the overlays project it", "[selection]") {
    using osc::renderer::screen_point;
    // Identity: clip space is the world, w = 1; y runs down the screen.
    std::array<osc::f32, 16> identity{};
    identity[0] = identity[5] = identity[10] = identity[15] = 1.0f;
    const auto mid = screen_point(identity, {0, 0, 0}, 800, 600);
    REQUIRE(mid);
    CHECK((*mid)[0] == Catch::Approx(400.0f));
    CHECK((*mid)[1] == Catch::Approx(300.0f));
    const auto corner = screen_point(identity, {1, 1, 0}, 800, 600);
    REQUIRE(corner);
    CHECK((*corner)[0] == Catch::Approx(800.0f));
    CHECK((*corner)[1] == Catch::Approx(600.0f));
    // Behind the camera: w <= 0.
    std::array<osc::f32, 16> behind = identity;
    behind[15] = -1.0f;
    CHECK_FALSE(screen_point(behind, {0, 0, 0}, 800, 600));
}

TEST_CASE("A blinky box flashes from off, its overshoot carried into the next half",
          "[selection]") {
    using osc::renderer::advance_blinky_box;
    using osc::renderer::BlinkyBox;
    BlinkyBox box;
    box.on_time = 0.22f;
    box.off_time = 0.15f;
    box.total_time = 1.0f;
    std::string lit;
    for (int frame = 0; frame < 10; ++frame) {
        lit += advance_blinky_box(box, 0.1f) ? '1' : '0';
    }
    CHECK(lit == "0110011011");
    CHECK(box.duration == Catch::Approx(1.0f));
    // A step longer than a half changes it once: the rest waits in the next.
    BlinkyBox slow;
    slow.on_time = 0.1f;
    slow.off_time = 0.1f;
    CHECK(advance_blinky_box(slow, 0.35f));
    CHECK(slow.cycle == Catch::Approx(0.25f));
    CHECK_FALSE(advance_blinky_box(slow, 0.0f));
}

TEST_CASE("Blinky boxes go once their unit is gone or their time is up", "[selection]") {
    using osc::renderer::BlinkyBox;
    using osc::sim::EntityId;
    osc::renderer::SelectionRenderer r;
    const EntityId a = EntityId::of(1, 1);
    const EntityId b = EntityId::of(2, 1);
    r.add_blinky_box(a, 0.05f, 0.05f, 0.3f);
    r.add_blinky_box(b, 0.05f, 0.05f, 10.0f);
    const auto everyone = [](const BlinkyBox&) { return true; };
    // Both start off, then light together, in the order given.
    CHECK(r.tick_blinky_boxes(0.04f, everyone).empty());
    CHECK(r.tick_blinky_boxes(0.04f, everyone) == std::vector<EntityId>{a, b});
    // a's time is up once more than 0.3 s have passed: it goes the frame after.
    for (int i = 0; i < 3; ++i) {
        (void)r.tick_blinky_boxes(0.1f, everyone);
    }
    REQUIRE(r.blinky_boxes().size() == 2);
    (void)r.tick_blinky_boxes(0.1f, everyone);
    REQUIRE(r.blinky_boxes().size() == 1);
    CHECK(r.blinky_boxes()[0].unit == b);
    // b's unit is gone: it goes.
    (void)r.tick_blinky_boxes(0.1f, [&](const BlinkyBox& box) { return box.unit != b; });
    CHECK(r.blinky_boxes().empty());
    // A new world: none carried over.
    r.add_blinky_box(a, 1, 1, 1);
    r.clear_blinky_boxes();
    CHECK(r.blinky_boxes().empty());
}

TEST_CASE("A unit's brackets by the player's alliance with its army", "[selection]") {
    using osc::renderer::bracket_texture;
    const auto texture = [](const char* t) {
        const std::string s = t ? t : "none";
        return s.substr(s.find_last_of('/') + 1);
    };
    const osc::u32 allies = 1u << 2;
    const osc::u32 enemies = 1u << 1;
    CHECK(texture(bracket_texture(0, 0, allies, enemies, true)) ==
          "selection_brackets_player_highlighted.dds");
    CHECK(texture(bracket_texture(2, 0, allies, enemies, true)) ==
          "selection_brackets_player_highlighted.dds");
    CHECK(texture(bracket_texture(1, 0, allies, enemies, true)) == "selection_brackets_enemy.dds");
    CHECK(texture(bracket_texture(1, 0, allies, enemies, false)) == "none");
    CHECK(texture(bracket_texture(3, 0, allies, enemies, false)) ==
          "selection_brackets_neutral.dds");
    CHECK(texture(bracket_texture(-1, 0, allies, enemies, false)) ==
          "selection_brackets_neutral.dds");
    for (const int army : {0, 1, 2, 3}) {
        CHECK(texture(bracket_texture(army, -1, 0, 0, true)) == "selection_brackets_neutral.dds");
    }
}

TEST_CASE("Only a SELECTABLE unit can be selected", "[selection]") {
    osc::sim::Unit beacon;
    beacon.set_motion_type("RULEUMT_None");
    CHECK_FALSE(osc::renderer::selectable(beacon));
    beacon.add_category("SELECTABLE");
    CHECK(osc::renderer::selectable(beacon));
}

TEST_CASE("A unit is in view when its mesh's box meets the view, else when its position is in it",
          "[selection]") {
    osc::renderer::Camera camera;
    camera.init(512.0f, 512.0f);
    camera.set_target(256.0f, 256.0f);
    camera.set_zoom(100.0f);
    const osc::renderer::Frustum view(camera.view_proj(16.0f / 9.0f));
    const osc::sim::Vector3 off{256.0f + 70.0f, 0.0f, 256.0f};
    REQUIRE_FALSE(view.is_sphere_visible(off.x, off.y, off.z, 0.0f));

    osc::sim::BoneData small_model;
    small_model.mesh_bounds = osc::sim::MeshBounds{{-1.0f, 0.0f, -1.0f}, {1.0f, 2.0f, 1.0f}};
    osc::sim::BoneData large_model;
    large_model.mesh_bounds = osc::sim::MeshBounds{{-40.0f, 0.0f, -4.0f}, {40.0f, 8.0f, 4.0f}};
    osc::sim::Unit unit;
    unit.set_position(off);
    CHECK_FALSE(osc::renderer::in_view(view, unit));
    unit.set_bone_data(&small_model);
    CHECK_FALSE(osc::renderer::in_view(view, unit));
    unit.set_bone_data(&large_model);
    CHECK(osc::renderer::in_view(view, unit));
    unit.set_orientation({0.0f, std::sqrt(0.5f), 0.0f, std::sqrt(0.5f)});
    CHECK_FALSE(osc::renderer::in_view(view, unit));

    osc::sim::Unit centred;
    centred.set_position({256.0f, 0.0f, 256.0f});
    CHECK(osc::renderer::in_view(view, centred));
}

TEST_CASE("A unit aboard can't be selected, unless a POD or a structure", "[selection]") {
    osc::sim::Unit unit;
    unit.add_category("SELECTABLE");
    unit.set_motion_type("RULEUMT_Land");
    CHECK(osc::renderer::selectable(unit));
    unit.set_transport_id(osc::sim::EntityId::of(7, 1));
    CHECK_FALSE(osc::renderer::selectable(unit));
    unit.set_transport_id(osc::sim::EntityId());
    unit.set_parent(osc::sim::EntityId::of(7, 1), 0);
    CHECK_FALSE(osc::renderer::selectable(unit));
    unit.add_category("POD");
    CHECK(osc::renderer::selectable(unit));

    osc::sim::Unit structure;
    structure.add_category("SELECTABLE");
    structure.set_motion_type("RULEUMT_None");
    structure.set_parent(osc::sim::EntityId::of(7, 1), 0);
    CHECK(osc::renderer::selectable(structure));
}
