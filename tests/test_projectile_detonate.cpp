// A projectile's detonate band, as Moho's CheckCollision ends (Steam's exe 0x006A476E, faf-re
// Projectile.cpp): its height over the ground or the water where its step ends, against its
// DetonateBelowHeight on the way down and its DetonateAboveHeight on the way up, bursts it
// 'Air' where the step crosses the height over the ground, in place of anything else the
// step met. Flak bursts at its target's height (DetonatesAtTargetHeight), and a fragmentation
// shell splits as it comes down.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "core/worker_pool.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/entity_registry.hpp"
#include "sim/line_collider_grid.hpp"
#include "sim/manipulator.hpp"
#include "sim/projectile.hpp"
#include "sim/shield.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <algorithm>
#include <memory>
#include <tuple>
#include <vector>

using Catch::Approx;
using osc::f32;
using osc::sim::EntityRegistry;
using osc::sim::Projectile;

namespace {

constexpr f32 kGround = 1000.0f / 128.0f; // 7.8125

/// A shot at (20, y, 20) over flat ground, moving straight up or down at `vy`, stepped once.
struct Shot {
    osc::map::Terrain terrain;
    EntityRegistry reg;
    Projectile* p = nullptr;

    explicit Shot(f32 y, f32 vy, f32 water = 0.0f)
        : terrain(osc::map::Heightmap(64, 64, 1.0f / 128.0f, std::vector<osc::u16>(65 * 65, 1000)),
                  water, water > 0.0f) {
        reg.init_spatial_grid(64, 64);
        auto shot = std::make_unique<Projectile>();
        shot->set_position({20.0f, y, 20.0f});
        shot->velocity = {0.0f, vy, 0.0f};
        p = static_cast<Projectile*>(reg.find(reg.register_entity(std::move(shot))));
    }

    /// One tick, its move committed (an impact sets where it is)
    void step() {
        p->update(0.1, reg, nullptr, &terrain, 1);
        reg.advance_coords();
    }
};

} // namespace

TEST_CASE("Flak bursts where its step rises through its height over the ground", "[projectile]") {
    Shot s(12.0f, 300.0f); // up 30 this step
    s.p->detonate_above_override = 10.0f;
    s.step();
    REQUIRE(s.p->impact_waiting());
    CHECK(s.p->impact_kind == "Air");
    // (10 + ground - 12) / 30 of the step: 10 over the ground
    CHECK(s.p->impact_interpolation == Approx((10.0f + kGround - 12.0f) / 30.0f));
    CHECK(s.p->position().y == Approx(kGround + 10.0f));
}

TEST_CASE("A shell coming down bursts at its height, without rising past it first, and not on "
          "the ground",
          "[projectile]") {
    Shot s(kGround + 8.0f, -100.0f); // down 10: the step ends 2 under the ground
    s.p->detonate_below_height = 3.0f;
    s.step();
    REQUIRE(s.p->impact_waiting());
    CHECK(s.p->impact_kind == "Air");
    CHECK(s.p->impact_interpolation == Approx(0.5f));
    CHECK(s.p->position().y == Approx(kGround + 3.0f));
}

TEST_CASE("A burst is at least a tenth of the step along, and at most all of it", "[projectile]") {
    // Just under the band: a hundredth of the step would reach it, a tenth is taken
    Shot near(kGround + 9.9f, 100.0f);
    near.p->detonate_above_override = 10.0f;
    near.step();
    REQUIRE(near.p->impact_waiting());
    CHECK(near.p->impact_interpolation == Approx(0.1f));
    CHECK(near.p->position().y == Approx(kGround + 10.9f));

    // Over deep water the height is the water's, the solve the ground's: past the step
    Shot sea(30.0f, -80.0f, 20.0f); // ends at 22, 2 over the water
    sea.p->detonate_below_height = 3.0f;
    sea.step();
    REQUIRE(sea.p->impact_waiting());
    CHECK(sea.p->impact_interpolation == Approx(1.0f));
    CHECK(sea.p->position().y == Approx(22.0f));
}

