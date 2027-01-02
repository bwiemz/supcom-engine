#include <catch2/catch_test_macros.hpp>

#include "lua/lua_state.hpp"
#include "map/heightmap.hpp"
#include "renderer/camera.hpp"
#include "renderer/input_handler.hpp"
#include "sim/bone_data.hpp"
#include "sim/manipulator.hpp"
#include "sim/pose.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "support/ui_world.hpp"

#include <array>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

using osc::test::ui_world::UiWorld;

TEST_CASE("The cursor's unit is one its view takes in, but a close OOB-tested one by its ray",
          "[selection]") {
    UiWorld w;
    w.unit().set_motion_type("RULEUMT_Land");
    w.unit().set_position({128.0f, 10.0f, 128.0f});
    w.unit().place_now();
    const osc::map::Heightmap ground{256, 256, 1.0f / 128.0f,
                                     std::vector<osc::u16>(257 * 257, 10 * 128)};
    osc::renderer::Camera camera;
    camera.set_viewport(1024.0f, 768.0f);
    camera.set_ground(&ground, false, 0.0f);
    camera.init(256.0f, 256.0f);
    camera.set_target(128.0f, 128.0f);
    camera.set_eye_distance(400.0f);
    const auto at = osc::renderer::screen_point(camera.view_proj(1024.0f / 768.0f),
                                                {128.0f, 10.25f, 128.0f}, 1024.0f, 768.0f);
    REQUIRE(at);

    osc::renderer::InputHandler input;
    osc::f32 oob_zoom = 0.0f;
    osc::renderer::CommandModeHooks hooks;
    hooks.pick_blueprint = [&](const std::string&) {
        osc::renderer::PickBlueprint bp;
        bp.oob_test_zoom = oob_zoom;
        return bp;
    };
    input.set_command_mode_hooks(hooks);
    input.set_camera_zoom(400.0f);
    const auto under = [&](osc::f32 dx) {
        osc::f32 wx = 0;
        osc::f32 wz = 0;
        REQUIRE(camera.screen_to_world((*at)[0] + dx, (*at)[1], 1024.0f, 768.0f, 10.0f, wx, wz));
        input.set_cursor_view(camera, 1024.0f, 768.0f, (*at)[0] + dx, (*at)[1], wx, wz);
        return input.unit_under(w.sim, wx, wz);
    };
    CHECK(under(5.0f) == w.id);
    CHECK(under(-5.0f) == w.id);
    CHECK_FALSE(under(12.0f));

    oob_zoom = 200.0f;
    CHECK(under(5.0f) == w.id);
    input.set_camera_zoom(150.0f);
    CHECK_FALSE(under(5.0f));
    CHECK(under(0.0f) == w.id);
}

TEST_CASE("A unit is picked by its mesh's bounds, scaled by the model and its blueprint",
          "[selection]") {
    UiWorld w;
    w.unit().set_position({128.0f, 10.0f, 128.0f});
    w.unit().place_now();
    osc::sim::BoneData model;
    model.mesh_bounds = osc::sim::MeshBounds{{-2.5f, 0.0f, -2.5f}, {2.5f, 5.6f, 2.5f}};
    w.unit().set_bone_data(&model);
    osc::renderer::InputHandler input;
    CHECK(input.unit_under(w.sim, 130.3f, 128.0f) == w.id);
    CHECK_FALSE(input.unit_under(w.sim, 130.7f, 128.0f));
    model.model_scale = 0.5f;
    CHECK(input.unit_under(w.sim, 129.2f, 128.0f) == w.id);
    CHECK_FALSE(input.unit_under(w.sim, 130.3f, 128.0f));

    model.model_scale = 1.0f;
    model.mesh_bounds = osc::sim::MeshBounds{{8.0f, 0.0f, -0.5f}, {15.0f, 2.0f, 0.5f}};
    const osc::map::Heightmap ground{256, 256, 1.0f / 128.0f,
                                     std::vector<osc::u16>(257 * 257, 10 * 128)};
    osc::renderer::Camera camera;
    camera.set_viewport(1024.0f, 768.0f);
    camera.set_ground(&ground, false, 0.0f);
    camera.init(256.0f, 256.0f);
    camera.set_target(128.0f, 128.0f);
    camera.set_eye_distance(100.0f);
    const auto at = osc::renderer::screen_point(camera.view_proj(1024.0f / 768.0f),
                                                {142.0f, 10.5f, 128.0f}, 1024.0f, 768.0f);
    REQUIRE(at);
    osc::f32 scale_x = 1.0f;
    osc::renderer::CommandModeHooks hooks;
    hooks.pick_blueprint = [&](const std::string&) {
        osc::renderer::PickBlueprint bp;
        bp.mesh_scale_x = scale_x;
        return bp;
    };
    input.set_command_mode_hooks(hooks);
    const auto under_cursor = [&] {
        osc::f32 wx = 0;
        osc::f32 wz = 0;
        REQUIRE(camera.screen_to_world((*at)[0], (*at)[1], 1024.0f, 768.0f, 10.0f, wx, wz));
        input.set_cursor_view(camera, 1024.0f, 768.0f, (*at)[0], (*at)[1], wx, wz);
        return input.unit_under(w.sim, wx, wz);
    };
    CHECK(under_cursor() == w.id);
    scale_x = 0.2f;
    CHECK_FALSE(under_cursor());
}

