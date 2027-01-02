#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "renderer/decal_math.hpp"
#include "renderer/renderer.hpp"
#include "renderer/runtime_decal_renderer.hpp"
#include "renderer/runtime_decals.hpp"
#include "renderer/vk_cmd.hpp"
#include "sim/decal.hpp"
#include "sim/world_snapshot.hpp"
#include "support/memory_mount.hpp"
#include "support/tiny_assets.hpp"
#include "support/vulkan_device.hpp"
#include "vfs/virtual_file_system.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <vector>

using namespace osc;
using Catch::Approx;
using osc::test::tiny_assets::white_dds;
using renderer::RuntimeDecals;

namespace {

/// A world whose snapshot the tests edit between ticks.
struct World {
    sim::WorldSnapshot snap;
    RuntimeDecals decals;

    sim::EffectRecord& add(u32 id, bool splat, u32 seen_by, u32 remove_tick = 0,
                           const std::string& type = "Albedo") {
        auto spec = std::make_shared<sim::DecalSpec>();
        spec->splat = splat;
        spec->type = splat ? "" : type;
        spec->texture1 = "scorch_001";
        spec->texture2 = splat ? "" : "/textures/spec.dds";
        spec->position = {10, 0, 10};
        spec->size_x = 3;
        spec->size_z = 4;
        spec->remove_tick = remove_tick;
        sim::EffectRecord& r = snap.effects.emplace_back();
        r.id = id;
        r.type = splat ? sim::EffectType::SPLAT : sim::EffectType::DECAL;
        r.decal = std::move(spec);
        r.seen_by = seen_by;
        return r;
    }
    void remove(u32 id) {
        std::erase_if(snap.effects, [id](const sim::EffectRecord& r) { return r.id == id; });
    }
    void tick(u32 t, i32 focus = 0) {
        snap.tick = t;
        decals.update(snap, focus);
    }
};

} // namespace

TEST_CASE("Runtime decal textures resolve as Moho resolves them", "[runtime_decals]") {
    CHECK(renderer::resolve_decal_texture("scorch_001", false) ==
          "/env/common/decals/scorch_001.dds");
    CHECK(renderer::resolve_decal_texture("scorch_001", true) ==
          "/env/common/splats/scorch_001.dds");
    CHECK(renderer::resolve_decal_texture("/mods/x/a.dds", true) == "/mods/x/a.dds");
    CHECK(renderer::resolve_decal_texture("\\env\\a.dds", false) == "\\env\\a.dds");
    CHECK(renderer::resolve_decal_texture("", false).empty());
}

TEST_CASE("Runtime decal types by name", "[runtime_decals]") {
    CHECK(renderer::decal_type_named("Albedo") == map::DecalType::Albedo);
    CHECK(renderer::decal_type_named("Alpha Normals") == map::DecalType::AlphaNormals);
    CHECK(renderer::decal_type_named("Glow Mask") == map::DecalType::GlowMask);
    CHECK(renderer::decal_type_named("AlbedoXP") == map::DecalType::AlbedoXP);
    CHECK_FALSE(renderer::decal_type_named("Undefined"));
    CHECK_FALSE(renderer::decal_type_named("albedo"));
}

TEST_CASE("The focus army's decals are added, an observer's all", "[runtime_decals]") {
    World w;
    w.add(1, false, 0b01);
    w.add(2, true, 0b10);
    w.add(3, false, 0b10, 0, "Nonsense"); // dropped
    w.tick(5, 0);
    REQUIRE(w.decals.decals().size() == 1);
    CHECK(w.decals.decals()[0].id == 1);
    CHECK(w.decals.splats().empty());

    World o;
    o.add(1, false, 0b01);
    o.add(2, true, 0b10);
    o.add(3, false, 0b10, 0, "Nonsense");
    o.tick(5, -1);
    CHECK(o.decals.decals().size() == 1);
    REQUIRE(o.decals.splats().size() == 1);
    const RuntimeDecals::Decal& s = o.decals.splats()[0];
    CHECK(s.info.type == map::DecalType::Albedo);
    CHECK(s.info.texture_path == "/env/common/splats/scorch_001.dds");
    CHECK(s.info.texture2_path.empty());
    const RuntimeDecals::Decal& d = o.decals.decals()[0];
    CHECK(d.info.texture_path == "/env/common/decals/scorch_001.dds");
    CHECK(d.info.texture2_path == "/textures/spec.dds");
    CHECK(d.alpha == 1.0f);
}