TEST_CASE("A detonate height set below zero leaves the blueprint's; one set at or above it "
          "stands in its place",
          "[projectile]") {
    Shot bp(12.0f, 300.0f);
    bp.p->detonate_above_height = 10.0f;
    bp.p->detonate_above_override = -1.0f;
    bp.step();
    REQUIRE(bp.p->impact_waiting());
    CHECK(bp.p->position().y == Approx(kGround + 10.0f));

    Shot set(12.0f, 300.0f);
    set.p->detonate_above_height = 10.0f;
    set.p->detonate_above_override = 20.0f;
    set.step();
    REQUIRE(set.p->impact_waiting());
    CHECK(set.p->position().y == Approx(kGround + 20.0f));

    // Going the band's other way, nothing
    Shot down(kGround + 30.0f, -50.0f);
    down.p->detonate_above_override = 10.0f;
    down.step();
    CHECK_FALSE(down.p->impact_waiting());
}

TEST_CASE("Over the sea a shot that skims no surface bursts by the water on retail's rule, by "
          "the ground on FAF's",
          "[projectile]") {
    const bool faf = GENERATE(false, true);
    Shot sea(30.0f, -80.0f, 20.0f); // ends at 22: 2 over the water, 14 over the ground
    sea.reg.set_faf_exe(faf);
    sea.p->collide_surface = false;
    sea.p->detonate_below_height = 3.0f;
    sea.step();
    INFO("faf " << faf);
    CHECK(sea.p->impact_waiting() == !faf);
}

TEST_CASE("S4a/S6 LineColliderGrid inline handle, multi-grid fallback, and Y-slab sweep parity",
          "[projectile][line_grid][wave6]") {
    osc::map::Terrain terrain(
        osc::map::Heightmap(128, 128, 1.0f / 128.0f, std::vector<osc::u16>(129 * 129, 1000)), 0.0f,
        false);
    EntityRegistry reg;
    reg.init_spatial_grid(128, 128);
    osc::sim::LineColliderGrid grid1;
    osc::sim::LineColliderGrid grid2;
    grid1.init(128, 128);
    grid2.init(128, 128);

    std::vector<osc::sim::Unit*> units;
    for (int i = 0; i < 12; ++i) {
        auto u = std::make_unique<osc::sim::Unit>();
        u->set_army(1);
        const f32 y = (i % 2 == 0) ? kGround : kGround + 40.0f;
        u->set_position({20.0f + static_cast<f32>(i) * 4.0f, y, 30.0f});
        u->set_collision_shape(
            {osc::sim::CollisionShapeType::BOX, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 1.0f});
        auto* raw = static_cast<osc::sim::Unit*>(reg.find(reg.register_entity(std::move(u))));
        units.push_back(raw);
        grid1.add_or_update(*raw);
        grid2.add_or_update(*raw); // exercises fallback SlotMap path when already inline in grid1
    }
    // Large collider (> MAX_INLINE_REACH = 8.0f) to exercise large_colliders_ path.
    auto shield = std::make_unique<osc::sim::Shield>();
    shield->set_army(1);
    shield->set_position({60.0f, kGround + 2.0f, 30.0f});
    shield->set_collision_shape(
        {osc::sim::CollisionShapeType::SPHERE, 0.0f, 0.0f, 0.0f, 12.0f, 12.0f, 12.0f});
    auto* raw_shield = reg.find(reg.register_entity(std::move(shield)));
    grid1.add_or_update(*raw_shield);
    grid2.add_or_update(*raw_shield);

    // Move unit #2 across 16u cell boundary via inline fast path and remove unit #1 via swap-pop.
    units[2]->set_position({45.0f, kGround, 30.0f});
    reg.advance_coords();
    grid1.update_position(*units[2]);
    grid2.update_position(*units[2]);
    grid1.remove(*units[1]);
    grid2.remove(*units[1]);
    CHECK(grid1.size() == 12);
    CHECK(grid2.size() == 12);

    // High-altitude segment must reject ground units in collect_along_segment_y while keeping
    // air units at kGround + 40.0f.
    std::vector<osc::sim::Entity*> high_hits;
    grid1.collect_along_segment_y(15.0f, kGround + 40.5f, 30.0f, 55.0f, kGround + 40.5f, 30.0f,
                                  high_hits);
    CHECK_FALSE(high_hits.empty());
    for (const osc::sim::Entity* e : high_hits) {
        CHECK(e->position().y > kGround + 20.0f);
    }

    // Verify Projectile::update with live LineColliderGrid* matches line_grid == nullptr
    // identically.
    const auto run_shot = [&](const osc::sim::LineColliderGrid* lg) {
        auto shot = std::make_unique<Projectile>();
        shot->set_army(0);
        shot->set_position({18.0f, kGround + 1.0f, 30.0f});
        shot->velocity = {60.0f, 0.0f, 0.0f};
        auto* p = static_cast<Projectile*>(reg.find(reg.register_entity(std::move(shot))));
        p->update(0.1, reg, nullptr, &terrain, 1, lg);
        const auto res =
            std::tuple{p->impact_waiting(),     p->impact_entity_id,     p->impact_interpolation,
                       p->pending_position().x, p->pending_position().y, p->pending_position().z};
        reg.destroy(*p);
        return res;
    };

    const auto with_grid = run_shot(&grid1);
    const auto without_grid = run_shot(nullptr);
    CHECK(with_grid == without_grid);
    CHECK(std::get<0>(with_grid));
    CHECK(std::get<1>(with_grid) == units[0]->entity_id());
}