TEST_CASE("A drag box takes a unit whose mesh box it meets, scaled by its blueprint without Shift",
          "[selection]") {
    UiWorld w;
    w.unit().set_position({128.0f, 10.0f, 128.0f});
    w.unit().place_now();
    osc::sim::BoneData model;
    model.mesh_bounds = osc::sim::MeshBounds{{-6.0f, 0.0f, -0.5f}, {6.0f, 2.0f, 0.5f}};
    w.unit().set_bone_data(&model);
    const osc::map::Heightmap ground{256, 256, 1.0f / 128.0f,
                                     std::vector<osc::u16>(257 * 257, 10 * 128)};
    osc::renderer::Camera camera;
    camera.set_viewport(1024.0f, 768.0f);
    camera.set_ground(&ground, false, 0.0f);
    camera.init(256.0f, 256.0f);
    camera.set_target(128.0f, 128.0f);
    camera.set_eye_distance(100.0f);
    const auto vp = camera.view_proj(1024.0f / 768.0f);
    osc::renderer::PickBlueprint bp;
    osc::renderer::CommandModeHooks hooks;
    hooks.pick_blueprint = [&](const std::string&) { return bp; };
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_command_mode_hooks(hooks);
    const auto boxed = [&](const osc::sim::Vector3& p, bool shift) {
        const auto at = osc::renderer::screen_point(vp, p, 1024.0f, 768.0f);
        REQUIRE(at);
        input.set_selected({});
        input.select_in_box(w.sim, vp, 1024.0f, 768.0f, (*at)[0] - 3, (*at)[1] - 3, (*at)[0] + 3,
                            (*at)[1] + 3, shift);
        return input.selected().count(w.id) == 1;
    };

    CHECK(boxed({133.0f, 11.0f, 128.0f}, false));
    CHECK_FALSE(boxed({137.0f, 11.0f, 128.0f}, false));
    bp.mesh_scale_x = 0.3f;
    CHECK_FALSE(boxed({133.0f, 11.0f, 128.0f}, false));
    CHECK(boxed({133.0f, 11.0f, 128.0f}, true));
    bp = {};
    bp.mesh_scale_z = 0.3f;
    CHECK(boxed({133.0f, 11.0f, 128.0f}, false));

    w.unit().set_orientation(osc::sim::quat_axis_angle('y', 1.5707964f));
    w.unit().place_now();
    bp = {};
    CHECK(boxed({128.0f, 11.0f, 133.0f}, false));
    bp.mesh_scale_x = 0.3f;
    CHECK_FALSE(boxed({128.0f, 11.0f, 133.0f}, false));

    w.unit().set_orientation(osc::sim::quat_axis_angle('z', 1.5707964f));
    w.unit().place_now();
    model.mesh_bounds = osc::sim::MeshBounds{{-0.5f, -6.0f, -0.5f}, {0.5f, 6.0f, 0.5f}};
    bp = {};
    CHECK(boxed({133.0f, 10.0f, 128.0f}, false));
    bp.mesh_scale_y = 0.3f;
    CHECK_FALSE(boxed({133.0f, 10.0f, 128.0f}, false));
    CHECK(boxed({133.0f, 10.0f, 128.0f}, true));
}

TEST_CASE("A drag box skips an upgrade's frame without Shift and deselects with Shift",
          "[selection]") {
    UiWorld w;
    w.unit().set_position({128.0f, 10.0f, 128.0f});
    w.unit().place_now();
    osc::sim::BoneData model;
    model.mesh_bounds = osc::sim::MeshBounds{{-1.0f, 0.0f, -1.0f}, {1.0f, 2.0f, 1.0f}};
    w.unit().set_bone_data(&model);
    auto other_unit = std::make_unique<osc::sim::Unit>();
    other_unit->set_army(0);
    other_unit->set_position({160.0f, 10.0f, 128.0f});
    other_unit->set_bone_data(&model);
    const osc::sim::EntityId other = w.sim.entity_registry().register_entity(std::move(other_unit));
    const osc::map::Heightmap ground{256, 256, 1.0f / 128.0f,
                                     std::vector<osc::u16>(257 * 257, 10 * 128)};
    osc::renderer::Camera camera;
    camera.set_viewport(1024.0f, 768.0f);
    camera.set_ground(&ground, false, 0.0f);
    camera.init(256.0f, 256.0f);
    camera.set_target(128.0f, 128.0f);
    camera.set_eye_distance(100.0f);
    const auto vp = camera.view_proj(1024.0f / 768.0f);
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    const auto box = [&](const std::unordered_set<osc::sim::EntityId>& before, bool shift) {
        const auto at = osc::renderer::screen_point(vp, {128.0f, 11.0f, 128.0f}, 1024.0f, 768.0f);
        REQUIRE(at);
        input.set_selected(before);
        input.select_in_box(w.sim, vp, 1024.0f, 768.0f, (*at)[0] - 3, (*at)[1] - 3, (*at)[0] + 3,
                            (*at)[1] + 3, shift);
        return input.selected();
    };
    using Ids = std::unordered_set<osc::sim::EntityId>;

    w.unit().set_motion_type("RULEUMT_None");
    w.unit().set_unit_state("BeingUpgraded", true);
    CHECK(box({}, false).empty());
    CHECK(box({}, true) == Ids{w.id});
    w.unit().set_motion_type("RULEUMT_Land");
    CHECK(box({}, false) == Ids{w.id});
    w.unit().set_unit_state("BeingUpgraded", false);
    w.unit().set_motion_type("RULEUMT_None");
    CHECK(box({}, false) == Ids{w.id});

    CHECK(box({w.id, other}, true) == Ids{other});
    CHECK(box({w.id}, true).empty());
    CHECK(box({other}, true) == Ids{w.id, other});
    CHECK(box({w.id, other}, false) == Ids{w.id});
}