TEST_CASE("A runtime decal's cutoff: its own, or its diagonal", "[runtime_decals]") {
    World w;
    w.add(1, false, 1).decal = [] {
        auto spec = std::make_shared<sim::DecalSpec>();
        spec->type = "Albedo";
        spec->size_x = 3;
        spec->size_z = 4;
        spec->lod = 150;
        return spec;
    }();
    w.add(2, false, 1);
    w.tick(1);
    REQUIRE(w.decals.decals().size() == 2);
    CHECK(w.decals.decals()[0].info.cut_off_lod == 150.0f);
    CHECK(w.decals.decals()[1].info.cut_off_lod == Approx(5.0f));
    CHECK(w.decals.decals()[1].info.near_cut_off_lod == 0.0f);
}

TEST_CASE("A removed decal fades 0.2 a beat, a splat 0.03", "[runtime_decals]") {
    World w;
    w.add(1, false, 1);
    w.add(2, true, 1);
    w.tick(10);
    const u32 gen = w.decals.generation();
    w.remove(1);
    w.remove(2);
    w.tick(11);
    REQUIRE(w.decals.decals().size() == 1);
    CHECK(w.decals.decals()[0].alpha == Approx(0.8f));
    CHECK(w.decals.splats()[0].alpha == Approx(0.97f));
    w.tick(12);
    CHECK(w.decals.decals()[0].alpha == Approx(0.6f));
    // float32 as Moho's: five steps leave a crumb, the sixth clears it.
    w.tick(15);
    REQUIRE(w.decals.decals().size() == 1);
    CHECK(w.decals.decals()[0].alpha < 1e-6f);
    CHECK(w.decals.generation() == gen);
    w.tick(16);
    CHECK(w.decals.decals().empty());
    CHECK(w.decals.generation() != gen);
    CHECK(w.decals.splats()[0].alpha == Approx(1.0f - 6 * 0.03f));
    // 33 beats leave a hundredth (one catch-up over the ticks since); the
    // next clears it.
    w.tick(43);
    REQUIRE(w.decals.splats().size() == 1);
    CHECK(w.decals.splats()[0].alpha < 0.03f);
    w.tick(46);
    CHECK(w.decals.splats().empty());
}

TEST_CASE("A decal fades after its removal tick without being removed", "[runtime_decals]") {
    World w;
    w.add(1, false, 1, 20);
    w.tick(18);
    w.tick(20);
    CHECK(w.decals.decals()[0].alpha == 1.0f);
    w.tick(21);
    CHECK(w.decals.decals()[0].alpha == Approx(0.8f));
}

TEST_CASE("A decal the focus stops seeing is removed; a new game clears", "[runtime_decals]") {
    World w;
    w.add(1, false, 0b11);
    w.tick(3, 0);
    w.tick(4, 1); // the same decal, seen by the new focus
    CHECK(w.decals.decals()[0].alpha == 1.0f);
    w.snap.effects[0].seen_by = 0b01;
    w.tick(5, 1);
    CHECK(w.decals.decals()[0].alpha == Approx(0.8f));
    CHECK_FALSE(w.decals.decals()[0].live);
    w.tick(2, 1); // an earlier tick: a new game
    CHECK(w.decals.decals().empty());
}

