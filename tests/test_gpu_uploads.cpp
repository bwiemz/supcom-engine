#include <catch2/catch_test_macros.hpp>

#include "app/sim_thread.hpp"
#include "blueprints/blueprint_store.hpp"
#include "lua/blueprint_bindings.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/user_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "renderer/camera.hpp"
#include "renderer/gpu_uploads.hpp"
#include "renderer/minimap_renderer.hpp"
#include "renderer/playable_rect.hpp"
#include "renderer/render_scripts.hpp"
#include "renderer/renderer.hpp"
#include "renderer/runtime_decal_renderer.hpp"
#include "renderer/strategic_icon_renderer.hpp"
#include "renderer/texture_cache.hpp"
#include "renderer/ui_renderer.hpp"
#include "renderer/unit_renderer.hpp"
#include "renderer/vision_renderer.hpp"
#include "renderer/vk_cmd.hpp"
#include "sim/decal.hpp"
#include "sim/sim_state.hpp"
#include "sim/world_snapshot.hpp"
#include "support/memory_mount.hpp"
#include "support/vulkan_device.hpp"
#include "ui/ui_control.hpp"
#include "ui/world_view.hpp"
#include "vfs/virtual_file_system.hpp"

#include <fmt/format.h>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::vector<char> white_dds() {
    constexpr osc::u32 kSide = 4;
    std::vector<char> d(128 + kSide * kSide * 4, static_cast<char>(0xFF));
    std::memset(d.data(), 0, 128);
    const auto put = [&](size_t offset, osc::u32 v) { std::memcpy(d.data() + offset, &v, 4); };
    std::memcpy(d.data(), "DDS ", 4);
    put(4, 124);
    put(8, 0x1 | 0x2 | 0x4 | 0x8 | 0x1000);
    put(12, kSide);
    put(16, kSide);
    put(20, kSide * 4);
    put(28, 1);
    put(76, 32);
    put(80, 0x40 | 0x1);
    put(88, 32);
    put(92, 0x00FF0000);
    put(96, 0x0000FF00);
    put(100, 0x000000FF);
    put(104, 0xFF000000);
    put(108, 0x1000);
    return d;
}

/// Minimal valid SCM v5 binary with 3 vertices (1 triangle) and 0 bones.
std::vector<char> triangle_scm() {
    constexpr osc::u32 kHeaderSize = 48;
    constexpr osc::u32 kVertCount = 3;
    constexpr osc::u32 kVertSize = 68;
    constexpr osc::u32 kIndexCount = 3;
    constexpr osc::u32 kVertOffset = kHeaderSize;
    constexpr osc::u32 kIndexOffset = kVertOffset + kVertCount * kVertSize;
    constexpr osc::u32 kTotalSize = kIndexOffset + kIndexCount * 2;
    std::vector<char> d(kTotalSize, 0);
    const auto put_u32 = [&](size_t off, osc::u32 v) { std::memcpy(d.data() + off, &v, 4); };
    const auto put_u16 = [&](size_t off, osc::u16 v) { std::memcpy(d.data() + off, &v, 2); };
    const auto put_f32 = [&](size_t off, osc::f32 v) { std::memcpy(d.data() + off, &v, 4); };
    std::memcpy(d.data(), "MODL", 4);
    put_u32(4, 5); // version
    put_u32(8, kHeaderSize);
    put_u32(12, 0); // bone_count
    put_u32(16, kVertOffset);
    put_u32(20, 0);
    put_u32(24, kVertCount);
    put_u32(28, kIndexOffset);
    put_u32(32, kIndexCount);
    const std::array<std::array<osc::f32, 3>, 3> pos = {
        {{0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}}};
    for (osc::u32 i = 0; i < kVertCount; ++i) {
        const size_t base = kVertOffset + static_cast<size_t>(i) * kVertSize;
        put_f32(base + 0, pos[i][0]);
        put_f32(base + 4, pos[i][1]);
        put_f32(base + 8, pos[i][2]);
        put_f32(base + 16, 1.0f); // normal y = 1
    }
    put_u16(kIndexOffset + 0, 0);
    put_u16(kIndexOffset + 2, 1);
    put_u16(kIndexOffset + 4, 2);
    return d;
}

osc::u64 bone_pose_digest(const std::vector<osc::sim::BoneMatrix>& mats) {
    std::string pose;
    for (const auto& m : mats) {
        for (osc::f32 v : m) pose += fmt::format("{:.4f},", v);
    }
    osc::u64 h = 1469598103934665603ULL;
    for (unsigned char c : pose) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

} // namespace

TEST_CASE("Textures loaded between frames don't wait for the queue", "[renderer][texture_cache]") {
    if (!osc::test::vulkan_device()) SKIP("no Vulkan device");
    auto files = std::make_unique<osc::test::MemoryMount>();
    files->add("/textures/blocking.dds", white_dds());
    files->add("/textures/async.dds", white_dds());
    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::move(files));
    osc::renderer::Renderer r;
    REQUIRE(r.init(64, 64, "uploads", /*offscreen=*/true));
    r.init_ui_caches(&vfs);
    (void)osc::renderer::take_command_counts();

    osc::renderer::TextureCache& textures = r.texture_cache();
    CHECK(textures.get_blocking("/textures/blocking.dds") != nullptr);
    CHECK(textures.get("/textures/async.dds") == nullptr);
    textures.wait_reads();
    textures.flush_uploads();
    CHECK(textures.get("/textures/async.dds") != nullptr);
    CHECK(textures.get_raw("raw", white_dds()) != nullptr);
    const std::array<osc::u8, 16> pixels{};
    CHECK(textures.upload_rgba("pixels", pixels.data(), 2, 2) != nullptr);
    CHECK(osc::renderer::take_command_counts().upload_waits == 0);
}