TEST_CASE("A Ctrl click selects every unit of its blueprint the player has", "[selection]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim{lua.raw(), nullptr};
    const auto add = [&](const char* bp, osc::i32 army, osc::f32 x, bool being_built = false) {
        auto unit = std::make_unique<osc::sim::Unit>();
        unit->set_army(army);
        unit->set_blueprint_id(bp);
        unit->add_category("SELECTABLE");
        unit->set_size_xz(1.0f, 1.0f);
        unit->set_size_y(1.0f);
        unit->set_is_being_built(being_built);
        const osc::sim::EntityId id = sim.entity_registry().register_entity(std::move(unit));
        sim.entity_registry().find(id)->set_position({x, 0.0f, 10.0f});
        sim.entity_registry().find(id)->place_now();
        return id;
    };
    const osc::sim::EntityId tank = add("uel0201", 0, 10.0f);
    const osc::sim::EntityId far_tank = add("uel0201", 0, 900.0f);
    add("uel0201", 0, 500.0f, true);
    add("uel0201", 1, 20.0f);
    const osc::sim::EntityId engineer = add("uel0105", 0, 30.0f);
    osc::renderer::InputHandler input;

    input.left_click_at(sim, 10.0f, 10.0f, false, true);
    CHECK(input.selected() == std::unordered_set<osc::sim::EntityId>{tank, far_tank});

    input.set_selected({engineer});
    input.left_click_at(sim, 200.0f, 10.0f, false, true);
    CHECK(input.selected() == std::unordered_set<osc::sim::EntityId>{engineer});

    input.left_click_at(sim, 10.0f, 10.0f, true, true);
    CHECK(input.selected() == std::unordered_set<osc::sim::EntityId>{engineer, tank, far_tank});

    input.set_selected({engineer, tank, far_tank});
    input.left_click_at(sim, 10.0f, 10.0f, true, true);
    CHECK(input.selected() == std::unordered_set<osc::sim::EntityId>{engineer});
}

TEST_CASE("A double-click on a wall selects its like only on FAF's data", "[selection]") {
    // Moho's HandleDoubleClickSelection passes over a wall; FAF's patched
    // exe drops the check (FA-Binary-Patches hooks/WallSelection.cpp)
    osc::lua::LuaState lua;
    osc::sim::SimState sim{lua.raw(), nullptr};
    const auto add = [&](const char* bp, osc::f32 x, bool wall) {
        auto unit = std::make_unique<osc::sim::Unit>();
        unit->set_army(0);
        unit->set_blueprint_id(bp);
        unit->add_category("SELECTABLE");
        if (wall) unit->add_category("WALL");
        unit->set_size_xz(1.0f, 1.0f);
        unit->set_size_y(1.0f);
        const osc::sim::EntityId id = sim.entity_registry().register_entity(std::move(unit));
        sim.entity_registry().find(id)->set_position({x, 0.0f, 10.0f});
        sim.entity_registry().find(id)->place_now();
        return id;
    };
    const osc::sim::EntityId wall = add("ueb5101", 10.0f, true);
    const osc::sim::EntityId next_wall = add("ueb5101", 12.0f, true);
    add("uel0201", 14.0f, false);
    // Everything in view: clip = world / 1000
    std::array<osc::f32, 16> view{};
    view[0] = view[5] = view[10] = 0.001f;
    view[15] = 1.0f;
    osc::renderer::InputHandler input;

    input.set_selected({wall});
    input.select_similar_in_view(sim, 10.0f, 10.0f, view);
    CHECK(input.selected() == std::unordered_set<osc::sim::EntityId>{wall});

    sim.set_faf_exe(true);
    input.select_similar_in_view(sim, 10.0f, 10.0f, view);
    CHECK(input.selected() == std::unordered_set<osc::sim::EntityId>{wall, next_wall});
}
