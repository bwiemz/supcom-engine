#include <catch2/catch_test_macros.hpp>

#include "app/sim_thread.hpp"
#include "blueprints/blueprint_store.hpp"
#include "lua/blueprint_bindings.hpp"
#include "lua/lua_state.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "renderer/camera.hpp"
#include "renderer/minimap_renderer.hpp"
#include "renderer/render_scripts.hpp"
#include "renderer/renderer.hpp"
#include "renderer/strategic_icon_renderer.hpp"
#include "renderer/vision_renderer.hpp"
#include "sim/world_snapshot.hpp"
#include "support/memory_mount.hpp"
#include "support/tiny_assets.hpp"
#include "support/vulkan_device.hpp"
#include "ui/ui_control.hpp"
#include "vfs/virtual_file_system.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <atomic>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

using osc::test::tiny_assets::white_dds;

TEST_CASE("Renderer skips dead shadow, reflection, and cartographic passes and gates "
          "pipelineStatistics",
          "[renderer][dead_pass_skip]") {
    if (!osc::test::vulkan_device()) SKIP("no Vulkan device");

    auto files = std::make_unique<osc::test::MemoryMount>();
    files->add("/textures/white.dds", white_dds());
    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::move(files));

    constexpr osc::u32 kSize = 256;
    std::vector<osc::u16> heights((kSize + 1) * (kSize + 1), 5 * 128);
    osc::map::Terrain terrain(osc::map::Heightmap(kSize, kSize, 1.0f / 128.0f, std::move(heights)),
                              10.0f, true);
    std::vector<osc::map::StratumInfo> strata(10);
    for (auto& s : strata) s.albedo_scale = s.normal_scale = 4.0f;
    strata[0].albedo_path = "/textures/white.dds";
    terrain.set_strata(std::move(strata), {}, {});

    osc::renderer::Renderer r;
    REQUIRE(r.init(64, 64, "dead_pass_skip", /*offscreen=*/true));
    r.init_ui_caches(&vfs);
    r.build_scene(&terrain, nullptr, {}, &vfs, nullptr);
    r.camera().set_input_enabled(false);
    r.camera().set_target(128.0f, 128.0f);
    r.camera().set_eye_distance(50.0f);

    const osc::u32 val_before = osc::renderer::Renderer::validation_error_count();
    osc::sim::WorldSnapshot snap;
    snap.tick = 1;
    snap.serial = 1;
    osc::sim::WorldEvents events;
    const auto draw_one = [&]() {
        r.render(osc::sim::FrameView(&snap, &snap, 1.0f), events, nullptr, nullptr);
    };

    // 1. pipelineStatistics is OFF by default.
    CHECK_FALSE(r.counting_statistics());
    for (int i = 0; i < 4; ++i) draw_one();
    CHECK_FALSE(r.last_gpu_frame().counted);

    // 2. Reflection pass skipped when water has 0 reflected units (one-time clean clear, zero
    // reflection passes recorded).
    CHECK(r.reflection_passes_recorded() == 0);
    CHECK(r.shadow_passes_recorded() > 0);
    CHECK(r.normal_passes_recorded() > 0);

    // 3. Shadow pass skipped when shadow_fidelity == 0 (layout barrier keeps validation clean).
    r.video_options().shadow_fidelity = 0;
    const osc::u64 shadows_before = r.shadow_passes_recorded();
    for (int i = 0; i < 3; ++i) draw_one();
    CHECK(r.shadow_passes_recorded() == shadows_before);

    // 4. Shadow pass skipped at strategic zoom (past ren_ShadowLOD) even with shadow_fidelity = 3.
    r.video_options().shadow_fidelity = 3;
    r.camera().set_zoom(r.camera().max_zoom());
    for (int i = 0; i < 3; ++i) draw_one();
    CHECK(r.shadow_passes_recorded() == shadows_before);

    // 5. cartographic_main_ skips shadow, normal, and reflection passes completely.
    r.camera().set_eye_distance(50.0f);
    r.camera().set_ortho(true);
    draw_one();
    REQUIRE(r.cartographic_main());
    const osc::u64 sh_carto = r.shadow_passes_recorded();
    const osc::u64 nm_carto = r.normal_passes_recorded();
    const osc::u64 rf_carto = r.reflection_passes_recorded();
    for (int i = 0; i < 3; ++i) draw_one();
    CHECK(r.shadow_passes_recorded() == sh_carto);
    CHECK(r.normal_passes_recorded() == nm_carto);
    CHECK(r.reflection_passes_recorded() == rf_carto);
    r.camera().set_ortho(false);

    // 6. Enabling pipelineStatistics (via --render-bench's set_profile_overlay_hidden(true) or
    // set_counting_statistics(true)) enables hardware counters; disabling turns them off again.
    r.set_profile_overlay_hidden(true);
    CHECK(r.counting_statistics());
    for (int i = 0; i < 4; ++i) draw_one();
    if (r.gpu_statistics_supported()) {
        CHECK(r.last_gpu_frame().counted);
        CHECK(r.last_gpu_frame().primitives > 0);
    }
    r.set_counting_statistics(false);
    CHECK_FALSE(r.counting_statistics());
    for (int i = 0; i < 4; ++i) draw_one();
    CHECK_FALSE(r.last_gpu_frame().counted);

    CHECK(osc::renderer::Renderer::validation_error_count() == val_before);
}