TEST_CASE("RuntimeDecalRenderer loads splats asynchronously and gathers decals incrementally",
          "[renderer][runtime_decals]") {
    if (!osc::test::vulkan_device()) SKIP("no Vulkan device");

    auto files = std::make_unique<osc::test::MemoryMount>();
    files->add("/textures/splat_async.dds", white_dds());
    files->add("/textures/decal.dds", white_dds());
    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::move(files));

    constexpr osc::u32 kSize = 16;
    std::vector<osc::u16> heights((kSize + 1) * (kSize + 1), 0);
    osc::map::Terrain terrain(osc::map::Heightmap(kSize, kSize, 1.0f / 128.0f, std::move(heights)),
                              0.0f, false);

    osc::renderer::Renderer r;
    REQUIRE(r.init(64, 64, "runtime_decals", /*offscreen=*/true));
    r.init_ui_caches(&vfs);
    r.build_scene(&terrain, nullptr, {}, &vfs, nullptr);
    r.set_decals_enabled(true);
    r.set_player_army(0);
    r.camera().set_input_enabled(false);
    r.camera().set_target(8.0f, 8.0f);
    r.camera().set_eye_distance(20.0f);

    osc::sim::WorldSnapshot snap;
    osc::sim::WorldEvents events;
    const auto render_snap = [&](osc::u32 tick) {
        snap.tick = tick;
        r.render(osc::sim::FrameView(&snap, &snap, 1.0f), events, nullptr, nullptr);
    };
    const auto add_effect = [&](osc::u32 id, bool splat, const std::string& tex, osc::f32 x,
                                osc::f32 z) {
        auto spec = std::make_shared<osc::sim::DecalSpec>();
        spec->splat = splat;
        spec->type = splat ? "" : "Albedo";
        spec->texture1 = tex;
        spec->position = {x, 0.0f, z};
        spec->size_x = 4.0f;
        spec->size_z = 4.0f;
        spec->lod = 1000.0f;
        osc::sim::EffectRecord& rec = snap.effects.emplace_back();
        rec.id = id;
        rec.type = splat ? osc::sim::EffectType::SPLAT : osc::sim::EffectType::DECAL;
        rec.decal = std::move(spec);
        rec.seen_by = 1u;
    };
    const auto remove_effect = [&](osc::u32 id) {
        std::erase_if(snap.effects,
                      [id](const osc::sim::EffectRecord& rec) { return rec.id == id; });
    };

    // 1. Splat texture loads asynchronously without blocking the render thread.
    add_effect(1, true, "/textures/splat_async.dds", 8.0f, 8.0f);
    (void)osc::renderer::take_command_counts();
    render_snap(1);
    CHECK(r.runtime_decals().splat_count() == 0);
    CHECK(r.texture_cache().pending("/textures/splat_async.dds"));
    CHECK(osc::renderer::take_command_counts().upload_waits == 0);

    // Once the background VFS read completes, the next frame flushes and draws it.
    r.texture_cache().wait_reads();
    render_snap(1);
    CHECK(r.runtime_decals().splat_count() == 1);
    CHECK_FALSE(r.texture_cache().pending("/textures/splat_async.dds"));

    // 2. Incremental decal index gathering: append-only only gathers newly added decals.
    add_effect(10, false, "/textures/decal.dds", 6.0f, 6.0f);
    add_effect(11, false, "/textures/decal.dds", 10.0f, 10.0f);
    render_snap(2);
    REQUIRE(r.runtime_decals().decal_draws().size() == 2);
    CHECK(r.runtime_decals().gathered_decals_total() == 2);
    const std::vector<osc::u32> indices_after_two = r.runtime_decals().gathered_indices();
    REQUIRE_FALSE(indices_after_two.empty());

    add_effect(12, false, "/textures/decal.dds", 8.0f, 10.0f);
    render_snap(3);
    REQUIRE(r.runtime_decals().decal_draws().size() == 3);
    CHECK(r.runtime_decals().gathered_decals_total() == 3);
    REQUIRE(r.runtime_decals().gathered_indices().size() > indices_after_two.size());
    CHECK(std::equal(indices_after_two.begin(), indices_after_two.end(),
                     r.runtime_decals().gathered_indices().begin()));

    // 3. Expiring a middle decal compacts surviving indices without re-gathering survivors.
    remove_effect(11);
    for (osc::u32 tick = 4; tick <= 10; ++tick) render_snap(tick);
    REQUIRE(r.runtime_decals().decals().decals().size() == 2);
    CHECK(r.runtime_decals().gathered_decals_total() == 3);

    // 4. Simultaneous expiration + append reuses surviving decals and gathers only the new one.
    remove_effect(10);
    for (osc::u32 tick = 11; tick <= 15; ++tick) render_snap(tick);
    add_effect(13, false, "/textures/decal.dds", 6.0f, 10.0f);
    render_snap(16);
    REQUIRE(r.runtime_decals().decals().decals().size() == 2);
    CHECK(r.runtime_decals().decals().decals()[0].id == 12);
    CHECK(r.runtime_decals().decals().decals()[1].id == 13);
    CHECK(r.runtime_decals().gathered_decals_total() == 4);
    const std::vector<osc::u32> incremental_indices = r.runtime_decals().gathered_indices();
    struct DrawSnapshot {
        osc::u32 first_index;
        osc::u32 index_count;
        std::array<osc::f32, 4> u;
        std::array<osc::f32, 4> v;
    };
    std::vector<DrawSnapshot> incremental_draws;
    for (const auto& d : r.runtime_decals().decal_draws()) {
        DrawSnapshot ds{d.first_index, d.index_count, {}, {}};
        std::memcpy(ds.u.data(), d.u, sizeof(d.u));
        std::memcpy(ds.v.data(), d.v, sizeof(d.v));
        incremental_draws.push_back(ds);
    }

    // Fresh gather from scratch on the exact same snapshot must produce identical indices/draws.
    r.clear_scene();
    r.build_scene(&terrain, nullptr, {}, &vfs, nullptr);
    r.set_decals_enabled(true);
    r.set_player_army(0);
    r.camera().set_input_enabled(false);
    r.camera().set_target(8.0f, 8.0f);
    r.camera().set_eye_distance(20.0f);
    render_snap(16);
    CHECK(r.runtime_decals().gathered_indices() == incremental_indices);
    REQUIRE(r.runtime_decals().decal_draws().size() == incremental_draws.size());
    for (size_t i = 0; i < incremental_draws.size(); ++i) {
        const auto& fresh = r.runtime_decals().decal_draws()[i];
        CHECK(fresh.first_index == incremental_draws[i].first_index);
        CHECK(fresh.index_count == incremental_draws[i].index_count);
        for (size_t k = 0; k < 4; ++k) {
            CHECK(std::bit_cast<osc::u32>(fresh.u[k]) ==
                  std::bit_cast<osc::u32>(incremental_draws[i].u[k]));
            CHECK(std::bit_cast<osc::u32>(fresh.v[k]) ==
                  std::bit_cast<osc::u32>(incremental_draws[i].v[k]));
        }
    }

    // 5. An earlier tick (new game) clears cached geometry even if effect IDs repeat.
    snap.effects.clear();
    add_effect(12, false, "/textures/decal.dds", 4.0f, 4.0f);
    render_snap(1);
    REQUIRE(r.runtime_decals().decals().decals().size() == 1);
    CHECK(r.runtime_decals().gathered_indices() != incremental_indices);
}

