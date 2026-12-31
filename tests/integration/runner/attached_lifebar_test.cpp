// --attached-lifebar-test: the health bar of a unit attached to anything, as Moho's
// RenderStrategicIcons gates it on mIsBusy and the show_attached_unit_lifebars option.

#include "integration_tests.hpp"
#include "intel_probe.hpp"
#include "render_probe.hpp"
#include "tick_until.hpp"

#include "map/terrain.hpp"
#include "renderer/renderer.hpp"
#include "sim/entity.hpp"
#include "sim/sim_state.hpp"

#include <spdlog/spdlog.h>

#include <cmath>
#include <optional>

namespace osc::test {

void test_attached_lifebars(TestContext& ctx) {
    spdlog::info("=== ATTACHED LIFEBAR TEST: an attached unit's health bar ===");
    Tally t;

    const auto spot = quiet_spot(ctx.sim);
    if (!spot) {
        t.check(false, "dry ground 60 from every unit");
        return;
    }
    const f32 sx = spot->x;
    const f32 sz = spot->z;
    const sim::EntityId free_id =
        spawn_unit(ctx, "__osc_alb_free", "uel0105", "ARMY_1", {sx - 15, sz});
    (void)spawn_unit(ctx, "__osc_alb_host", "ueb1101", "ARMY_1", {sx + 15, sz});
    const sim::EntityId held_id =
        spawn_unit(ctx, "__osc_alb_held", "uel0105", "ARMY_1", {sx + 15, sz + 8});
    (void)spawn_unit(ctx, "__osc_alb_factory", "ueb0101", "ARMY_1", {sx, sz + 36});
    run_lua(ctx, "for _, u in {__osc_alb_free, __osc_alb_held} do\n"
                 "  u:SetHealth(u, u:GetMaxHealth() * 0.1)\n"
                 "end\n"
                 "__osc_alb_held:AttachBoneTo(-2, __osc_alb_host, 0)\n"
                 "ArmyBrains[1]:GiveResource('MASS', 10000)\n"
                 "ArmyBrains[1]:GiveResource('ENERGY', 100000)\n"
                 "IssueBuildFactory({__osc_alb_factory}, 'uel0201', 1)\n");
    tick_until(ctx, "the factory starts the tank", 40, "__osc_alb_factory:GetFocusUnit() ~= nil");
    tick_for(ctx, 2);
    sim::EntityId tank_id{};
    ctx.sim.entity_registry().for_each([&](const sim::Entity& e) {
        if (e.is_unit() && !e.destroyed() && e.blueprint_id() == "uel0201") {
            tank_id = e.entity_id();
        }
    });
    const auto* tank = ctx.sim.entity_registry().find(tank_id);
    if (!tank || !tank->parent_entity_id()) {
        t.check(false, "the factory's tank, being built, is attached to it");
        return;
    }

    OffscreenShots shots(ctx);
    if (!shots.ok()) {
        t.check(false, "renderer init (no Vulkan?)");
        return;
    }
    renderer::Renderer& r = shots.renderer();
    r.set_player_army(0);
    r.camera().set_free(false);
    (void)shots.shoot(*ctx.sim.terrain(), sx, sz + 15, 110.0f);

    const auto health_fill_under = [&](const Frame& frame, sim::EntityId id) {
        const sim::Entity* e = ctx.sim.entity_registry().find(id);
        const auto at = e ? screen_of(r, e->position()) : std::nullopt;
        if (!at) {
            return false;
        }
        for (const Quad& q : frame.overlay) {
            if ((same_colour(q, 1.0f, 0.0f, 0.0f) || same_colour(q, 1.0f, 1.0f, 0.0f)) &&
                std::abs(q.x - (*at)[0]) < 40.0f && q.y > (*at)[1] - 2.0f &&
                q.y < (*at)[1] + 40.0f) {
                return true;
            }
        }
        return false;
    };
    const auto frame_with = [&](bool option) {
        r.set_attached_lifebars(option);
        shots.recapture();
        shots.redraw();
        return drawn(r);
    };

    Frame f = frame_with(false);
    t.check(health_fill_under(f, free_id), "option off: the free engineer's health bar shows");
    t.check(!health_fill_under(f, held_id),
            "option off: the engineer attached to the power generator has none");
    t.check(!health_fill_under(f, tank_id), "option off: the tank in the factory has none");

    f = frame_with(true);
    t.check(health_fill_under(f, free_id) && health_fill_under(f, held_id) &&
                health_fill_under(f, tank_id),
            "option on: all three health bars show");
}

} // namespace osc::test