TEST_CASE("Split prepare_live_and_ui + render_snapshot matches render() and overlaps SimThread",
          "[renderer][overlap]") {
    if (!osc::test::vulkan_device()) SKIP("no Vulkan device");

    auto files = std::make_unique<osc::test::MemoryMount>();
    files->add("/textures/white.dds", white_dds());
    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::move(files));

    constexpr osc::u32 kSize = 64;
    std::vector<osc::u16> heights((kSize + 1) * (kSize + 1), 0);
    osc::map::Terrain terrain(osc::map::Heightmap(kSize, kSize, 1.0f / 128.0f, std::move(heights)),
                              0.0f, false);

    auto make_renderer = [&](osc::renderer::Renderer& r, const char* name) {
        REQUIRE(r.init(64, 64, name, /*offscreen=*/true));
        r.init_ui_caches(&vfs);
        r.build_scene(&terrain, nullptr, {}, &vfs, nullptr);
        r.set_fixed_frame_dt(1.0f / 60.0f);
        r.set_player_army(0);
        r.camera().set_input_enabled(false);
        r.camera().set_target(32.0f, 32.0f);
        r.camera().set_eye_distance(40.0f);
    };

    osc::renderer::Renderer r_single;
    osc::renderer::Renderer r_split;
    make_renderer(r_single, "single_render");
    make_renderer(r_split, "split_render");

    // Verify adjacency_bonus runs during Phase A with live_sim_locked() == false.
    bool adj_ran = false;
    bool adj_saw_unlocked = false;
    r_split.set_adjacency_bonus([&](osc::sim::EntityId, const std::string&) {
        adj_ran = true;
        adj_saw_unlocked = osc::renderer::RenderScriptScope::live_sim_scripts_allowed() &&
                           !osc::renderer::RenderScriptScope::live_sim_locked();
        return true;
    });
    r_single.set_adjacency_bonus([&](osc::sim::EntityId, const std::string&) { return true; });

    // Minimal UI tree with a solid-colored root control + blueprint IconFadeInZoom
    // so build_outlines exercises adjacency_bonus_ in Phase A.
    osc::lua::LuaState ui_lua;
    REQUIRE(ui_lua.do_string(
        "__blueprints = { ueb0101 = { Display = { Mesh = { IconFadeInZoom = 130 } } } }"));
    lua_State* L = ui_lua.raw();
    osc::ui::UIControlRegistry registry;
    auto root_ptr = std::make_unique<osc::ui::UIControl>();
    osc::ui::UIControl* root = root_ptr.get();
    root->set_solid_color(0xFF336699u);
    root->set_has_solid_color(true);
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, root);
    lua_rawset(L, -3);
    const auto set_num = [&](const char* k, double v) {
        lua_pushstring(L, k);
        lua_pushnumber(L, v);
        lua_rawset(L, -3);
    };
    set_num("Left", 0.0);
    set_num("Top", 0.0);
    set_num("Right", 64.0);
    set_num("Bottom", 64.0);
    set_num("Depth", 1.0);
    lua_pushvalue(L, -1);
    const int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    root->set_lua_table_ref(ref);
    lua_pushstring(L, "__osc_root_frame");
    lua_insert(L, -2);
    lua_rawset(L, LUA_REGISTRYINDEX);
    registry.add(std::move(root_ptr));

    // World snapshot with a structure touching the build ghost + debug line + camera shake.
    osc::sim::WorldSnapshot snap;
    snap.tick = 10;
    snap.serial = 1;
    osc::sim::EntityRecord st;
    st.id = osc::sim::EntityId::of(1, 1);
    st.is_unit = true;
    st.is_structure = true;
    st.army = 0;
    st.position = {30.0f, 0.0f, 30.0f};
    st.footprint_size_x = 2.0f;
    st.footprint_size_z = 2.0f;
    st.skirt_size_x = 2.0f;
    st.skirt_size_z = 2.0f;
    st.health = 100.0f;
    st.max_health = 100.0f;
    snap.entities.push_back(st);
    snap.debug_lines.push_back({{28.0f, 1.0f, 28.0f}, {34.0f, 1.0f, 34.0f}, 0xFF00FF00u});

    osc::renderer::BuildGhost ghost;
    ghost.blueprint_id = "ueb0101";
    ghost.x = 32.0f;
    ghost.y = 0.0f;
    ghost.z = 30.0f;
    ghost.pad_x0 = 31.0f;
    ghost.pad_z0 = 29.0f;
    ghost.pad_x1 = 33.0f;
    ghost.pad_z1 = 31.0f;
    ghost.valid = true;

    osc::sim::WorldEvents events_single;
    events_single.shakes.push_back({32.0f, 32.0f, 50.0f, 2.0f, 0.5f});
    events_single.deaths.push_back({32.0f, 0.0f, 32.0f, 1.0f, 0});
    osc::sim::WorldEvents events_split = events_single;

    const osc::sim::FrameView view(&snap, &snap, 1.0f);
    const osc::u32 val_before = osc::renderer::Renderer::validation_error_count();

    // Single-call render.
    r_single.render(view, events_single, &ghost, L, &registry);
    CHECK(events_single.shakes.empty());
    CHECK(events_single.deaths.empty());

    // Split Phase A -> concurrent SimThread -> Phase B render.
    r_split.prepare_live_and_ui(view, events_split, &ghost, L, &registry);
    CHECK(adj_ran);
    CHECK(adj_saw_unlocked);
    CHECK(events_split.shakes.empty());
    CHECK(events_split.deaths.empty());

    osc::app::SimThread sim_thread;
    std::atomic<bool> sim_ran{false};
    sim_thread.start([&] { sim_ran.store(true, std::memory_order_release); });
    r_split.render_snapshot(view, &ghost, L, &registry);
    sim_thread.wait();
    CHECK(sim_ran.load(std::memory_order_acquire));

    std::ostringstream dump_single;
    std::ostringstream dump_split;
    r_single.dump_frame(dump_single);
    r_split.dump_frame(dump_split);
    CHECK(dump_single.str() == dump_split.str());
    CHECK(r_single.world_shapes().quads().size() == r_split.world_shapes().quads().size());
    CHECK(osc::renderer::Renderer::validation_error_count() == val_before);
}