TEST_CASE("UnitRenderer MeshStage bucketing, HideBone preservation, bone fast paths, and GPUMesh "
          "descriptor cache",
          "[renderer][unit_renderer]") {
    if (!osc::test::vulkan_device()) SKIP("no Vulkan device");

    auto files = std::make_unique<osc::test::MemoryMount>();
    files->add("/textures/white.dds", white_dds());
    files->add("/meshes/tri.scm", triangle_scm());
    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::move(files));

    osc::lua::LuaState lua;
    osc::blueprints::BlueprintStore store(lua.raw());
    lua.set_blueprint_store(&store);
    osc::lua::register_blueprint_store_bindings(lua);
    const auto loaded = lua.do_string(R"(
        __blueprints = {}
        local function reg_mesh(id, shader)
            local bp = {
                BlueprintId = id,
                Source = id,
                LODs = {
                    {
                        MeshName = '/meshes/tri.scm',
                        AlbedoName = '/textures/white.dds',
                        ShaderName = shader,
                        LODCutoff = 1000,
                    },
                },
            }
            RegisterMeshBlueprint(bp)
            __blueprints[id] = bp
        end
        reg_mesh('/meshes/unit_mesh', 'Unit')
        reg_mesh('/meshes/alpha_mesh', 'AlphaFade')
        reg_mesh('/meshes/shield_mesh', 'ShieldUEF')
        reg_mesh('/meshes/kelp_mesh', 'UnderwaterClutter')
        reg_mesh('/meshes/noop_mesh', 'Shield')

        local ubp = {
            BlueprintId = 'test_unit',
            Source = '/units/test_unit/test_unit_unit.bp',
            Display = { MeshBlueprint = '/meshes/unit_mesh', UniformScale = 1.0 },
        }
        RegisterUnitBlueprint(ubp)
        __blueprints['test_unit'] = ubp
    )");
    UNSCOPED_INFO((loaded.ok() ? std::string() : loaded.error().message));
    REQUIRE(loaded.ok());

    constexpr osc::u32 kSize = 32;
    std::vector<osc::u16> heights((kSize + 1) * (kSize + 1), 0);
    osc::map::Terrain terrain(osc::map::Heightmap(kSize, kSize, 1.0f / 128.0f, std::move(heights)),
                              0.0f, false);

    osc::renderer::Renderer r;
    REQUIRE(r.init(64, 64, "unit_renderer_w4", /*offscreen=*/true));
    r.init_ui_caches(&vfs);
    r.build_scene(&terrain, &store,
                  {"test_unit", "/meshes/alpha_mesh", "/meshes/shield_mesh", "/meshes/kelp_mesh",
                   "/meshes/noop_mesh"},
                  &vfs, lua.raw());
    r.camera().set_input_enabled(false);
    r.camera().set_target(16.0f, 16.0f);
    r.camera().set_eye_distance(30.0f);

    const osc::u32 val_before = osc::renderer::Renderer::validation_error_count();
    osc::sim::WorldEvents events;

    // 1. Pre-bucketed MeshStage lists across all 5 stages (and stage-less Shield skipped).
    osc::sim::WorldSnapshot snap_stages;
    snap_stages.tick = 1;
    snap_stages.serial = 1;
    snap_stages.armies.resize(1);
    snap_stages.armies[0].valid = true;
    const auto add_ent = [&](osc::u32 moho, bool is_unit, const char* bp, const char* ov) {
        osc::sim::EntityRecord& e = snap_stages.entities.emplace_back();
        e.id = osc::sim::EntityId::of(moho, 1);
        e.position = {16.0f, 0.0f, 16.0f};
        e.is_unit = is_unit;
        e.army = 0;
        e.blueprint_id = osc::InternedString(bp);
        e.mesh_override = osc::InternedString(ov);
        return &e;
    };
    add_ent(1, true, "test_unit", "");            // Unit -> BeforeWater + Reflection
    add_ent(2, false, "", "/meshes/alpha_mesh");  // AlphaFade -> AfterWater
    add_ent(3, false, "", "/meshes/shield_mesh"); // ShieldUEF -> AfterEffects
    add_ent(4, false, "", "/meshes/kelp_mesh");   // UnderwaterClutter -> BeforeWaterAfterEffects
    add_ent(5, false, "", "/meshes/noop_mesh");   // Shield -> no render stage

    r.render(osc::sim::FrameView(&snap_stages, &snap_stages, 1.0f), events, nullptr, lua.raw());
    const auto& ur = r.unit_renderer();
    CHECK(ur.stage_groups(osc::renderer::MeshStage::BeforeWater).size() == 1);
    CHECK(ur.stage_groups(osc::renderer::MeshStage::Reflection).size() == 1);
    CHECK(ur.stage_groups(osc::renderer::MeshStage::AfterWater).size() == 1);
    CHECK(ur.stage_groups(osc::renderer::MeshStage::AfterEffects).size() == 1);
    CHECK(ur.stage_groups(osc::renderer::MeshStage::BeforeWaterAfterEffects).size() == 1);
    CHECK_FALSE(ur.has_map_imager());
    // Cached GPUMesh descriptors populated once textures are ready.
    REQUIRE(!ur.mesh_groups().empty());
    CHECK(ur.mesh_groups().front().mesh->cached_textures_ready);
    CHECK(ur.mesh_groups().front().mesh->cached_descriptors_ready);

    // 2. HideBone preservation (bone_count == 0 && hidden_bones != 0) + unchanged-bone fast path +
    // animated-bone interpolation.
    const osc::sim::BoneMatrix kIdentity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const osc::sim::BoneMatrix kHidden = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1000, 0, 1};
    osc::sim::BoneMatrix pose_a = kIdentity;
    pose_a[12] = 2.0f;
    osc::sim::BoneMatrix pose_b = kIdentity;
    pose_b[12] = 6.0f;
    osc::sim::BoneMatrix pose_mid = kIdentity;
    pose_mid[12] = 4.0f;

    osc::sim::WorldSnapshot prev;
    prev.tick = 2;
    prev.serial = 2;
    prev.armies.resize(1);
    prev.armies[0].valid = true;

    osc::sim::WorldSnapshot cur;
    cur.tick = 3;
    cur.serial = 3;
    cur.previous_serial = prev.serial;
    cur.armies.resize(1);
    cur.armies[0].valid = true;

    // Unit 10: bone_count == 0, skeleton_bones == 3, hidden_bones = bit 2 (Wave 3 HideBone fix).
    {
        osc::sim::EntityRecord e;
        e.id = osc::sim::EntityId::of(10, 1);
        e.position = {14.0f, 0.0f, 16.0f};
        e.is_unit = true;
        e.army = 0;
        e.blueprint_id = osc::InternedString("test_unit");
        e.bone_count = 0;
        e.skeleton_bones = 3;
        e.hidden_bones = (1ull << 2u);
        prev.entities.push_back(e);
        cur.entities.push_back(e);
        cur.previous.push_back(0);
    }
    // Unit 11: unchanged pose between prev and cur (hits memcmp == 0 fast path at alpha = 0.5).
    {
        osc::sim::EntityRecord e;
        e.id = osc::sim::EntityId::of(11, 1);
        e.position = {16.0f, 0.0f, 16.0f};
        e.is_unit = true;
        e.army = 0;
        e.blueprint_id = osc::InternedString("test_unit");
        e.bone_offset = static_cast<osc::u32>(prev.bones.size());
        e.bone_count = 3;
        prev.bones.insert(prev.bones.end(), {pose_a, kIdentity, kIdentity});
        cur.bones.insert(cur.bones.end(), {pose_a, kIdentity, kIdentity});
        prev.entities.push_back(e);
        cur.entities.push_back(e);
        cur.previous.push_back(1);
    }
    // Unit 12: animated pose between prev (x=2) and cur (x=6) at alpha = 0.5 -> midpoint (x=4).
    {
        osc::sim::EntityRecord e;
        e.id = osc::sim::EntityId::of(12, 1);
        e.position = {18.0f, 0.0f, 16.0f};
        e.is_unit = true;
        e.army = 0;
        e.blueprint_id = osc::InternedString("test_unit");
        e.bone_offset = static_cast<osc::u32>(prev.bones.size());
        e.bone_count = 3;
        prev.bones.insert(prev.bones.end(), {pose_a, kIdentity, kIdentity});
        cur.bones.insert(cur.bones.end(), {pose_b, kIdentity, kIdentity});
        prev.entities.push_back(e);
        cur.entities.push_back(e);
        cur.previous.push_back(2);
    }

    r.render(osc::sim::FrameView(&prev, &cur, 0.5f), events, nullptr, lua.raw());
    REQUIRE(ur.mesh_groups().size() == 1);
    CHECK(ur.mesh_groups().front().bones_per_instance == 3);

    std::ostringstream dump;
    ur.dump(dump);
    const std::string text = dump.str();
    const std::string want_hidden =
        fmt::format("bones 3 {:016x}", bone_pose_digest({kIdentity, kIdentity, kHidden}));
    const std::string want_static =
        fmt::format("bones 3 {:016x}", bone_pose_digest({pose_a, kIdentity, kIdentity}));
    const std::string want_interp =
        fmt::format("bones 3 {:016x}", bone_pose_digest({pose_mid, kIdentity, kIdentity}));
    INFO(text);
    CHECK(text.find(want_hidden) != std::string::npos);
    CHECK(text.find(want_static) != std::string::npos);
    CHECK(text.find(want_interp) != std::string::npos);
    CHECK(osc::renderer::Renderer::validation_error_count() == val_before);
}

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