TEST_CASE("S4b speculative parallel ballistic projectiles match forced-serial bit-for-bit",
          "[projectile][pool][wave6]") {
    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;
    osc::WorkerPool::instance().set_enabled(true);

    struct LuaGuard {
        lua_State* L = lua_open();
        ~LuaGuard() { lua_close(L); }
    };

    struct CollideCtx {
        Projectile* mutated_proj = nullptr;
        osc::sim::Unit* doomed_target = nullptr;
        int checks = 0;
    };

    const auto run_sim = [](bool force_serial) {
        LuaGuard g;
        osc::sim::SimState sim(g.L, nullptr);
        sim.set_force_serial_projectiles(force_serial);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::vector<osc::u16>(257 * 257, 1000));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 10.0f, true));
        sim.build_pathfinding_grid();
        sim.build_spatial_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");

        // Place target units in army 1 along x = 60..200.
        std::vector<osc::sim::Unit*> targets;
        for (int i = 0; i < 12; ++i) {
            auto u = std::make_unique<osc::sim::Unit>();
            u->set_army(1);
            u->set_position(
                {70.0f + static_cast<f32>(i) * 10.0f, 14.0f, 30.0f + static_cast<f32>(i) * 12.0f});
            u->set_collision_shape(
                {osc::sim::CollisionShapeType::BOX, 0.0f, 1.0f, 0.0f, 2.0f, 2.0f, 2.0f});
            u->set_max_health(100.0f);
            u->set_health(100.0f);
            auto* raw = u.get();
            sim.entity_registry().register_entity(std::move(u));
            targets.push_back(raw);
        }

        // Spawn 64 ballistic projectiles (> kProjParallelThreshold = 32) plus tracking, flak,
        // and water-crossing shots.
        std::vector<Projectile*> shots;
        for (int i = 0; i < 64; ++i) {
            auto p = std::make_unique<Projectile>();
            p->set_army(0);
            const int row = i / 12;
            const f32 z = 30.0f + static_cast<f32>(i % 12) * 12.0f;
            p->set_position({50.0f + static_cast<f32>(row) * 4.0f, 15.0f, z});
            p->velocity = {45.0f, -2.0f, 0.0f};
            p->ballistic_accel = -4.9f;
            p->acceleration = 2.0f;
            p->max_speed = 60.0f;
            p->velocity_align = true;
            if (i == 2 || i == 3) {
                p->tracking = true;
                p->target_entity_id = targets[static_cast<size_t>(i)]->entity_id();
                p->turn_rate = 180.0f;
            }
            if (i == 4 || i == 5) {
                p->set_position({40.0f, 11.0f, 20.0f + static_cast<f32>(i) * 5.0f});
                p->velocity = {10.0f, -30.0f, 0.0f};
                p->destroy_on_water = true;
            }
            if (i == 6 || i == 7) {
                p->set_position({40.0f, 22.0f, 90.0f + static_cast<f32>(i) * 5.0f});
                p->velocity = {10.0f, -35.0f, 0.0f};
                p->detonate_below_height = 5.0f;
            }
            auto* raw = p.get();
            sim.entity_registry().register_entity(std::move(p));
            shots.push_back(raw);
        }

        // Attach a Lua OnCollisionCheck on targets[0] that rejects collision AND mutates a later
        // projectile's velocity directly + destroys targets[5] mid-step (testing FlightInputs +
        // proj_world_epoch_ re-speculation!).
        CollideCtx cctx{shots[40], targets[5], 0};
        lua_pushlightuserdata(g.L, &cctx);
        lua_pushcclosure(
            g.L,
            [](lua_State* L) -> int {
                auto* c = static_cast<CollideCtx*>(lua_touserdata(L, lua_upvalueindex(1)));
                ++c->checks;
                if (c->checks == 1) {
                    if (c->mutated_proj) c->mutated_proj->velocity = {5.0f, 20.0f, 5.0f};
                    if (c->doomed_target) c->doomed_target->mark_destroyed();
                }
                lua_pushboolean(L, 0);
                return 1;
            },
            1);
        lua_newtable(g.L);
        lua_pushstring(g.L, "OnCollisionCheck");
        lua_pushvalue(g.L, -3);
        lua_rawset(g.L, -3);
        const int target_ref = luaL_ref(g.L, LUA_REGISTRYINDEX);
        lua_pop(g.L, 1);
        targets[0]->set_lua_table_ref(target_ref);

        // Give shot[0] a Lua table so collision_allowed runs OnCollisionCheck.
        lua_newtable(g.L);
        const int shot_ref = luaL_ref(g.L, LUA_REGISTRYINDEX);
        shots[0]->set_lua_table_ref(shot_ref);

        sim.entity_registry().advance_coords();
        std::vector<osc::u32> checksums;
        for (int t = 0; t < 10; ++t) {
            sim.tick();
            checksums.push_back(sim.beat_checksum().total());
        }
        return std::tuple{cctx.checks, std::move(checksums)};
    };

    const auto [s_checks, s_csums] = run_sim(true);
    const auto [p_checks, p_csums] = run_sim(false);
    CHECK(s_checks > 0);
    CHECK(p_checks == s_checks);
    CHECK(p_csums == s_csums);
}

