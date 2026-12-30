// --guard-engage-test: a guard takes on an enemy near it and goes home
// after, as Moho's CUnitGuardTask does, and a guard of a point (retail's AI
// guards bases and markers so) goes there.
//
// A UEF T1 tank guards a T2 tank. An enemy engineer stands 23 from the
// guard: within its GuardScanRadius (25), beyond its weapon's reach (20.7)
// and its sight (20); an engineer of its army, 12 off, sees it (a guard, as
// Moho's, takes on only what its army has a blip of).
// 1. The guard breaks off to attack it, still Guarding (and Attacking) and
//    still guarding the T2 tank, as scripts see it.
// 2. It kills it, and its Guard is its order again.
// 3. It goes home to the T2 tank.
// 4. An idle T1 tank 23 from an enemy engineer of its own, seen the same
//    way, never moves: only the guard looks so far.
// 5. IssueGuard at a position: the tank goes there and guards it, Guarding
//    with no guarded unit.
// 6. A T1 tank guarding a T1 tank fights an enemy one; its Guard dragged onto
//    a T2 tank of its army, it shoots the T2 tank, which takes no harm (its
//    shots don't collide with their own army), and no longer the enemy.
//
// Before, a guard only followed, and a Guard of a position was dropped.

#include "integration_tests.hpp"
#include "intel_probe.hpp"
#include "render_probe.hpp"
#include "tick_until.hpp"

#include "lua/lua_state.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

#include <fmt/format.h>
#include <lua.h>
#include <spdlog/spdlog.h>

#include <cmath>
#include <string>

