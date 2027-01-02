#include <catch2/catch_test_macros.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/blueprint_bindings.hpp"
#include "lua/lua_state.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "renderer/gpu_uploads.hpp"
#include "renderer/playable_rect.hpp"
#include "renderer/renderer.hpp"
#include "renderer/unit_renderer.hpp"
#include "sim/world_snapshot.hpp"
#include "support/memory_mount.hpp"
#include "support/tiny_assets.hpp"
#include "support/vulkan_device.hpp"
#include "vfs/virtual_file_system.hpp"

#include <fmt/format.h>

extern "C" {
#include <lua.h>
}

#include <memory>
#include <sstream>
#include <string>
#include <vector>

using osc::test::tiny_assets::triangle_scm;
using osc::test::tiny_assets::white_dds;

namespace {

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