TEST_CASE("Shots stepped on the pool or not stop at a unit destroyed before their turn in the "
          "tick, and pass where it stood the tick after",
          "[projectile][pool]") {
    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;
    osc::WorkerPool::instance().set_enabled(true);

    struct LuaGuard {
        lua_State* L = lua_open();
        ~LuaGuard() { lua_close(L); }
    };

    for (const bool force_serial : {true, false}) {
        CAPTURE(force_serial);
        LuaGuard g;
        osc::sim::SimState sim(g.L, nullptr);
        sim.set_force_serial_projectiles(force_serial);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::vector<osc::u16>(257 * 257, 0));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.build_spatial_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");
        EntityRegistry& reg = sim.entity_registry();

        auto wreck = std::make_unique<osc::sim::Unit>();
        wreck->set_army(1);
        wreck->set_position({100.0f, 0.0f, 100.0f});
        wreck->set_collision_shape(
            {osc::sim::CollisionShapeType::BOX, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 1.0f});
        const osc::sim::EntityId doomed = reg.register_entity(std::move(wreck));

        const auto shoot = [&](f32 x, f32 z) {
            auto p = std::make_unique<Projectile>();
            p->set_army(0);
            p->set_position({x, 1.0f, z});
            p->velocity = {60.0f, 0.0f, 0.0f};
            return static_cast<Projectile*>(reg.find(reg.register_entity(std::move(p))));
        };
        Projectile* first = shoot(95.0f, 100.0f);
        Projectile* second = shoot(89.0f, 100.0f);
        for (int i = 0; i < 40; ++i) {
            shoot(20.0f, 22.0f + static_cast<f32>(i) * 4.0f);
        }
        reg.advance_coords();

        reg.destroy(*reg.find(doomed));
        sim.tick();
        CHECK(first->impact_waiting());
        CHECK(first->impact_entity_id == doomed);
        CHECK(first->position().x == Approx(99.0f));
        CHECK_FALSE(second->impact_waiting());

        sim.tick();
        CHECK_FALSE(reg.find(doomed));
        CHECK_FALSE(second->impact_waiting());
        CHECK(second->position().x == Approx(101.0f));
    }
}