TEST_CASE("UIRenderer::collect_ui performs zero GPU slot writes before finish_and_upload",
          "[renderer][ui][overlap]") {
    osc::lua::LuaState ui_lua;
    lua_State* L = ui_lua.raw();
    osc::ui::UIControlRegistry registry;
    auto root_ptr = std::make_unique<osc::ui::UIControl>();
    osc::ui::UIControl* root = root_ptr.get();
    root->set_solid_color(0xFFFFFFFFu);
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
    set_num("Right", 100.0);
    set_num("Bottom", 50.0);
    set_num("Depth", 1.0);
    lua_pushvalue(L, -1);
    const int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    root->set_lua_table_ref(ref);
    lua_pushstring(L, "__osc_root_frame");
    lua_insert(L, -2);
    lua_rawset(L, LUA_REGISTRYINDEX);
    registry.add(std::move(root_ptr));

    // Uninitialized UIRenderer has null instance_mapped_ (no GPU device needed):
    // collect_ui runs purely on CPU and stages quads without touching GPU buffers.
    osc::renderer::UIRenderer ui_renderer;
    osc::renderer::TextureCache textures;
    osc::renderer::FontCache fonts;
    ui_renderer.collect_ui(L, registry, textures, fonts, 100, 50, 0.0f, 0.0f);
    CHECK(ui_renderer.has_staged_ui());
    CHECK(ui_renderer.staged_quad_count() == 1);
    CHECK(ui_renderer.quad_count() == 0);
}

TEST_CASE("RuntimeDecalRenderer 64x64 spatial tile grid draw-order parity, strategic LOD bypass, "
          "async prefetch, and 25% tombstone compaction",
          "[renderer][decals][wave6]") {
    if (!osc::test::vulkan_device()) SKIP("no Vulkan device");

    auto files = std::make_unique<osc::test::MemoryMount>();
    files->add("/textures/d_async.dds", white_dds());
    files->add("/textures/s_grid.dds", white_dds());
    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::move(files));

    constexpr osc::u32 kSize = 256;
    std::vector<osc::u16> heights((kSize + 1) * (kSize + 1), 0);
    osc::map::Terrain terrain(osc::map::Heightmap(kSize, kSize, 1.0f / 128.0f, std::move(heights)),
                              0.0f, false);

    osc::renderer::Renderer r;
    REQUIRE(r.init(128, 128, "decal_grid_w6", /*offscreen=*/true));
    r.init_ui_caches(&vfs);
    r.build_scene(&terrain, nullptr, {}, &vfs, nullptr);
    r.set_decals_enabled(true);
    r.set_player_army(0);
    r.camera().set_input_enabled(false);
    r.camera().set_target(128.0f, 128.0f);
    r.camera().set_eye_distance(80.0f);

    osc::sim::WorldSnapshot snap;
    snap.armies.resize(1);
    snap.armies[0].valid = true;
    osc::sim::WorldEvents events;
    const auto render_tick = [&](osc::u32 tick) {
        snap.tick = tick;
        snap.serial = tick;
        r.render(osc::sim::FrameView(&snap, &snap, 1.0f), events, nullptr, nullptr);
    };

    const auto add = [&](osc::u32 id, bool splat, const char* tex, osc::f32 x, osc::f32 z,
                         osc::f32 lod) {
        auto spec = std::make_shared<osc::sim::DecalSpec>();
        spec->splat = splat;
        spec->type = splat ? "" : "Albedo";
        spec->texture1 = tex;
        spec->position = {x, 0.0f, z};
        spec->size_x = 4.0f;
        spec->size_z = 4.0f;
        spec->lod = lod;
        osc::sim::EffectRecord& rec = snap.effects.emplace_back();
        rec.id = id;
        rec.type = splat ? osc::sim::EffectType::SPLAT : osc::sim::EffectType::DECAL;
        rec.decal = std::move(spec);
        rec.seen_by = 1u;
    };

    // Place 20 decals and 20 splats interleaved across different 64x64 tiles around camera target.
    const std::array<std::array<osc::f32, 2>, 4> kTilePts = {{
        {110.0f, 110.0f},
        {140.0f, 110.0f},
        {110.0f, 140.0f},
        {140.0f, 140.0f},
    }};
    for (osc::u32 i = 0; i < 20; ++i) {
        const auto& pt = kTilePts[i % 4];
        const osc::u32 row = i / 5u;
        add(100 + i, false, "/textures/d_async.dds", pt[0] + static_cast<osc::f32>(i % 3u),
            pt[1] + static_cast<osc::f32>(row), 250.0f);
        add(200 + i, true, "/textures/s_grid.dds", pt[0] + static_cast<osc::f32>(i % 3u),
            pt[1] + static_cast<osc::f32>(row), 250.0f);
    }

    // 1. Decal gather prefetches asynchronously with zero upload_waits stalls.
    (void)osc::renderer::take_command_counts();
    render_tick(1);
    CHECK(osc::renderer::take_command_counts().upload_waits == 0);
    r.texture_cache().wait_reads();
    render_tick(1);

    // 2. Tile-grid draw order matches exact ascending insertion ID order.
    const auto& draws = r.runtime_decals().decal_draws();
    REQUIRE(draws.size() == 20);
    for (size_t i = 0; i < draws.size(); ++i) {
        CHECK(draws[i].decal->id == 100 + i);
    }
    CHECK(r.runtime_decals().splat_count() == 20);

    // 3. Strategic zoom past max cutoff LOD bypasses all decals and splats in O(1).
    r.camera().set_eye_distance(800.0f);
    render_tick(2);
    CHECK(r.runtime_decals().decal_draws().empty());
    CHECK(r.runtime_decals().splat_count() == 0);
    r.camera().set_eye_distance(80.0f);
    render_tick(3);
    CHECK(r.runtime_decals().decal_draws().size() == 20);

    // 4. Expiring 1 of 20 decals (5% < 25%) defers index compaction (zero compactions).
    const osc::u64 compactions_before = r.runtime_decals().index_compactions_total();
    std::erase_if(snap.effects, [](const osc::sim::EffectRecord& e) { return e.id == 105; });
    for (osc::u32 t = 4; t <= 10; ++t) render_tick(t);
    CHECK(r.runtime_decals().decal_draws().size() == 19);
    CHECK(r.runtime_decals().index_compactions_total() == compactions_before);

    // 5. Expiring 5 more decals (6/20 = 30% >= 25%) triggers exactly one compaction.
    std::erase_if(snap.effects,
                  [](const osc::sim::EffectRecord& e) { return e.id >= 100 && e.id <= 104; });
    for (osc::u32 t = 11; t <= 17; ++t) render_tick(t);
    CHECK(r.runtime_decals().decal_draws().size() == 14);
    CHECK(r.runtime_decals().index_compactions_total() == compactions_before + 1);
}