TEST_CASE("Shared single 1024x1024 fog mask and unchanged-serial skip across world and minimap",
          "[renderer][vision][wave6]") {
    if (!osc::test::vulkan_device()) SKIP("no Vulkan device");

    auto files = std::make_unique<osc::test::MemoryMount>();
    files->add("/textures/white.dds", white_dds());
    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::move(files));

    constexpr osc::u32 kSize = 64;
    std::vector<osc::u16> heights((kSize + 1) * (kSize + 1), 0);
    osc::map::Terrain terrain(osc::map::Heightmap(kSize, kSize, 1.0f / 128.0f, std::move(heights)),
                              0.0f, false);

    osc::renderer::Renderer r;
    REQUIRE(r.init(128, 128, "shared_fog_w6", /*offscreen=*/true));
    r.init_ui_caches(&vfs);
    r.build_scene(&terrain, nullptr, {}, &vfs, nullptr);
    r.set_player_army(0);
    r.set_fog_enabled(true);
    r.camera().set_input_enabled(false);
    r.camera().set_target(32.0f, 32.0f);
    r.camera().set_eye_distance(50.0f);

    osc::sim::WorldSnapshot snap;
    snap.tick = 1;
    snap.serial = 100;
    snap.armies.resize(1);
    snap.armies[0].valid = true;
    snap.sight.army = 0;
    snap.sight.everywhere = false;
    for (osc::u32 i = 0; i < 4; ++i) {
        osc::sim::EntityRecord u;
        u.id = osc::sim::EntityId::of(i + 1, 1);
        u.is_unit = true;
        u.army = 0;
        u.position = {16.0f + static_cast<osc::f32>(i) * 8.0f, 0.0f, 32.0f};
        u.vision_radius = 12.0f;
        snap.entities.push_back(u);
    }

    const osc::u32 val_before = osc::renderer::Renderer::validation_error_count();
    osc::sim::WorldEvents events;
    // Render 6 consecutive frames at serial 100 (FRAMES_IN_FLIGHT = 2).
    for (int f = 0; f < 6; ++f) {
        r.render(osc::sim::FrameView(&snap, &snap, 1.0f), events, nullptr, nullptr);
    }
    // Single shared ping-pong mask: minimap_vision records 0 times, world_vision records once
    // across all 6 frames at serial 100 (reusing active_mask_slot_ across FRAMES_IN_FLIGHT=2).
    CHECK(r.minimap_vision().mask_records_total() == 0);
    CHECK(r.minimap_vision().drawn());
    CHECK(r.minimap_vision().circles().size() == 4);
    CHECK(r.world_vision().mask_records_total() == 1);
    CHECK(r.world_vision().circle_uploads_total() == 1);

    // Advancing serial to 101 flips active_mask_slot_ once and skips subsequent frames.
    snap.tick = 2;
    snap.serial = 101;
    for (int f = 0; f < 4; ++f) {
        r.render(osc::sim::FrameView(&snap, &snap, 1.0f), events, nullptr, nullptr);
    }
    CHECK(r.minimap_vision().mask_records_total() == 0);
    CHECK(r.world_vision().mask_records_total() == 2);
    CHECK(r.world_vision().circle_uploads_total() == 2);

    // Consecutive serial flips across alternating fi stay WAR-free with 0 validation errors.
    snap.tick = 3;
    snap.serial = 102;
    r.render(osc::sim::FrameView(&snap, &snap, 1.0f), events, nullptr, nullptr);
    snap.tick = 4;
    snap.serial = 103;
    r.render(osc::sim::FrameView(&snap, &snap, 1.0f), events, nullptr, nullptr);
    CHECK(r.world_vision().mask_records_total() == 4);
    CHECK(r.world_vision().circle_uploads_total() == 4);
    CHECK(osc::renderer::Renderer::validation_error_count() == val_before);
}