TEST_CASE("W7-S4 tracking projectiles and LineColliderGrid delta invalidation match serial",
          "[projectile][pool][wave7]") {
    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;
    osc::WorkerPool::instance().set_enabled(true);

    struct LuaGuard {
        lua_State* L = lua_open();
        ~LuaGuard() { lua_close(L); }
    };

    struct DeltaCtx {
        osc::sim::SimState* sim = nullptr;
        osc::sim::Unit* moved_target = nullptr;
        osc::sim::Unit* doomed_target = nullptr;
        osc::sim::Unit* layer_target = nullptr;
        int triggers = 0;
    };

    const auto run_sim = [](bool force_serial) {
        LuaGuard g;
        osc::sim::SimState sim(g.L, nullptr);
        sim.set_force_serial_projectiles(force_serial);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::vector<osc::u16>(257 * 257, 1000));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 10.0f, true));
        sim.build_pathfinding_grid();
        sim.build_spatial_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");

        std::vector<osc::sim::Unit*> targets;
        for (int i = 0; i < 16; ++i) {
            auto u = std::make_unique<osc::sim::Unit>();
            u->set_army(1);
            u->set_position({120.0f + static_cast<f32>(i % 4) * 18.0f, 14.0f,
                             30.0f + static_cast<f32>(i) * 10.0f});
            u->set_collision_shape(
                {osc::sim::CollisionShapeType::BOX, 0.0f, 1.0f, 0.0f, 2.0f, 2.0f, 2.0f});
            u->set_max_health(100.0f);
            u->set_health(100.0f);
            auto* raw = u.get();
            sim.entity_registry().register_entity(std::move(u));
            targets.push_back(raw);
        }

        // Mix 48 tracking projectiles (lead-target, zig-zag, ground-tracking, underwater torpedo)
        // and 32 ballistic projectiles so both paths run in the parallel prepass while mid-walk
        // OnCollisionCheck mutates colliders (delta invalidation without overflow).
        std::vector<Projectile*> shots;
        for (int i = 0; i < 80; ++i) {
            auto p = std::make_unique<Projectile>();
            p->set_army(0);
            const f32 z = 30.0f + static_cast<f32>(i % 16) * 10.0f;
            const int col = i / 16;
            p->set_position({45.0f + static_cast<f32>(col) * 6.0f, 15.0f, z});
            p->velocity = {35.0f, 0.0f, 0.0f};
            p->acceleration = 5.0f;
            p->max_speed = 45.0f;
            p->velocity_align = true;
            if (i < 48) {
                p->tracking = true;
                p->turn_rate = 180.0f;
                p->lead_target = (i % 2 == 0);
                if (i % 6 == 0) {
                    p->has_target_position = true;
                    p->target_position = {140.0f, 14.0f, z};
                    p->max_zig_zag = 4.0f;
                    p->zig_zag_freq = 0.3f;
                    p->zig_zag_next_tick = static_cast<osc::u32>(i % 4);
                } else if (i % 6 == 1) {
                    p->set_position({45.0f, 8.0f, z});
                    p->in_water = true;
                    p->stay_underwater = true;
                    p->target_entity_id = targets[static_cast<size_t>(i % 16)]->entity_id();
                } else {
                    p->target_entity_id = targets[static_cast<size_t>(i % 16)]->entity_id();
                }
            } else {
                p->ballistic_accel = -4.9f;
            }
            auto* raw = p.get();
            sim.entity_registry().register_entity(std::move(p));
            shots.push_back(raw);
        }

        // First shot collides with targets[0] and mutates 3 colliders mid-walk + spawns a new
        // unit right in front of shot[48] to exercise delta_affects_segment (add, move, remove,
        // layer change) without overflowing kMaxDeltaEntries.
        shots[0]->set_position({118.0f, 14.5f, 30.0f});
        DeltaCtx dctx{&sim, targets[4], targets[7], targets[9], 0};
        lua_pushlightuserdata(g.L, &dctx);
        lua_pushcclosure(
            g.L,
            [](lua_State* L) -> int {
                auto* c = static_cast<DeltaCtx*>(lua_touserdata(L, lua_upvalueindex(1)));
                ++c->triggers;
                if (c->triggers == 1) {
                    if (c->moved_target) {
                        c->moved_target->set_position({150.0f, 14.0f, 70.0f});
                        c->moved_target->place_now();
                    }
                    if (c->doomed_target) {
                        c->doomed_target->mark_destroyed();
                    }
                    if (c->layer_target) {
                        c->layer_target->set_layer("Air");
                    }
                    auto blocker = std::make_unique<osc::sim::Unit>();
                    blocker->set_army(1);
                    blocker->set_position({64.0f, 15.0f, 30.0f});
                    blocker->set_collision_shape(
                        {osc::sim::CollisionShapeType::BOX, 0.0f, 0.0f, 0.0f, 4.0f, 4.0f, 4.0f});
                    blocker->set_max_health(100.0f);
                    blocker->set_health(100.0f);
                    c->sim->entity_registry().register_entity(std::move(blocker));
                }
                lua_pushboolean(L, 0);
                return 1;
            },
            1);
        lua_newtable(g.L);
        lua_pushstring(g.L, "OnCollisionCheck");
        lua_pushvalue(g.L, -3);
        lua_rawset(g.L, -3);
        const int target_ref = luaL_ref(g.L, LUA_REGISTRYINDEX);
        lua_pop(g.L, 1);
        targets[0]->set_lua_table_ref(target_ref);

        lua_newtable(g.L);
        shots[0]->set_lua_table_ref(luaL_ref(g.L, LUA_REGISTRYINDEX));

        sim.entity_registry().advance_coords();
        std::vector<osc::u32> checksums;
        for (int t = 0; t < 15; ++t) {
            sim.tick();
            checksums.push_back(sim.beat_checksum().total());
        }
        return std::tuple{dctx.triggers, std::move(checksums)};
    };

    const auto [s_triggers, s_csums] = run_sim(true);
    const auto [p_triggers, p_csums] = run_sim(false);
    CHECK(s_triggers > 0);
    CHECK(p_triggers == s_triggers);
    CHECK(p_csums == s_csums);
}