TEST_CASE("UnitRenderer StaticPropGrid tombstone filtering, playable_rect birth parity, and "
          "strategic bypass",
          "[renderer][unit_renderer][wave6]") {
    if (!osc::test::vulkan_device()) SKIP("no Vulkan device");

    auto files = std::make_unique<osc::test::MemoryMount>();
    files->add("/textures/white.dds", white_dds());
    files->add("/meshes/tri.scm", triangle_scm());
    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::move(files));

    osc::lua::LuaState lua;
    osc::blueprints::BlueprintStore store(lua.raw());
    lua.set_blueprint_store(&store);
    osc::lua::register_blueprint_store_bindings(lua);
    REQUIRE(lua.do_string(R"(
        __blueprints = {}
        local mbp = {
            BlueprintId = '/meshes/prop_mesh',
            Source = '/meshes/prop_mesh',
            LODs = { { MeshName = '/meshes/tri.scm', AlbedoName = '/textures/white.dds',
                       ShaderName = 'NormalMappedAlpha', LODCutoff = 500 } },
        }
        RegisterMeshBlueprint(mbp)
        __blueprints['/meshes/prop_mesh'] = mbp
        local pbp = {
            BlueprintId = 'test_prop',
            Source = '/props/test_prop/test_prop_prop.bp',
            Display = { MeshBlueprint = '/meshes/prop_mesh', UniformScale = 1.0 },
        }
        RegisterPropBlueprint(pbp)
        __blueprints['test_prop'] = pbp
    )")
                .ok());

    constexpr osc::u32 kSize = 256;
    std::vector<osc::u16> heights((kSize + 1) * (kSize + 1), 0);
    osc::map::Terrain terrain(osc::map::Heightmap(kSize, kSize, 1.0f / 128.0f, std::move(heights)),
                              0.0f, false);

    osc::renderer::Renderer r;
    REQUIRE(r.init(128, 128, "static_prop_grid_w6", /*offscreen=*/true));
    r.init_ui_caches(&vfs);
    r.build_scene(&terrain, &store, {"test_prop"}, &vfs, lua.raw());
    r.camera().set_input_enabled(false);
    r.camera().set_target(32.0f, 32.0f);
    r.camera().set_eye_distance(50.0f);

    auto table = std::make_shared<osc::sim::StaticPropTable>();
    table->generation = 7;
    const auto add_prop = [&](osc::u32 moho, osc::f32 x, osc::f32 z) {
        osc::sim::EntityRecord e;
        e.id = osc::sim::EntityId::of(moho, 1);
        e.is_prop = true;
        e.position = {x, 0.0f, z};
        e.blueprint_id = osc::InternedString("test_prop");
        table->entities.push_back(e);
        return e.id;
    };
    const osc::sim::EntityId prop_a = add_prop(1, 30.0f, 32.0f);     // inside initial playable rect
    const osc::sim::EntityId prop_b = add_prop(2, 34.0f, 32.0f);     // hidden until rect expands
    const osc::sim::EntityId prop_far = add_prop(3, 240.0f, 240.0f); // offscreen tile
    (void)prop_far;

    osc::sim::WorldSnapshot snap;
    snap.tick = 10;
    snap.serial = 10;
    snap.static_props = table;
    osc::sim::WorldEvents events;

    // Initial playable rect hides prop_b (x=34 >= 32) while showing prop_a (x=30 < 32).
    r.playable_rect().sync({0, 0, 32, 64});
    r.render(osc::sim::FrameView(&snap, &snap, 1.0f), events, nullptr, lua.raw());
    r.texture_cache().wait_reads();
    r.render(osc::sim::FrameView(&snap, &snap, 1.0f), events, nullptr, lua.raw());

    const auto& ur = r.unit_renderer();
    CHECK(ur.static_prop_grid_rebuilds() == 1);
    CHECK(ur.static_prop_tiles_visited() == 1); // far tile culled out
    REQUIRE(ur.mesh_groups().size() == 1);
    REQUIRE(ur.mesh_groups()[0].instance_count == 1);
    CHECK(ur.mesh_instances()[ur.mesh_groups()[0].instance_offset].shader_time == 10.0f);

    // Tick 20: tombstone prop_a AND expand playable rect to reveal prop_b (same table generation!).
    snap.tick = 20;
    snap.serial = 20;
    snap.static_prop_tombstones.push_back(prop_a);
    r.playable_rect().sync({0, 0, 64, 64});
    r.render(osc::sim::FrameView(&snap, &snap, 1.0f), events, nullptr, lua.raw());
    CHECK(ur.static_prop_grid_rebuilds() == 1); // zero grid rebuild
    REQUIRE(ur.mesh_groups().size() == 1);
    REQUIRE(ur.mesh_groups()[0].instance_count == 1);
    // prop_b stayed kUnborn while hidden at tick 10, so its birth stamps tick 20 when revealed!
    CHECK(ur.mesh_instances()[ur.mesh_groups()[0].instance_offset].shader_time == 20.0f);
    // Steady-state frame reuses cached static prop MeshInstance instead of rebuilding matrices.
    const osc::u64 hits_before = ur.static_prop_instance_cache_hits();
    const osc::u64 misses_before = ur.static_prop_instance_cache_misses();
    r.render(osc::sim::FrameView(&snap, &snap, 1.0f), events, nullptr, lua.raw());
    CHECK(ur.static_prop_instance_cache_hits() > hits_before);
    CHECK(ur.static_prop_instance_cache_misses() == misses_before);
    (void)prop_b;

    // Strategic zoom (!meshes_drawn): evaluates zero static props and zero rebuilds.
    r.camera().set_eye_distance(500.0f);
    r.render(osc::sim::FrameView(&snap, &snap, 1.0f), events, nullptr, lua.raw());
    CHECK(ur.static_props_evaluated() == 0);
    CHECK(ur.static_prop_grid_rebuilds() == 1);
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