TEST_CASE("Decal types: each one's technique", "[runtime_decals]") {
    // CWldTerrainDecal's types: Normals and Alpha Normals draw into the
    // normal pass (TDecalsNormals, TDecalsNormalsAlpha; M212e); Glow Mask,
    // Albedo, AlbedoXP and Glow over the colour (TDecalGlowMask, TDecals,
    // TDecalsXP, TDecalsGlow; M212b, M212d); Water Albedo on the water
    // (TDecalsWaterAlbedo; M212g); Water Mask and Water Normals, which Moho
    // never draws, neither.
    using renderer::decal_technique;
    using renderer::DecalTechnique;
    for (u32 raw = 0; raw <= 9; ++raw) {
        const auto t = static_cast<map::DecalType>(raw);
        CHECK(decal_technique(t).has_value() == (raw == 1 || raw == 2 || raw == 4 || raw >= 6));
    }
    CHECK(decal_technique(map::DecalType::WaterAlbedo) == DecalTechnique::WaterAlbedo);
    CHECK(decal_technique(map::DecalType::Normals) == DecalTechnique::Normals);
    CHECK(decal_technique(map::DecalType::AlphaNormals) == DecalTechnique::Normals);
    CHECK(decal_technique(map::DecalType::GlowMask) == DecalTechnique::GlowMask);
    CHECK(decal_technique(map::DecalType::Albedo) == DecalTechnique::Albedo);
    CHECK(decal_technique(map::DecalType::AlbedoXP) == DecalTechnique::AlbedoXP);
    CHECK(decal_technique(map::DecalType::Glow) == DecalTechnique::Glow);
}

TEST_CASE("A decal's numbered texture is a sequence of frames, as CAnimTexture's",
          "[runtime_decals]") {
    using renderer::decal_frame_at;
    using renderer::decal_frame_names;
    using renderer::next_decal_frame_name;
    // The digit run just before the extension counts up, carries kept
    std::string name = "/env/foam_01.dds";
    CHECK(next_decal_frame_name(name));
    CHECK(name == "/env/foam_02.dds");
    name = "/env/foam_09.dds";
    CHECK(next_decal_frame_name(name));
    CHECK(name == "/env/foam_10.dds");
    name = "/env/foam_99.dds";
    CHECK(next_decal_frame_name(name));
    CHECK(name == "/env/foam_00.dds");
    name = "flare";
    CHECK_FALSE(next_decal_frame_name(name));
    name = "flare7";
    CHECK(next_decal_frame_name(name));
    CHECK(name == "flare8");
    // Digits anywhere else make one frame
    name = "/env/eg_boulder006_albedo.dds";
    CHECK_FALSE(next_decal_frame_name(name));
    name = "/env/x5/foam.dds";
    CHECK_FALSE(next_decal_frame_name(name));

    // The frames: while the next exists
    const std::set<std::string> files = {"/d/foam_01.dds", "/d/foam_02.dds", "/d/foam_03.dds",
                                         "/d/foam_05.dds"};
    const auto exists = [&](const std::string& f) { return files.count(f) > 0; };
    CHECK(decal_frame_names("/d/foam_01.dds", exists) ==
          std::vector<std::string>{"/d/foam_01.dds", "/d/foam_02.dds", "/d/foam_03.dds"});
    CHECK(decal_frame_names("/d/foam_03.dds", exists).size() == 1);
    CHECK(decal_frame_names("/d/rock.dds", exists).size() == 1);
    // A run that wraps round to the first stops there
    const auto always = [](const std::string&) { return true; };
    CHECK(decal_frame_names("/d/f_7.dds", always).size() == 10);

    // Half a frame a tick, every decal in step, wrapped
    CHECK(decal_frame_at(0.0f, 3) == 0);
    CHECK(decal_frame_at(1.9f, 3) == 0);
    CHECK(decal_frame_at(2.0f, 3) == 1);
    CHECK(decal_frame_at(4.5f, 3) == 2);
    CHECK(decal_frame_at(6.0f, 3) == 0);
    CHECK(decal_frame_at(1234.0f, 1) == 0);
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