TEST_CASE("A shot meets a unit that started or stopped being carried earlier in the tick as it "
          "is then, with the worker pool and without it",
          "[projectile][transport][pool]") {
    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;
    osc::WorkerPool::instance().set_enabled(true);

    enum class Change { TransportGone, OutOfStorage, IntoStorage, Boards };
    const Change change =
        GENERATE(Change::TransportGone, Change::OutOfStorage, Change::IntoStorage, Change::Boards);
    const bool freed = change == Change::TransportGone || change == Change::OutOfStorage;
    INFO("change " << static_cast<int>(change));

    struct LuaGuard {
        lua_State* L = lua_open();
        ~LuaGuard() { lua_close(L); }
    };
    struct Carry {
        osc::sim::SimState* sim;
        osc::sim::Unit* carrier;
        osc::sim::Unit* cargo;
        Change change;
    };

    const auto hits = [change, freed](bool serial) {
        LuaGuard g;
        osc::sim::SimState sim(g.L, nullptr);
        sim.set_force_serial_projectiles(serial);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::vector<osc::u16>(257 * 257, 1000));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.build_spatial_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");
        EntityRegistry& reg = sim.entity_registry();

        const auto unit = [&](bool collides, const char* motion) {
            auto u = std::make_unique<osc::sim::Unit>();
            u->set_army(1);
            u->set_motion_type(motion);
            u->set_position({128.0f, 40.0f, 128.0f});
            if (collides) {
                u->set_collision_shape(
                    {osc::sim::CollisionShapeType::BOX, 0.0f, 0.0f, 0.0f, 2.0f, 2.0f, 2.0f});
            }
            u->set_max_health(100.0f);
            u->set_health(100.0f);
            return static_cast<osc::sim::Unit*>(reg.find(reg.register_entity(std::move(u))));
        };
        const auto shot = [&](f32 x, f32 y, f32 z) {
            auto p = std::make_unique<Projectile>();
            p->set_army(0);
            p->set_position({x, y, z});
            p->velocity = {40.0f, 0.0f, 0.0f};
            p->lifetime_end = 1000000;
            return static_cast<Projectile*>(reg.find(reg.register_entity(std::move(p))));
        };

        // The shots ahead of it in the tick have the batch computed before the unit's change.
        for (int i = 0; i < 40; ++i) {
            shot(20.0f, 60.0f, 20.0f + static_cast<f32>(i) * 5.0f);
        }
        osc::sim::Unit* carrier = unit(false, "RULEUMT_None");
        osc::sim::Unit* cargo = unit(true, "RULEUMT_Land");
        const Projectile* last = shot(126.0f, 40.0f, 128.0f);
        Carry carry{&sim, carrier, cargo, change};
        if (change == Change::TransportGone) {
            cargo->set_transport_id(carrier->entity_id());
            reg.unregister_entity(carrier->entity_id());
        } else {
            if (change == Change::OutOfStorage) {
                carrier->add_to_storage(*cargo, reg, g.L);
            }
            lua_newtable(g.L);
            carrier->set_lua_table_ref(luaL_ref(g.L, LUA_REGISTRYINDEX));
            lua_pushlightuserdata(g.L, &carry);
            lua_pushcclosure(
                g.L,
                [](lua_State* L) -> int {
                    const auto* c = static_cast<Carry*>(lua_touserdata(L, lua_upvalueindex(1)));
                    EntityRegistry& registry = c->sim->entity_registry();
                    if (c->change == Change::OutOfStorage) {
                        c->carrier->remove_from_storage(*c->cargo, registry, L);
                    } else if (c->change == Change::IntoStorage) {
                        c->carrier->add_to_storage(*c->cargo, registry, L);
                    } else {
                        c->cargo->attach_to_transport(c->carrier, registry, L);
                    }
                    return 0;
                },
                1);
            sim.economy_events()
                .create(carrier->entity_id(), 0.0, 0.0, 0.1)
                ->set_callback_ref(luaL_ref(g.L, LUA_REGISTRYINDEX));
        }
        reg.advance_coords();
        REQUIRE(static_cast<bool>(cargo->transport_id()) == freed);
        sim.tick();
        REQUIRE(static_cast<bool>(cargo->transport_id()) == !freed);
        return last->impact_entity_id == cargo->entity_id();
    };

    CHECK(hits(true) == freed);
    CHECK(hits(false) == freed);
}