TEST_CASE("Wave 7 R7a: tombstoned RuntimeDecals compaction and lazy spatial grid zoom-in sync",
          "[renderer][runtime_decals][wave7]") {
    if (!osc::test::vulkan_device()) SKIP("no Vulkan device");

    auto files = std::make_unique<osc::test::MemoryMount>();
    files->add("/textures/w7_decal.dds", white_dds());
    files->add("/textures/w7_splat.dds", white_dds());
    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::move(files));

    constexpr osc::u32 kSize = 32;
    std::vector<osc::u16> heights((kSize + 1) * (kSize + 1), 0);
    osc::map::Terrain terrain(osc::map::Heightmap(kSize, kSize, 1.0f / 128.0f, std::move(heights)),
                              0.0f, false);

    osc::renderer::Renderer r;
    REQUIRE(r.init(64, 64, "w7_r7a_decals", /*offscreen=*/true));
    r.init_ui_caches(&vfs);
    r.build_scene(&terrain, nullptr, {}, &vfs, nullptr);
    r.set_decals_enabled(true);
    r.set_player_army(0);
    r.camera().set_input_enabled(false);
    r.camera().set_target(16.0f, 16.0f);

    osc::sim::WorldSnapshot snap;
    osc::sim::WorldEvents events;
    const auto render_snap = [&](osc::u32 tick) {
        snap.tick = tick;
        r.render(osc::sim::FrameView(&snap, &snap, 1.0f), events, nullptr, nullptr);
    };
    const auto add_decal = [&](osc::u32 id, bool splat, osc::f32 x, osc::f32 z) {
        auto spec = std::make_shared<osc::sim::DecalSpec>();
        spec->splat = splat;
        spec->type = splat ? "" : "Albedo";
        spec->texture1 = splat ? "/textures/w7_splat.dds" : "/textures/w7_decal.dds";
        spec->position = {x, 0.0f, z};
        spec->size_x = 3.0f;
        spec->size_z = 3.0f;
        spec->lod = 40.0f;
        osc::sim::EffectRecord& rec = snap.effects.emplace_back();
        rec.id = id;
        rec.type = splat ? osc::sim::EffectType::SPLAT : osc::sim::EffectType::DECAL;
        rec.decal = std::move(spec);
        rec.seen_by = 1u;
    };
    const auto remove_decal = [&](osc::u32 id) {
        std::erase_if(snap.effects,
                      [id](const osc::sim::EffectRecord& rec) { return rec.id == id; });
    };

    for (osc::u32 i = 0; i < 8; ++i) {
        add_decal(10 + i, false, 8.0f + static_cast<osc::f32>(i) * 2.0f, 14.0f);
        add_decal(100 + i, true, 8.0f + static_cast<osc::f32>(i) * 2.0f, 18.0f);
    }

    // 1. Strategic zoom bypass: grids stay unsynced (splats remain unplaced) while zoomed out.
    r.camera().set_eye_distance(500.0f);
    render_snap(1);
    CHECK(r.runtime_decals().decal_draws().empty());
    CHECK(r.runtime_decals().splat_count() == 0);
    REQUIRE(r.runtime_decals().decals().splats().size() == 8);
    CHECK_FALSE(r.runtime_decals().decals().splats()[0].placed);

    // 2. Expiring 1 of 8 decals/splats tombstones in place (< 25% threshold, zero compaction).
    const osc::u32 decal_erase_gen_0 = r.runtime_decals().decals().decal_erase_generation();
    const osc::u32 splat_erase_gen_0 = r.runtime_decals().decals().splat_erase_generation();
    remove_decal(12);
    remove_decal(102);
    for (osc::u32 t = 2; t <= 42; ++t) render_snap(t);
    CHECK(r.runtime_decals().decals().decals().size() == 8);
    CHECK(r.runtime_decals().decals().dead_decals() == 1);
    CHECK(r.runtime_decals().decals().decal_erase_generation() == decal_erase_gen_0);
    CHECK(r.runtime_decals().decals().splats().size() == 8);
    CHECK(r.runtime_decals().decals().dead_splats() == 1);
    CHECK(r.runtime_decals().decals().splat_erase_generation() == splat_erase_gen_0);

    // 3. Zooming in syncs both deferred grids on frame 1 and skips expired tombstones.
    r.camera().set_eye_distance(16.0f);
    render_snap(43);
    r.texture_cache().wait_reads();
    render_snap(43);
    CHECK(r.runtime_decals().decal_draws().size() == 7);
    CHECK(r.runtime_decals().splat_count() == 7);
    CHECK(r.runtime_decals().decals().splats()[0].placed);

    // 4. Expiring a second decal (2/8 == 25%) triggers amortized compaction cleanly.
    remove_decal(14);
    for (osc::u32 t = 44; t <= 52; ++t) render_snap(t);
    CHECK(r.runtime_decals().decals().decals().size() == 6);
    CHECK(r.runtime_decals().decals().dead_decals() == 0);
    CHECK(r.runtime_decals().decals().decal_erase_generation() != decal_erase_gen_0);
    CHECK(r.runtime_decals().decal_draws().size() == 6);
}

TEST_CASE("Wave 7 R7c/R7f: MeshCache LODSet epoch cache, pose_version skip, and GpuUploads pool",
          "[renderer][unit_renderer][gpu_uploads][wave7]") {
    if (!osc::test::vulkan_device()) SKIP("no Vulkan device");

    auto files = std::make_unique<osc::test::MemoryMount>();
    files->add("/textures/white.dds", white_dds());
    files->add("/textures/pool_a.dds", white_dds());
    files->add("/textures/pool_b.dds", white_dds());
    files->add("/textures/pool_c.dds", white_dds());
    files->add("/meshes/tri.scm", triangle_scm());
    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::move(files));

    osc::lua::LuaState lua;
    osc::blueprints::BlueprintStore store(lua.raw());
    lua.set_blueprint_store(&store);
    osc::lua::register_blueprint_store_bindings(lua);
    REQUIRE(lua.do_string(R"(
        __blueprints = {}
        local mbp = {
            BlueprintId = '/meshes/w7_mesh',
            Source = '/meshes/w7_mesh',
            LODs = { { MeshName = '/meshes/tri.scm', AlbedoName = '/textures/white.dds',
                       ShaderName = 'Unit', LODCutoff = 500 } },
        }
        RegisterMeshBlueprint(mbp)
        __blueprints['/meshes/w7_mesh'] = mbp
        local ubp = {
            BlueprintId = 'w7_unit',
            Source = '/units/w7_unit/w7_unit_unit.bp',
            Display = { MeshBlueprint = '/meshes/w7_mesh', UniformScale = 1.0 },
        }
        RegisterUnitBlueprint(ubp)
        __blueprints['w7_unit'] = ubp
    )")
                .ok());

    constexpr osc::u32 kSize = 16;
    std::vector<osc::u16> heights((kSize + 1) * (kSize + 1), 0);
    osc::map::Terrain terrain(osc::map::Heightmap(kSize, kSize, 1.0f / 128.0f, std::move(heights)),
                              0.0f, false);

    osc::renderer::Renderer r;
    REQUIRE(r.init(64, 64, "w7_r7cf", /*offscreen=*/true));
    r.init_ui_caches(&vfs);
    r.build_scene(&terrain, &store, {"w7_unit"}, &vfs, lua.raw());
    r.camera().set_input_enabled(false);
    r.camera().set_target(8.0f, 8.0f);
    r.camera().set_eye_distance(20.0f);

    // 1. MeshCache::get_or_load_lod_set returns stable LODSet* and tracks lod_epoch().
    osc::renderer::MeshCache& mc = r.mesh_cache();
    const osc::u64 epoch0 = mc.lod_epoch();
    const osc::renderer::LODSet* s1 =
        mc.get_or_load_lod_set(osc::InternedString("w7_unit"), lua.raw());
    const osc::renderer::LODSet* s2 =
        mc.get_or_load_lod_set(osc::InternedString("w7_unit"), lua.raw());
    REQUIRE(s1 != nullptr);
    CHECK(s1 == s2);
    CHECK(mc.lod_epoch() == epoch0);

    // 2. EntityRecord::pose_version skips bone interpolation when non-zero & equal across ticks.
    osc::sim::WorldSnapshot prev;
    osc::sim::WorldSnapshot cur;
    osc::sim::WorldEvents events;
    prev.tick = 1;
    cur.tick = 2;
    prev.armies.resize(1);
    prev.armies[0].valid = true;
    cur.armies = prev.armies;

    osc::sim::BoneMatrix m_prev{};
    osc::sim::BoneMatrix m_cur{};
    osc::sim::BoneMatrix m_mid{};
    m_prev[0] = m_prev[5] = m_prev[10] = m_prev[15] = 1.0f;
    m_cur[0] = m_cur[5] = m_cur[10] = m_cur[15] = 1.0f;
    m_mid[0] = m_mid[5] = m_mid[10] = m_mid[15] = 1.0f;
    m_prev[12] = 10.0f;
    m_cur[12] = 30.0f;
    m_mid[12] = 20.0f;
    prev.bones.push_back(m_prev);
    cur.bones.push_back(m_cur);

    osc::sim::EntityRecord u_prev;
    u_prev.id = osc::sim::EntityId::of(1, 1);
    u_prev.is_unit = true;
    u_prev.army = 0;
    u_prev.blueprint_id = osc::InternedString("w7_unit");
    u_prev.position = {8.0f, 0.0f, 8.0f};
    u_prev.bone_offset = 0;
    u_prev.bone_count = 1;
    u_prev.pose_version = 77;
    osc::sim::EntityRecord u_cur = u_prev;
    prev.entities.push_back(u_prev);
    cur.entities.push_back(u_cur);
    cur.previous.push_back(0);

    // Same non-zero pose_version -> skips prev blend and writes cur matrix (tx = 30.0f) directly.
    r.render(osc::sim::FrameView(&prev, &cur, 0.5f), events, nullptr, lua.raw());
    REQUIRE(r.unit_renderer().mesh_groups().size() == 1);
    {
        std::ostringstream dump;
        r.unit_renderer().dump(dump);
        const std::string want_cur = fmt::format("bones 1 {:016x}", bone_pose_digest({m_cur}));
        INFO(dump.str());
        CHECK(dump.str().find(want_cur) != std::string::npos);
    }

    // Different pose_version -> blends prev (10.0f) and cur (30.0f) at alpha=0.5 -> 20.0f.
    cur.entities[0].pose_version = 78;
    r.render(osc::sim::FrameView(&prev, &cur, 0.5f), events, nullptr, lua.raw());
    {
        std::ostringstream dump;
        r.unit_renderer().dump(dump);
        const std::string want_mid = fmt::format("bones 1 {:016x}", bone_pose_digest({m_mid}));
        INFO(dump.str());
        CHECK(dump.str().find(want_mid) != std::string::npos);
    }

    // 3. GpuUploads pools {VkCommandBuffer, VkFence} batches across sequential frame uploads.
    const osc::u64 alloc_before = r.gpu_uploads().allocated_batches_total();
    const osc::u64 reused_before = r.gpu_uploads().reused_batches_total();
    for (const char* path :
         {"/textures/pool_a.dds", "/textures/pool_b.dds", "/textures/pool_c.dds"}) {
        REQUIRE(r.texture_cache().get_blocking(path) != nullptr);
        r.render(osc::sim::FrameView(&cur, &cur, 1.0f), events, nullptr, lua.raw());
    }
    CHECK(r.gpu_uploads().reused_batches_total() >= reused_before + 2);
    CHECK(r.gpu_uploads().allocated_batches_total() <= alloc_before + 1);
}

