// --fog-edge-test: on Debris (81 km), a still extractor's fog edge is the same
// with an allied unit far across the map as without it, and holds from tick
// to tick while that unit moves, as in Moho, whose RenderFogOfWar casts each
// vision circle as its own volume (faf-re render/VisionRenderer.cpp).

#include "integration_tests.hpp"
#include "intel_probe.hpp"
#include "render_probe.hpp"

#include "map/terrain.hpp"
#include "renderer/renderer.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

#include <fmt/format.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <string>
#include <vector>

namespace osc::test {

void test_fog_edge(TestContext& ctx) {
    spdlog::info("=== Fog edge test: a still extractor's fog edge on a large map ===");
    Tally t;
    const map::Terrain* terrain = ctx.sim.terrain();
    if (!terrain) {
        t.check(false, "a map");
        return;
    }
    const auto dry_round = [&](f32 px, f32 pz, int radius) {
        for (int dz = -radius; dz <= radius; dz += 4) {
            for (int dx = -radius; dx <= radius; dx += 4) {
                const f32 gx = px + static_cast<f32>(dx);
                const f32 gz = pz + static_cast<f32>(dz);
                if (dx * dx + dz * dz <= radius * radius && terrain->has_water() &&
                    terrain->get_terrain_height(gx, gz) <= terrain->water_elevation() + 0.5f) {
                    return false;
                }
            }
        }
        return true;
    };
    std::vector<Spot> units;
    ctx.sim.entity_registry().for_each([&](const sim::Entity& ent) {
        if (ent.is_unit() && !ent.destroyed()) {
            units.push_back({ent.position().x, ent.position().z});
        }
    });
    const i32 w = static_cast<i32>(terrain->map_width());
    const i32 h = static_cast<i32>(terrain->map_height());
    std::optional<Spot> spot;
    f32 spot_d2 = -1.0f;
    for (i32 gz = 64; gz < h - 64; gz += 32) {
        for (i32 gx = 64; gx < w - 64; gx += 32) {
            const f32 fx = static_cast<f32>(gx);
            const f32 fz = static_cast<f32>(gz);
            if (!dry_round(fx, fz, 24)) {
                continue;
            }
            f32 near2 = 1e12f;
            for (const Spot& o : units) {
                near2 = std::min(near2, (o.x - fx) * (o.x - fx) + (o.z - fz) * (o.z - fz));
            }
            if (near2 > spot_d2) {
                spot_d2 = near2;
                spot = Spot{fx, fz};
            }
        }
    }
    if (!spot) {
        t.check(false, "dry ground for the extractor");
        return;
    }
    const f32 x = spot->x;
    const f32 z = spot->z;
    const sim::EntityId mex = spawn_unit(ctx, "__osc_fe_mex", "ueb1103", "ARMY_1", {x, z});
    run_lua(ctx, "for _, u in ArmyBrains[1]:GetListOfUnits(categories.ALLUNITS, false) do\n"
                 "  if u ~= __osc_fe_mex then u:Destroy() end\n"
                 "end\n");
    ctx.sim.tick();
    ctx.sim.tick();
    const auto* e = ctx.sim.entity_registry().find(mex);
    const auto* u = e && e->is_unit() ? static_cast<const sim::Unit*>(e) : nullptr;
    f32 vision = 0.0f;
    if (u) {
        const auto it = u->intel_states().find("Vision");
        if (it != u->intel_states().end()) {
            vision = std::floor(it->second.radius);
        }
    }
    if (vision <= 4.0f) {
        t.check(false, fmt::format("the extractor has its vision ({})", vision));
        return;
    }
    std::optional<Spot> far;
    f32 far_d2 = 0.0f;
    for (i32 gz = 64; gz < h - 64; gz += 32) {
        for (i32 gx = 64; gx < w - 64; gx += 32) {
            const f32 fx = static_cast<f32>(gx);
            const f32 fz = static_cast<f32>(gz);
            const f32 d2 = (fx - x) * (fx - x) + (fz - z) * (fz - z);
            if (d2 > far_d2 && dry_round(fx, fz, 8)) {
                far_d2 = d2;
                far = Spot{fx, fz};
            }
        }
    }
    if (!far || far_d2 < 1000.0f * 1000.0f) {
        t.check(false, "dry ground 1000 or more from the extractor");
        return;
    }

    OffscreenShots shots(ctx);
    if (!shots.ok()) {
        t.check(false, "renderer init (no Vulkan?)");
        return;
    }
    renderer::Renderer& r = shots.renderer();
    const u32 errors_before = renderer::Renderer::validation_error_count();
    r.set_player_army(0);
    (void)shots.shoot(*terrain, x, z, 50.0f);
    r.set_fog_enabled(true);
    const auto ring = [&]() {
        shots.recapture();
        renderer::Renderer::SceneImage img;
        r.request_scene_capture(
            [&](renderer::Renderer::SceneImage captured) { img = std::move(captured); });
        shots.redraw();
        std::vector<f32> out;
        for (int k = 0; k < 180; ++k) {
            const f32 a = static_cast<f32>(k) * 0.034906585f;
            for (int j = -12; j <= 12; ++j) {
                const f32 d = 0.25f * static_cast<f32>(j);
                const f32 wx = x + (vision + d) * std::cos(a);
                const f32 wz = z + (vision + d) * std::sin(a);
                const auto s = screen_of(r, {wx, terrain->get_terrain_height(wx, wz), wz});
                if (!s || (*s)[0] < 0.0f || (*s)[1] < 0.0f ||
                    (*s)[0] >= static_cast<f32>(img.width) ||
                    (*s)[1] >= static_cast<f32>(img.height)) {
                    out.push_back(-1.0f);
                    continue;
                }
                const size_t i =
                    (static_cast<size_t>((*s)[1]) * img.width + static_cast<size_t>((*s)[0])) * 4;
                out.push_back(img.rgba[i] + img.rgba[i + 1] + img.rgba[i + 2]);
            }
        }
        return out;
    };
    const auto change = [](const std::vector<f32>& a, const std::vector<f32>& b) {
        f32 most = a.size() == b.size() && !a.empty() ? 0.0f : 1.0f;
        for (size_t i = 0; i < a.size() && i < b.size(); ++i) {
            most = std::max(most, std::abs(a[i] - b[i]));
        }
        return most;
    };

    const std::vector<f32> alone = ring();
    const sim::EntityId scout =
        spawn_unit(ctx, "__osc_fe_far", "uel0101", "ARMY_1", {far->x, far->z});
    ctx.sim.tick();
    t.check(static_cast<bool>(scout), "the far unit is made");
    std::vector<f32> prev = ring();
    t.check(change(alone, prev) < 1e-4f,
            fmt::format("the extractor's fog edge is the same with an allied unit {:.0f} away "
                        "(most change {:.5f})",
                        std::sqrt(far_d2), change(alone, prev)));

    const f32 len = std::sqrt(far_d2);
    f32 most = 0.0f;
    for (int i = 1; i <= 8; ++i) {
        const f32 fx = far->x + (far->x - x) / len * 0.37f * static_cast<f32>(i);
        const f32 fz = far->z + (far->z - z) / len * 0.37f * static_cast<f32>(i);
        run_lua(ctx, fmt::format("Warp(__osc_fe_far, Vector({}, {}, {}))\n", fx,
                                 terrain->get_terrain_height(fx, fz), fz));
        const std::vector<f32> now = ring();
        most = std::max(most, change(prev, now));
        prev = now;
    }
    t.check(most < 1e-4f,
            fmt::format("and it holds from tick to tick while that unit moves (most change {:.5f})",
                        most));

    r.set_fog_enabled(false);
    t.check(renderer::Renderer::validation_error_count() == errors_before,
            "no Vulkan validation errors drawing it");
    spdlog::info("Fog edge test: {} passed, {} failed", t.pass, t.fail);
}

} // namespace osc::test
