#include <catch2/catch_test_macros.hpp>

#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "renderer/camera.hpp"
#include "renderer/renderer.hpp"
#include "renderer/runtime_decal_renderer.hpp"
#include "renderer/texture_cache.hpp"
#include "renderer/vk_cmd.hpp"
#include "sim/decal.hpp"
#include "sim/world_snapshot.hpp"
#include "support/memory_mount.hpp"
#include "support/vulkan_device.hpp"
#include "vfs/virtual_file_system.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <memory>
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