TEST_CASE("Wave C: FontCache grows descriptor pools past 64 font sizes", "[renderer][font]") {
    if (!osc::test::vulkan_device()) SKIP("no Vulkan device");

    std::filesystem::path ttf;
    for (const char* dir :
         {"/usr/share/fonts", "/usr/local/share/fonts", "/System/Library/Fonts/Supplemental"}) {
        std::error_code ec;
        for (auto it = std::filesystem::recursive_directory_iterator(dir, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            const auto ext = it->path().extension().string();
            if (ext == ".ttf" || ext == ".TTF") {
                ttf = it->path();
                break;
            }
        }
        if (!ttf.empty()) break;
    }
    if (ttf.empty()) SKIP("no TrueType font installed");

    std::ifstream in(ttf, std::ios::binary);
    REQUIRE(in.good());
    std::vector<char> ttf_bytes((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
    REQUIRE(!ttf_bytes.empty());

    auto files = std::make_unique<osc::test::MemoryMount>();
    files->add("/fonts/arial.ttf", std::move(ttf_bytes));
    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::move(files));

    osc::renderer::Renderer r;
    REQUIRE(r.init(64, 64, "wave_c_font_pools", /*offscreen=*/true));
    r.init_ui_caches(&vfs);

    // Previously a single 64-set pool silently failed after the 64th font size.
    for (osc::i32 pt = 8; pt < 80; ++pt) {
        CAPTURE(pt);
        const osc::renderer::FontAtlas* atlas = r.font_cache().get("Arial", pt);
        REQUIRE(atlas != nullptr);
        CHECK(atlas->descriptor_set != VK_NULL_HANDLE);
    }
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

TEST_CASE("Wave E: TextureCache uses a bounded worker pool and respects per-frame upload budget",
          "[renderer][textures]") {
    if (!osc::test::vulkan_device()) SKIP("no Vulkan device");

    auto files = std::make_unique<osc::test::MemoryMount>();
    for (int i = 0; i < 20; ++i) {
        files->add(fmt::format("/textures/wave_e_{}.dds", i), white_dds());
    }
    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::move(files));

    osc::renderer::Renderer r;
    REQUIRE(r.init(64, 64, "wave_e_tex_pool", /*offscreen=*/true));
    r.init_ui_caches(&vfs);

    auto& tc = r.texture_cache();
    for (int i = 0; i < 20; ++i) {
        CHECK(tc.get(fmt::format("/textures/wave_e_{}.dds", i)) == nullptr);
    }
    CHECK(tc.worker_count() == osc::renderer::TextureCache::kAsyncWorkerCount);
    tc.wait_reads();
    CHECK(tc.loading() == 20);

    // Budgeted flush uploads at most 4 textures per call.
    tc.flush_uploads(4);
    CHECK(tc.loading() == 16);

    // Unlimited flush drains the rest cleanly.
    tc.flush_uploads();
    CHECK(tc.loading() == 0);
    for (int i = 0; i < 20; ++i) {
        CHECK(tc.get(fmt::format("/textures/wave_e_{}.dds", i)) != nullptr);
    }
}

TEST_CASE("Blueprints loaded again give the mesh cache their scales", "[renderer][mesh_cache]") {
    const auto load = [](osc::lua::LuaState& lua, osc::blueprints::BlueprintStore& store,
                         const std::string& scale) {
        const auto result = lua.do_string("return { BlueprintId = 'uel0106',"
                                          " Display = { UniformScale = " +
                                          scale + " } }");
        REQUIRE(result.ok());
        store.register_blueprint(lua.raw(), osc::blueprints::BlueprintType::Unit,
                                 lua_gettop(lua.raw()));
        lua_pop(lua.raw(), 1);
        store.expose_to_lua(lua.raw());
    };
    const osc::InternedString id("uel0106");

    osc::lua::LuaState first;
    osc::lua::LuaState second;
    osc::blueprints::BlueprintStore store(first.raw());
    osc::renderer::GpuUploads uploads;
    osc::renderer::MeshCache cache;

    load(first, store, "0.5");
    cache.init(VK_NULL_HANDLE, VK_NULL_HANDLE, uploads, nullptr, &store);
    CHECK(cache.blueprint_scale(id, first.raw()) == 0.5f);
    const osc::u64 epoch = cache.lod_epoch();
    cache.init(VK_NULL_HANDLE, VK_NULL_HANDLE, uploads, nullptr, &store);
    CHECK(cache.lod_epoch() == epoch);

    store.rebind(second.raw());
    load(second, store, "0.25");
    cache.init(VK_NULL_HANDLE, VK_NULL_HANDLE, uploads, nullptr, &store);
    CHECK(cache.lod_epoch() != epoch);
    CHECK(cache.blueprint_scale(id, second.raw()) == 0.25f);
}

TEST_CASE("A scene over blueprints loaded again forgets the last game's meshes",
          "[renderer][mesh_cache]") {
    if (!osc::test::vulkan_device()) {
        SKIP("no Vulkan device");
    }

    auto files = std::make_unique<osc::test::MemoryMount>();
    files->add("/textures/white.dds", white_dds());
    files->add("/meshes/tri.scm", triangle_scm());
    osc::test::MemoryMount* mounted = files.get();
    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::move(files));

    const auto load = [](osc::lua::LuaState& lua, osc::blueprints::BlueprintStore& store,
                         const std::string& shader, const std::string& gone_mesh) {
        lua.set_blueprint_store(&store);
        osc::lua::register_blueprint_store_bindings(lua);
        const std::string code = fmt::format(R"(
            __blueprints = {{}}
            local function mesh(id, file, shader)
                local bp = {{ BlueprintId = id, Source = id,
                             LODs = {{ {{ MeshName = file, ShaderName = shader,
                                        AlbedoName = '/textures/white.dds' }} }} }}
                RegisterMeshBlueprint(bp)
                __blueprints[id] = bp
            end
            mesh('/meshes/a_mesh', '/meshes/tri.scm', '{}')
            mesh('/meshes/b_mesh', '{}', 'Unit')
            for _, id in {{ 'a', 'b' }} do
                local bp = {{ BlueprintId = id, Source = '/units/' .. id,
                             Display = {{ MeshBlueprint = '/meshes/' .. id .. '_mesh' }} }}
                RegisterUnitBlueprint(bp)
                __blueprints[id] = bp
            end
        )",
                                             shader, gone_mesh);
        const auto result = lua.do_string(code);
        INFO((result.ok() ? std::string() : result.error().message));
        REQUIRE(result.ok());
    };

    osc::renderer::Renderer r;
    REQUIRE(r.init(64, 64, "mesh_cache_games", /*offscreen=*/true));
    r.init_ui_caches(&vfs);
    osc::renderer::MeshCache& meshes = r.mesh_cache();

    osc::lua::LuaState first;
    osc::lua::LuaState second;
    osc::blueprints::BlueprintStore store(first.raw());
    load(first, store, "Unit", "/meshes/gone.scm");
    constexpr osc::u32 kSize = 16;
    std::vector<osc::u16> heights((kSize + 1) * (kSize + 1), 0);
    osc::map::Terrain terrain(osc::map::Heightmap(kSize, kSize, 1.0f / 128.0f, std::move(heights)),
                              0.0f, false);
    r.build_scene(&terrain, &store, {}, &vfs, first.raw());

    const osc::renderer::LODSet* a =
        meshes.get_or_load_lod_set(osc::InternedString("a"), first.raw());
    REQUIRE(a != nullptr);
    const auto first_technique = a->lods.front().mesh.technique;
    CHECK(meshes.get_or_load_lod_set(osc::InternedString("b"), first.raw()) == nullptr);
    CHECK(meshes.get_file("/meshes/late.scm", "", "Unit") == nullptr);
    const osc::u64 epoch = meshes.lod_epoch();

    r.clear_scene();
    r.build_scene(&terrain, &store, {}, &vfs, first.raw());
    CHECK(meshes.lod_epoch() == epoch);
    CHECK(meshes.get_or_load_lod_set(osc::InternedString("a"), first.raw()) == a);

    r.clear_scene();
    store.rebind(second.raw());
    load(second, store, "Seraphim", "/meshes/tri.scm");
    mounted->add("/meshes/late.scm", triangle_scm());
    r.build_scene(&terrain, &store, {}, &vfs, second.raw());
    CHECK(meshes.lod_epoch() != epoch);

    const osc::renderer::LODSet* again =
        meshes.get_or_load_lod_set(osc::InternedString("a"), second.raw());
    REQUIRE(again != nullptr);
    CHECK(again->lods.front().mesh.technique != first_technique);
    CHECK(meshes.get_or_load_lod_set(osc::InternedString("b"), second.raw()) != nullptr);
    CHECK(meshes.get_file("/meshes/late.scm", "", "Unit") != nullptr);
    r.clear_scene();
}