TEST_CASE("MinimapRenderer icon cache hits on unchanged serial and invalidates on selection change",
          "[renderer][minimap][wave6]") {
    if (!osc::test::vulkan_device()) SKIP("no Vulkan device");

    auto files = std::make_unique<osc::test::MemoryMount>();
    files->add("/textures/white.dds", white_dds());
    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::move(files));

    osc::lua::LuaState lua;
    osc::blueprints::BlueprintStore store(lua.raw());
    lua.set_blueprint_store(&store);
    osc::lua::register_blueprint_store_bindings(lua);
    REQUIRE(lua.do_string(R"(
        __blueprints = {}
        local ubp = {
            BlueprintId = 'icon_unit',
            Source = '/units/icon_unit/icon_unit_unit.bp',
            StrategicIconName = '/textures/white.dds',
        }
        RegisterUnitBlueprint(ubp)
        __blueprints['icon_unit'] = ubp
    )")
                .ok());

    constexpr osc::u32 kSize = 64;
    std::vector<osc::u16> heights((kSize + 1) * (kSize + 1), 0);
    osc::map::Terrain terrain(osc::map::Heightmap(kSize, kSize, 1.0f / 128.0f, std::move(heights)),
                              0.0f, false);

    osc::renderer::Renderer r;
    REQUIRE(r.init(128, 128, "minimap_cache_w6", /*offscreen=*/true));
    r.init_ui_caches(&vfs);
    r.build_scene(&terrain, &store, {}, &vfs, lua.raw());

    osc::renderer::MinimapRenderer minimap;
    minimap.build_terrain_texture(terrain, r.texture_cache());
    osc::renderer::StrategicIconRenderer icons;
    icons.build_atlas(r.texture_cache());
    minimap.set_icons(&icons);

    osc::renderer::Camera cam;
    cam.set_target(32.0f, 32.0f);
    cam.set_eye_distance(50.0f);

    osc::sim::WorldSnapshot snap;
    snap.tick = 1;
    snap.serial = 42;
    snap.armies.resize(1);
    snap.armies[0].valid = true;
    osc::sim::EntityRecord u;
    u.id = osc::sim::EntityId::of(1, 1);
    u.is_unit = true;
    u.army = 0;
    u.blueprint_id = osc::InternedString("icon_unit");
    u.position = {32.0f, 0.0f, 32.0f};
    snap.entities.push_back(u);

    std::unordered_set<osc::sim::EntityId> selected;
    std::vector<osc::renderer::UIQuad> warm, q1, q2, q3;
    const osc::sim::FrameView view(&snap, &snap, 1.0f);
    // Warm async texture reads (e.g. generic icon lookups in mock VFS) so
    // TextureCache::loading() reaches 0 before checking steady-state hits.
    minimap.paint(view, cam, r.texture_cache(), 0, 0, 100, 100, 128, 128, &selected, lua.raw(),
                  warm);
    r.texture_cache().wait_reads();
    r.texture_cache().flush_uploads();

    const osc::u64 misses_after_warm = minimap.icon_cache_misses();
    minimap.paint(view, cam, r.texture_cache(), 0, 0, 100, 100, 128, 128, &selected, lua.raw(), q1);
    CHECK(minimap.icon_cache_misses() == misses_after_warm + 1);
    CHECK(minimap.icon_cache_hits() == 0);

    // Pan camera on the same snapshot serial: icon cache hits, live frustum updates cleanly.
    cam.set_target(20.0f, 20.0f);
    minimap.paint(view, cam, r.texture_cache(), 0, 0, 100, 100, 128, 128, &selected, lua.raw(), q2);
    CHECK(minimap.icon_cache_misses() == misses_after_warm + 1);
    CHECK(minimap.icon_cache_hits() == 1);

    // Changing selection invalidates the cache immediately.
    selected.insert(u.id);
    minimap.paint(view, cam, r.texture_cache(), 0, 0, 100, 100, 128, 128, &selected, lua.raw(), q3);
    CHECK(minimap.icon_cache_misses() == misses_after_warm + 2);
}