namespace osc::test {

void test_guard_engage(TestContext& ctx) {
    spdlog::info("=== GUARD ENGAGE TEST: a guard takes on an enemy near it ===");
    Tally t;
    const auto spot = quiet_spot(ctx.sim);
    if (!spot) {
        t.check(false, "dry ground 60 from every unit");
        return;
    }
    const f32 sx = spot->x;
    const f32 sz = spot->z;
    auto& registry = ctx.sim.entity_registry();
    const auto unit = [&](sim::EntityId id) {
        sim::Entity* e = registry.find(id);
        return e && e->is_unit() && !e->destroyed() ? static_cast<sim::Unit*>(e) : nullptr;
    };
    // `code` (Lua) passes when it runs without an error.
    const auto lua_ok = [&](const std::string& code) {
        return static_cast<bool>(ctx.lua_state.do_string(code));
    };

    const sim::EntityId ward_id = spawn_unit(ctx, "__osc_ge_ward", "uel0202", "ARMY_1", {sx, sz});
    const sim::EntityId guard_id =
        spawn_unit(ctx, "__osc_ge_guard", "uel0201", "ARMY_1", {sx + 5, sz});
    const sim::EntityId enemy_id =
        spawn_unit(ctx, "__osc_ge_enemy", "uel0105", "ARMY_2", {sx + 28, sz});
    const sim::EntityId idle_id =
        spawn_unit(ctx, "__osc_ge_idle", "uel0201", "ARMY_1", {sx, sz + 50});
    const sim::EntityId bait_id =
        spawn_unit(ctx, "__osc_ge_bait", "uel0105", "ARMY_2", {sx + 23, sz + 50});
    spawn_unit(ctx, "__osc_ge_spot1", "uel0105", "ARMY_1", {sx + 28, sz + 12});
    spawn_unit(ctx, "__osc_ge_spot2", "uel0105", "ARMY_1", {sx + 23, sz + 62});
    sim::Unit* guard = unit(guard_id);
    if (!guard || !unit(ward_id) || !unit(enemy_id) || !unit(idle_id) || !unit(bait_id)) {
        t.check(false, "the units spawn");
        return;
    }
    const sim::Vector3 idle_at = unit(idle_id)->position();
    run_lua(ctx, "IssueGuard({__osc_ge_guard}, __osc_ge_ward)");

    const auto engaged =
        tick_until(ctx, "Test 1: the guard breaks off to attack the engineer 23 off", 40, [&] {
            const sim::Unit* g = unit(guard_id);
            if (!g) {
                return false;
            }
            const auto& q = g->command_queue();
            return !q.empty() && q.front().from_guard &&
                   q.front().type == sim::CommandType::Attack && q.front().target_id == enemy_id;
        });
    t.check(engaged && lua_ok("if not __osc_ge_guard:IsUnitState('Guarding') or "
                              "not __osc_ge_guard:IsUnitState('Attacking') or "
                              "__osc_ge_guard:GetGuardedUnit() ~= __osc_ge_ward then "
                              "error('states') end"),
            "Test 1: fighting, it is Guarding and Attacking, and guards the T2 tank");

    const auto killed =
        tick_until(ctx, "Test 2: it kills the engineer", 600, [&] { return !unit(enemy_id); });
    guard = unit(guard_id);
    t.check(killed && guard && !guard->command_queue().empty() &&
                guard->command_queue().front().type == sim::CommandType::Guard &&
                guard->command_queue().front().target_id == ward_id,
            "Test 2: it kills the engineer, and its Guard is its order again");

    tick_until(ctx, "Test 3: it goes home to the T2 tank", 300, [&] {
        guard = unit(guard_id);
        const sim::Unit* ward = unit(ward_id);
        return guard && ward &&
               std::hypot(guard->position().x - ward->position().x,
                          guard->position().z - ward->position().z) <= 10.5f &&
               !guard->command_queue().front().guard_returning;
    });

    const sim::Unit* idle = unit(idle_id);
    const f32 idle_moved =
        idle ? std::hypot(idle->position().x - idle_at.x, idle->position().z - idle_at.z) : 1e9f;
    t.check(idle && idle_moved < 0.5f && unit(bait_id),
            fmt::format("Test 4: an idle tank 23 from an engineer stays put ({:.2f})", idle_moved));

    run_lua(ctx,
            fmt::format("__osc_ge_bait:Destroy()\n"
                        "IssueGuard({{__osc_ge_idle}}, {{{0}, GetTerrainHeight({0}, {1}), {1}}})",
                        sx + 20, sz - 30));
    const auto there = tick_until(ctx, "Test 5: the tank guarding a position goes there", 600, [&] {
        const sim::Unit* u = unit(idle_id);
        return u && !u->command_queue().empty() &&
               u->command_queue().front().type == sim::CommandType::Guard &&
               !u->command_queue().front().target_id &&
               std::hypot(u->position().x - (sx + 20), u->position().z - (sz - 30)) <= 2.5f;
    });
    t.check(there && lua_ok("if not __osc_ge_idle:IsUnitState('Guarding') or "
                            "__osc_ge_idle:GetGuardedUnit() ~= nil then error('states') end"),
            "Test 5: IssueGuard at a position: the tank goes there and guards it");

    const auto moved_spot = quiet_spot(ctx.sim);
    if (!moved_spot) {
        t.check(false, "Test 6: dry ground 60 from every unit");
        spdlog::info("=== GUARD ENGAGE TEST: {} passed, {} failed ===", t.pass, t.fail);
        return;
    }
    const f32 mx = moved_spot->x;
    const f32 mz = moved_spot->z;
    spawn_unit(ctx, "__osc_ge_w6", "uel0201", "ARMY_1", {mx, mz});
    const sim::EntityId g6_id = spawn_unit(ctx, "__osc_ge_g6", "uel0201", "ARMY_1", {mx - 4, mz});
    const sim::EntityId e6_id = spawn_unit(ctx, "__osc_ge_e6", "uel0201", "ARMY_2", {mx + 10, mz});
    const sim::EntityId n6_id = spawn_unit(ctx, "__osc_ge_n6", "uel0202", "ARMY_1", {mx, mz + 12});
    run_lua(ctx, R"(
        __osc_ge_w6:SetFireState('HoldFire')
        __osc_ge_n6:SetFireState('HoldFire')
        __osc_ge_e6:SetFireState('HoldFire')
        __osc_ge_e6:SetCanTakeDamage(false)
        __osc_ge_shots = {}
        local w = __osc_ge_g6:GetWeapon(1)
        local fire = w.CreateProjectileAtMuzzle
        w.CreateProjectileAtMuzzle = function(self, muzzle)
            local at = self:GetCurrentTarget()
            local key = at and tostring(at:GetEntityId()) or 'none'
            __osc_ge_shots[key] = (__osc_ge_shots[key] or 0) + 1
            return fire(self, muzzle)
        end
        function __osc_ge_shots_at(u)
            return __osc_ge_shots[tostring(u:GetEntityId())] or 0
        end
        IssueGuard({__osc_ge_g6}, __osc_ge_w6)
    )");
    tick_until(ctx, "Test 6: the guard fights the enemy tank", 60, [&] {
        const sim::Unit* g = unit(g6_id);
        return g && !g->command_queue().empty() && g->command_queue().front().from_guard &&
               g->command_queue().front().target_id == e6_id &&
               lua_true(ctx.lua_state, "__osc_ge_shots_at(__osc_ge_e6) > 0");
    });
    sim::Unit* g6 = unit(g6_id);
    const sim::Unit* n6 = unit(n6_id);
    if (!g6 || !n6 || !g6->guard_order()) {
        t.check(false, "Test 6: the guard and its Guard");
        spdlog::info("=== GUARD ENGAGE TEST: {} passed, {} failed ===", t.pass, t.fail);
        return;
    }
    sim::SimCallbackEntry drag;
    drag.func_name = sim::kSetCommandTargetCallback;
    drag.args["Command"] = static_cast<double>(g6->guard_order()->command_id);
    drag.args["Target"] = static_cast<double>(n6_id.key());
    drag.unit_ids = {g6_id};
    ctx.sim.submit_callback(drag);
    tick_for(ctx, 5);
    run_lua(ctx, "__osc_ge_at_enemy = __osc_ge_shots_at(__osc_ge_e6)");
    tick_until(ctx, "Test 6: the guard shoots the T2 tank it now guards", 120,
               "__osc_ge_shots_at(__osc_ge_n6) >= 4");
    tick_for(ctx, 30);
    run_lua(ctx, "LOG(string.format('guard-moved: %d shots at the T2 tank, %d at the enemy (%d by "
                 "the drag), the T2 tank at %g of %g', __osc_ge_shots_at(__osc_ge_n6), "
                 "__osc_ge_shots_at(__osc_ge_e6), __osc_ge_at_enemy, __osc_ge_n6:GetHealth(), "
                 "__osc_ge_n6:GetMaxHealth()))");
    n6 = unit(n6_id);
    t.check(n6 && n6->health() == n6->max_health() &&
                lua_true(ctx.lua_state, "__osc_ge_shots_at(__osc_ge_n6) >= 4") &&
                lua_true(ctx.lua_state, "__osc_ge_shots_at(__osc_ge_e6) == __osc_ge_at_enemy") &&
                lua_true(ctx.lua_state, "__osc_ge_g6:GetGuardedUnit() == __osc_ge_n6"),
            "Test 6: its Guard dragged onto a T2 tank of its army, it shoots that tank, which "
            "takes no harm, and the enemy no more");

    spdlog::info("=== GUARD ENGAGE TEST: {} passed, {} failed ===", t.pass, t.fail);
}

} // namespace osc::test