TEST_CASE("A replaced UI's split views aren't drawn", "[renderer][ui]") {
    if (!osc::test::vulkan_device()) {
        SKIP("no Vulkan device");
    }

    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::make_unique<osc::test::MemoryMount>());
    osc::renderer::Renderer r;
    REQUIRE(r.init(800, 600, "replaced_views", /*offscreen=*/true));
    r.init_ui_caches(&vfs);

    const auto make_ui = [&](osc::lua::LuaState& lua, osc::sim::SimState& sim,
                             osc::ui::UIControlRegistry& registry, const char* views) {
        osc::lua::register_moho_bindings(lua, sim);
        osc::lua::register_ui_bindings(lua, registry);
        osc::lua::register_user_bindings(lua);
        lua_State* L = lua.raw();
        lua_pushstring(L, "__osc_renderer");
        lua_pushlightuserdata(L, &r);
        lua_rawset(L, LUA_REGISTRYINDEX);
        const std::string code = std::string(R"(
            drawn = 0
            local function view(camera, left, width)
                local v = {}
                setmetatable(v, { __index = moho.UIWorldView })
                moho.UIWorldView.__init(v, GetFrame(0), camera)
                rawset(v, 'Left', left) rawset(v, 'Top', 0)
                rawset(v, 'Right', left + width) rawset(v, 'Bottom', 600)
                rawset(v, 'Width', width) rawset(v, 'Height', 600)
                rawset(v, 'Depth', 1)
                v:SetCustomRender(true)
                v.OnRenderWorld = function() drawn = drawn + 1 end
            end
        )") + views;
        const auto result = lua.do_string(code);
        INFO((result.ok() ? std::string() : result.error().message));
        REQUIRE(result.ok());
    };

    osc::sim::WorldEvents events;
    const osc::sim::FrameView view;
    {
        osc::lua::LuaState lua;
        osc::sim::SimState sim(lua.raw(), nullptr);
        osc::ui::UIControlRegistry registry;
        make_ui(lua, sim, registry, "view('WorldCamera', 0, 400) view('WorldCamera2', 400, 400)");
        r.prepare_live_and_ui(view, events, nullptr, lua.raw(), &registry);
        r.prepare_live_and_ui(view, events, nullptr, lua.raw(), &registry);
        REQUIRE(r.drawn_views().size() == 2);
        r.forget_ui_controls();
    }

    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry registry;
    make_ui(lua, sim, registry, "view('WorldCamera', 0, 800)");
    CHECK(r.drawn_views().size() == 1);
    r.prepare_live_and_ui(view, events, nullptr, lua.raw(), &registry);
    CHECK(r.drawn_views().size() == 1);
    CHECK(r.camera().viewport_width() == 800.0f);
    const auto drawn = lua.do_string("assert(drawn == 1, 'drawn ' .. drawn)");
    INFO((drawn.ok() ? std::string() : drawn.error().message));
    CHECK(drawn.ok());
}