TEST_CASE("Wave C: missile icon glow advances once per frame regardless of missile count",
          "[renderer][icons]") {
    if (!osc::test::vulkan_device()) SKIP("no Vulkan device");

    auto files = std::make_unique<osc::test::MemoryMount>();
    files->add("/textures/ui/missile.dds", white_dds());
    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::move(files));

    osc::lua::LuaState lua;
    REQUIRE(lua.do_string(R"lua(
        __blueprints = {
            tactical_missile = {
                Categories = { 'PROJECTILE' },
                StrategicIconName = '/textures/ui/missile.dds',
            },
        }
    )lua"));

    osc::renderer::Renderer r;
    REQUIRE(r.init(128, 128, "wave_c_missile_glow", /*offscreen=*/true));
    r.init_ui_caches(&vfs);
    REQUIRE(r.texture_cache().get_blocking("/textures/ui/missile.dds") != nullptr);

    osc::renderer::Camera cam;
    cam.init(512.0f, 512.0f);
    cam.set_target(128.0f, 128.0f);
    cam.set_eye_distance(200.0f);
    const auto vp = cam.view_proj(1.0f);

    const auto run_with_missiles = [&](osc::u32 count) {
        osc::renderer::StrategicIconRenderer icons;
        icons.build_atlas(r.texture_cache());
        icons.set_projectile_icons(true);
        icons.set_projectile_glow(true);
        icons.set_sync_textures(true);

        osc::sim::WorldSnapshot snap;
        snap.tick = 1;
        snap.armies.resize(1);
        snap.armies[0].valid = true;
        for (osc::u32 i = 0; i < count; ++i) {
            osc::sim::EntityRecord p;
            p.id = osc::sim::EntityId::of(100 + i, 1);
            p.army = 0;
            p.is_projectile = true;
            p.blueprint_id = osc::InternedString("tactical_missile");
            p.position = {120.0f + static_cast<osc::f32>(i), 5.0f, 128.0f};
            snap.entities.push_back(p);
        }
        const osc::sim::FrameView view(&snap, &snap, 1.0f);
        icons.update(view, cam, vp, nullptr, r.texture_cache(), 512, 512, lua.raw(), 0.1f);
        REQUIRE(icons.projectile_icons().size() == count);
        for (const auto& icon : icons.projectile_icons()) {
            CHECK(icon.glow == icons.projectile_icons().front().glow);
        }
        return icons.glow_time();
    };

    const osc::f32 one_missile = run_with_missiles(1);
    const osc::f32 ten_missiles = run_with_missiles(10);
    CHECK(one_missile > 0.0f);
    CHECK(one_missile == ten_missiles);
}
