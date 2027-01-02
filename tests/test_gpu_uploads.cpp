#include <catch2/catch_test_macros.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/blueprint_bindings.hpp"
#include "lua/lua_state.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "renderer/gpu_uploads.hpp"
#include "renderer/renderer.hpp"
#include "renderer/texture_cache.hpp"
#include "renderer/unit_renderer.hpp"
#include "renderer/vk_cmd.hpp"
#include "support/memory_mount.hpp"
#include "support/tiny_assets.hpp"
#include "support/vulkan_device.hpp"
#include "vfs/virtual_file_system.hpp"

#include <fmt/format.h>

extern "C" {
#include <lua.h>
}

#include <array>
#include <memory>
#include <string>
#include <vector>

using osc::test::tiny_assets::triangle_scm;
using osc::test::tiny_assets::white_dds;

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
