#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "core/worker_pool.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/manipulator.hpp"
#include "sim/projectile.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <algorithm>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

using osc::f32;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::Weapon;
using osc::test::tick_until;

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

Unit* unit(SimState& sim, int army, f32 x, f32 z, const char* motion = "RULEUMT_None") {
    auto u = std::make_unique<Unit>();
    u->set_army(army);
    u->set_motion_type(motion);
    u->set_position({x, 8.3f, z});
    u->set_max_health(100.0f);
    u->set_health(100.0f);
    auto* raw = u.get();
    sim.entity_registry().register_entity(std::move(u));
    return raw;
}

/// A gun of army 0 at (64, 64) facing +z, and an enemy of army 1 10 east of it.
struct Scene {
    LuaGuard g;
    SimState sim{g.L, nullptr};
    Unit* gun = nullptr;
    Unit* enemy = nullptr;
    Weapon* weapon = nullptr;
    explicit Scene(const std::string& fog = "none", bool ridge = false,
                   const char* enemy_motion = "RULEUMT_None", f32 z = 64.0f) {
        std::vector<osc::u16> heights(129 * 129, 1000);
        if (ridge) {
            for (int row = 0; row <= 128; ++row) {
                heights[static_cast<size_t>(row) * 129 + 69] = 4000;
            }
        }
        osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war(fog);
        sim.set_victory_condition("sandbox");
        gun = unit(sim, 0, 64.0f, z);
        enemy = unit(sim, 1, 74.0f, z, enemy_motion);
        auto w = std::make_unique<Weapon>();
        w->max_range = 20.0f;
        w->damage = 10.0f;
        w->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
        gun->add_weapon(std::move(w));
        weapon = gun->weapons().back().get();
    }
    void attach_enemy() {
        Unit* holder = unit(sim, 1, 74.0f, 64.0f);
        holder->set_do_not_target(true);
        enemy->set_parent(holder->entity_id(), 0);
    }
    void ticks(int n) {
        for (int t = 0; t < n; ++t) {
            weapon->fire_clock = 1000000;
            sim.tick();
        }
    }
    bool picks(const Unit* u, int n = 5) {
        ticks(n);
        return weapon->target_entity_id == u->entity_id();
    }
};

} // namespace

TEST_CASE("A weapon passes over an attached unit in the air or unfinished, and an unfinished "
          "aircraft",
          "[weapon][targets]") {
    struct Case {
        const char* what;
        bool attached;
        const char* layer;
        bool being_built;
        bool picked;
    };
    for (const Case& c : {
             Case{"a unit", false, "Land", false, true},
             Case{"an aircraft", false, "Air", false, true},
             Case{"an unfinished structure", false, "Land", true, true},
             Case{"an unfinished aircraft", false, "Air", true, false},
             Case{"an unfinished unit on its factory", true, "Land", true, false},
             Case{"an unfinished aircraft on its factory", true, "Air", true, false},
             Case{"cargo in the air", true, "Air", false, false},
         }) {
        CAPTURE(c.what);
        Scene s;
        s.enemy->set_layer(c.layer);
        s.enemy->set_is_being_built(c.being_built);
        if (c.attached) {
            s.attach_enemy();
        }
        CHECK(s.picks(s.enemy) == c.picked);
    }
}

TEST_CASE("A weapon passes over a unit on the ground off the map, and one its unit is to reclaim",
          "[weapon][targets]") {
    SECTION("off the map on the ground") {
        Scene s;
        s.sim.set_playable_rect(0.0f, 0.0f, 70.0f, 128.0f);
        CHECK_FALSE(s.picks(s.enemy));
    }
    SECTION("off the map in the air") {
        Scene s;
        s.sim.set_playable_rect(0.0f, 0.0f, 70.0f, 128.0f);
        s.enemy->set_layer("Air");
        CHECK(s.picks(s.enemy));
    }
    SECTION("a reclaim queued behind a guard") {
        Scene s;
        const Unit* ward = unit(s.sim, 0, 60.0f, 64.0f);
        osc::sim::UnitCommand guard;
        guard.type = osc::sim::CommandType::Guard;
        guard.target_id = ward->entity_id();
        guard.target_pos = ward->position();
        osc::sim::UnitCommand reclaim;
        reclaim.type = osc::sim::CommandType::Reclaim;
        reclaim.target_id = s.enemy->entity_id();
        reclaim.target_pos = s.enemy->position();
        s.gun->push_command(guard, true);
        s.gun->push_command(reclaim, false);
        CHECK_FALSE(s.picks(s.enemy));
        CHECK(s.gun->command_queue().size() == 2);
    }
}

TEST_CASE("A weapon with no target priorities picks no unit", "[weapon][targets]") {
    Scene s;
    s.weapon->target_priorities = {};
    s.ticks(5);
    CHECK_FALSE(s.weapon->target_entity_id);
}

TEST_CASE("A weapon with no damage, or one fired on death, looks for targets; a ManualFire one "
          "doesn't",
          "[weapon][targets]") {
    struct Case {
        f32 damage;
        bool on_death;
        bool manual;
        bool picked;
    };
    for (const Case& c : {
             Case{0.0f, false, false, true},
             Case{10.0f, true, false, true},
             Case{10.0f, false, true, false},
         }) {
        CAPTURE(c.damage, c.on_death, c.manual);
        Scene s;
        s.weapon->damage = c.damage;
        s.weapon->fire_on_death = c.on_death;
        s.weapon->manual_fire = c.manual;
        CHECK(s.picks(s.enemy) == c.picked);
    }
}

TEST_CASE("A weapon with no damage fires at its target", "[weapon][targets]") {
    Scene s;
    s.weapon->damage = 0.0f;
    tick_until([&] { s.sim.tick(); }, "it fires", 10,
               [&] { return s.weapon->shots_at_target > 0; });
}

TEST_CASE("A turreted weapon takes the enemy nearest its line of fire, another the nearest",
          "[weapon][targets]") {
    for (const bool turreted : {false, true}) {
        CAPTURE(turreted);
        Scene s;
        s.weapon->turreted = turreted;
        s.enemy->set_position({64.0f, 8.3f, 56.0f});
        const Unit* ahead = unit(s.sim, 1, 64.0f, 82.0f);
        CHECK(s.picks(turreted ? ahead : s.enemy));
    }
}

TEST_CASE("A mobile unit's AutoInitiateAttackCommand or SlavedToBody weapon takes an enemy out of "
          "its arc, another doesn't",
          "[weapon][targets]") {
    struct Case {
        bool mobile;
        bool auto_initiate;
        bool slaved;
        bool picked;
    };
    for (const Case& c : {
             Case{true, false, false, false},
             Case{true, true, false, true},
             Case{true, false, true, true},
             Case{false, true, false, false},
         }) {
        CAPTURE(c.mobile, c.auto_initiate, c.slaved);
        Scene s;
        if (c.mobile) {
            s.gun->set_motion_type("RULEUMT_Land");
        }
        s.weapon->heading_arc_range = 45.0f;
        s.weapon->auto_initiate_attack_command = c.auto_initiate;
        s.weapon->slaved_to_body = c.slaved;
        s.enemy->set_position({64.0f, 8.3f, 54.0f});
        CHECK(s.picks(s.enemy, 1) == c.picked);
    }
}

TEST_CASE("A weapon takes an enemy its army has seen over a nearer one it knows only by radar",
          "[weapon][targets][intel]") {
    Scene s("explored", false, "RULEUMT_Land");
    s.weapon->target_check_period = 1;
    const Unit* seen = unit(s.sim, 1, 64.0f, 80.0f, "RULEUMT_Land");
    s.sim.add_temp_vision(0, 64.0f, 80.0f, 5.0f, 1.0f);
    tick_until([&] { s.ticks(1); }, "the weapon takes the enemy in sight", 70,
               [&] { return s.weapon->target_entity_id == seen->entity_id(); });
    tick_until([&] { s.ticks(1); }, "the weapon drops it, gone from sight", 70,
               [&] { return !s.weapon->target_entity_id; });
    s.gun->add_intel("Radar", 40.0f);
    s.gun->enable_intel("Radar");
    tick_until([&] { s.ticks(1); }, "the weapon takes an enemy on radar", 70,
               [&] { return static_cast<bool>(s.weapon->target_entity_id); });
    CHECK(s.weapon->target_entity_id == seen->entity_id());
}

TEST_CASE("A weapon passes over an enemy the ground hides, unless WeaponTerrainBlockageTest is off",
          "[weapon][targets]") {
    for (const bool ridge : {false, true}) {
        for (const bool test : {true, false}) {
            CAPTURE(ridge, test);
            Scene s("none", ridge, "RULEUMT_None", 64.5f);
            s.sim.con_vars().weapon_terrain_blockage_test = test;
            CHECK(s.picks(s.enemy) == (!ridge || !test));
        }
    }
}

TEST_CASE("units_in_radius_into reuses buffer, preserves ascending id order, and matches "
          "find_best_enemy may_target_checked",
          "[weapon][targets]") {
    for (const bool with_grid : {false, true}) {
        CAPTURE(with_grid);
        LuaGuard g;
        SimState sim(g.L, nullptr);
        if (with_grid) {
            std::vector<osc::u16> heights(129 * 129, 1000);
            osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
            sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
            sim.build_pathfinding_grid();
            sim.entity_registry().init_spatial_grid(128, 128);
        }
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("none");

        Unit* shooter = unit(sim, 0, 64.0f, 64.0f);
        auto w = std::make_unique<Weapon>();
        w->max_range = 30.0f;
        w->damage = 10.0f;
        w->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
        shooter->add_weapon(std::move(w));
        Weapon* weapon = shooter->weapons().back().get();

        // Empty result (0 candidates)
        std::vector<osc::sim::Entity*> buf;
        const auto may = [&](const osc::sim::Entity& e) {
            return Weapon::may_target(*shooter, static_cast<const Unit&>(e), &sim);
        };
        sim.entity_registry().units_in_radius_into(64.0f, 64.0f, 30.0f, buf, may);
        CHECK(buf.empty());

        // Single candidate
        Unit* e1 = unit(sim, 1, 74.0f, 64.0f);
        sim.entity_registry().units_in_radius_into(64.0f, 64.0f, 30.0f, buf, may);
        REQUIRE(buf.size() == 1);
        CHECK(buf[0] == e1);

        // Multiple candidates across cells + dying + ally + out-of-range
        Unit* e2 = unit(sim, 1, 54.0f, 64.0f); // exact same distance (10) as e1 -> lowest ID wins
        Unit* e3 = unit(sim, 1, 64.0f, 70.0f); // closer (6)
        Unit* dying = unit(sim, 1, 65.0f, 64.0f);
        dying->begin_dying();
        unit(sim, 0, 65.0f, 65.0f);   // ally
        unit(sim, 1, 120.0f, 120.0f); // out of range
        // Move e1 across cell boundary and back so cell order is non-ascending
        e1->set_position({10.0f, 8.3f, 10.0f});
        sim.entity_registry().advance_coords();
        e1->set_position({74.0f, 8.3f, 64.0f});
        sim.entity_registry().advance_coords();

        buf.reserve(16);
        const size_t cap = buf.capacity();
        sim.entity_registry().units_in_radius_into(64.0f, 64.0f, 30.0f, buf, may);
        CHECK(buf.capacity() >= cap);
        const auto ref = sim.entity_registry().units_in_radius_if(64.0f, 64.0f, 30.0f, may);
        REQUIRE(buf == ref);
        REQUIRE(buf.size() == 3);
        CHECK(buf[0]->entity_id() < buf[1]->entity_id());
        CHECK(buf[1]->entity_id() < buf[2]->entity_id());

        const auto all_units = sim.entity_registry().units_in_radius(64.0f, 64.0f, 30.0f);
        osc::sim::Entity* checked_pick =
            weapon->find_best_enemy(*shooter, buf, 30.0f, false, &sim, sim.entity_registry(), true);
        osc::sim::Entity* unchecked_pick = weapon->find_best_enemy(
            *shooter, all_units, 30.0f, false, &sim, sim.entity_registry(), false);
        CHECK(checked_pick == e3);
        CHECK(checked_pick == unchecked_pick);
        (void)e2;
    }
}

TEST_CASE("Per-army 16u targeting grid tracks set_army, overflow armies, and alliance masks",
          "[weapon][targets]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    std::vector<osc::u16> heights(129 * 129, 1000);
    osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    sim.build_pathfinding_grid();
    sim.entity_registry().init_spatial_grid(128, 128);
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");
    sim.add_army("ARMY_3", "ARMY_3");
    sim.set_fog_of_war("none");
    sim.set_victory_condition("sandbox");

    // Army 0 allied with army 2, hostile to army 1 (and default-enemy to unassigned armies).
    sim.set_alliance(0, 2, osc::sim::Alliance::Ally);
    CHECK(sim.is_ally(0, 2));
    CHECK(sim.is_enemy(0, 1));
    CHECK((sim.enemy_army_mask(0) & 0x7u) == (osc::u32{1} << 1));

    Unit* gun = unit(sim, 0, 64.0f, 64.0f);
    Unit* ally = unit(sim, 2, 70.0f, 64.0f);
    Unit* enemy = unit(sim, 1, 78.0f, 64.0f);
    Unit* neg_army = unit(sim, -1, 68.0f, 64.0f);
    Unit* hi_army = unit(sim, 33, 66.0f, 64.0f);
    sim.entity_registry().advance_coords();

    std::vector<osc::sim::Entity*> out;
    const auto accept_all = [](const osc::sim::Entity&) { return true; };

    // Only army 1 matches army 0's enemy mask (overflow excluded).
    sim.entity_registry().units_in_radius_for_armies_into(
        64.0f, 64.0f, 20.0f, sim.enemy_army_mask(0), false, out, accept_all);
    REQUIRE(out.size() == 1);
    CHECK(out[0] == enemy);

    // Re-bucket ally -> army 1 via set_army and move across a 16u cell boundary.
    ally->set_army(1);
    ally->set_position({81.0f, 8.3f, 64.0f});
    sim.entity_registry().advance_coords();

    sim.entity_registry().units_in_radius_for_armies_into(
        64.0f, 64.0f, 20.0f, sim.enemy_army_mask(0), false, out, accept_all);
    REQUIRE(out.size() == 2);
    CHECK(out[0]->entity_id() < out[1]->entity_id());
    CHECK((out[0] == enemy || out[1] == enemy));
    CHECK((out[0] == ally || out[1] == ally));

    // Overflow armies (-1 and 33) appear when include_overflow is true, in ascending id order.
    sim.entity_registry().units_in_radius_for_armies_into(64.0f, 64.0f, 20.0f, osc::u32{0}, true,
                                                          out, accept_all);
    REQUIRE(out.size() == 2);
    CHECK(out[0]->entity_id() < out[1]->entity_id());
    CHECK((out[0] == neg_army || out[1] == neg_army));
    CHECK((out[0] == hi_army || out[1] == hi_army));

    // Breaking alliance updates enemy_army_mask immediately.
    sim.set_alliance(0, 2, osc::sim::Alliance::Enemy);
    CHECK((sim.enemy_army_mask(0) & 0x7u) == ((osc::u32{1} << 1) | (osc::u32{1} << 2)));
    (void)gun;
}

TEST_CASE("Speculative parallel weapon targeting matches serial bit-for-bit",
          "[weapon][targets][pool]") {
    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;

    struct RunResult {
        std::vector<osc::u32> checksums;
        std::vector<osc::sim::EntityId> targets;
    };

    const auto run_sim = [](bool parallel) {
        osc::WorkerPool::instance().set_enabled(parallel);
        LuaGuard g;
        SimState sim(g.L, nullptr);
        std::vector<osc::u16> heights(257 * 257, 1000);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.build_spatial_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.add_army("ARMY_3", "ARMY_3");
        sim.set_alliance(0, 2, osc::sim::Alliance::Ally);
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");

        std::vector<Unit*> shooters;
        shooters.reserve(180);
        for (int i = 0; i < 180; ++i) {
            const int row = i / 18;
            const f32 x = 20.0f + static_cast<f32>(i % 18) * 12.0f;
            const f32 z = 20.0f + static_cast<f32>(row) * 18.0f;
            Unit* u = unit(sim, 0, x, z);
            auto w0 = std::make_unique<Weapon>();
            w0->weapon_index = 0;
            w0->max_range = 32.0f;
            w0->damage = 10.0f;
            w0->fire_clock = 100000;
            w0->target_check_period = 2;
            w0->always_recheck_target = (i % 3 == 0);
            w0->target_priorities = {osc::sim::parse_category_list("COMMAND"),
                                     osc::sim::parse_category_list("ALLUNITS")};
            u->add_weapon(std::move(w0));

            auto w1 = std::make_unique<Weapon>();
            w1->weapon_index = 1;
            w1->max_range = 28.0f;
            w1->damage = 5.0f;
            w1->fire_clock = 100000;
            w1->target_check_period = 2;
            w1->prefers_primary_weapon_target = (i % 2 == 0);
            w1->stop_on_primary_weapon_busy = (i % 5 == 0);
            w1->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
            u->add_weapon(std::move(w1));
            shooters.push_back(u);
        }

        // Friendly decoys (army 2) and varied enemies (army 1).
        for (int i = 0; i < 40; ++i) {
            const int row = i / 10;
            unit(sim, 2, 24.0f + static_cast<f32>(i % 10) * 20.0f,
                 22.0f + static_cast<f32>(row) * 40.0f);
        }
        for (int i = 0; i < 180; ++i) {
            const int row = i / 18;
            const f32 x = 25.0f + static_cast<f32>(i % 18) * 12.0f;
            const f32 z = 24.0f + static_cast<f32>(row) * 18.0f;
            Unit* e = unit(sim, 1, x, z);
            if (i % 7 == 0) e->add_category("COMMAND");
            if (i % 11 == 0) e->add_category("BENIGN");
            if (i % 13 == 0) e->set_do_not_target(true);
            if (i % 17 == 0) e->set_cloaked(true);
        }
        sim.entity_registry().advance_coords();

        RunResult out;
        for (int t = 0; t < 10; ++t) {
            sim.tick();
            out.checksums.push_back(sim.beat_checksum().total());
        }
        for (const Unit* u : shooters) {
            for (const auto& w : u->weapons()) {
                out.targets.push_back(w->target_entity_id);
            }
        }
        return out;
    };

    const RunResult serial = run_sim(false);
    const RunResult parallel = run_sim(true);
    CHECK(parallel.checksums == serial.checksums);
    CHECK(parallel.targets == serial.targets);
    // Verify units actually acquired targets during the run.
    const bool any_acquired =
        std::any_of(parallel.targets.begin(), parallel.targets.end(),
                    [](osc::sim::EntityId id) { return static_cast<bool>(id); });
    CHECK(any_acquired);
}

TEST_CASE("Speculative parallel weapon targeting falls back cleanly when Lua mutates world state",
          "[weapon][targets][pool]") {
    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;

    struct MutateCtx {
        Unit* victim = nullptr;
        Unit* runner = nullptr;
        int callbacks = 0;
    };

    const auto run_sim = [](bool parallel) {
        osc::WorkerPool::instance().set_enabled(parallel);
        LuaGuard g;
        SimState sim(g.L, nullptr);
        std::vector<osc::u16> heights(257 * 257, 1000);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.build_spatial_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");

        std::vector<Unit*> shooters;
        std::vector<Unit*> enemies;
        for (int i = 0; i < 180; ++i) {
            const int row = i / 18;
            const f32 x = 20.0f + static_cast<f32>(i % 18) * 12.0f;
            const f32 z = 20.0f + static_cast<f32>(row) * 18.0f;
            Unit* s = unit(sim, 0, x, z);
            auto w = std::make_unique<Weapon>();
            w->max_range = 25.0f;
            w->damage = 10.0f;
            w->fire_clock = 100000;
            w->target_check_period = 1;
            w->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
            s->add_weapon(std::move(w));
            shooters.push_back(s);

            Unit* e = unit(sim, 1, x + 5.0f, z);
            enemies.push_back(e);
        }

        // Attach a Lua OnGotTarget script to shooter #10 that mutates enemies #11 and #12 mid-tick.
        MutateCtx mctx{enemies[11], enemies[12], 0};
        lua_pushlightuserdata(g.L, &mctx);
        lua_pushcclosure(
            g.L,
            [](lua_State* L) -> int {
                auto* ctx = static_cast<MutateCtx*>(lua_touserdata(L, lua_upvalueindex(1)));
                ++ctx->callbacks;
                if (ctx->victim) ctx->victim->set_do_not_target(true);
                if (ctx->runner) ctx->runner->begin_dying();
                return 0;
            },
            1);
        lua_newtable(g.L);
        lua_pushstring(g.L, "OnGotTarget");
        lua_pushvalue(g.L, -3);
        lua_rawset(g.L, -3);
        const int weapon_ref = luaL_ref(g.L, LUA_REGISTRYINDEX);
        lua_pop(g.L, 1);

        Weapon* scripted = shooters[10]->weapons()[0].get();
        scripted->script_class = true;
        scripted->lua_table_ref = weapon_ref;

        sim.entity_registry().advance_coords();
        sim.tick();

        std::vector<osc::sim::EntityId> targets;
        targets.reserve(shooters.size());
        for (const Unit* s : shooters) {
            targets.push_back(s->weapons()[0]->target_entity_id);
        }
        return std::tuple{mctx.callbacks, sim.beat_checksum().total(), enemies[11]->entity_id(),
                          enemies[12]->entity_id(), std::move(targets)};
    };

    const auto [serial_cb, serial_csum, s_e11, s_e12, serial_targets] = run_sim(false);
    const auto [par_cb, par_csum, p_e11, p_e12, par_targets] = run_sim(true);
    CHECK(serial_cb == 1);
    CHECK(par_cb == serial_cb);
    CHECK(par_csum == serial_csum);
    CHECK(par_targets == serial_targets);
    // Enemy #11 became do_not_target and enemy #12 warped away during shooter #10's OnGotTarget,
    // so shooters #11 and #12 must not pick them (proving mutation_epoch triggered serial
    // fallback).
    CHECK(p_e11 == s_e11);
    CHECK(p_e12 == s_e12);
    CHECK(par_targets[11] != p_e11);
    CHECK(par_targets[12] != p_e12);
}

TEST_CASE("A repeated look-ahead of weapons ready to fire matches serial",
          "[weapon][targets][pool]") {
    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;
    osc::WorkerPool::instance().set_enabled(true);

    const auto fired = [](bool serial) {
        LuaGuard g;
        SimState sim(g.L, nullptr);
        sim.set_force_serial_weapons(serial);
        std::vector<osc::u16> heights(257 * 257, 1000);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.build_spatial_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");

        // Every weapon fires at an enemy it has. The first one's script kills the last one's
        // enemy, and the weapons left are looked up again once 16 have changed nothing.
        constexpr int kGuns = 180;
        std::vector<int> shots(kGuns, 0);
        struct Shot {
            int* count;
            Unit* kills;
        };
        std::vector<Shot> scripts;
        scripts.reserve(kGuns);
        std::vector<Unit*> enemies;
        std::vector<Weapon*> guns;
        for (int i = 0; i < kGuns; ++i) {
            const int row = i / 18;
            const f32 x = 20.0f + static_cast<f32>(i % 18) * 12.0f;
            const f32 z = 20.0f + static_cast<f32>(row) * 18.0f;
            Unit* u = unit(sim, 0, x, z);
            enemies.push_back(unit(sim, 1, x + 5.0f, z));
            auto w = std::make_unique<Weapon>();
            w->max_range = 8.0f;
            w->damage = 1.0f;
            w->fire_clock = 1;
            w->target_check_clock = 100000;
            w->target_check_period = 100000;
            w->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
            w->target_entity_id = enemies.back()->entity_id();
            guns.push_back(w.get());
            u->add_weapon(std::move(w));
        }
        for (int i = 0; i < kGuns; ++i) {
            const auto n = static_cast<size_t>(i);
            scripts.push_back({&shots[n], i == 0 ? enemies.back() : nullptr});
            lua_newtable(g.L);
            lua_pushstring(g.L, "OnFire");
            lua_pushlightuserdata(g.L, &scripts.back());
            lua_pushcclosure(
                g.L,
                [](lua_State* L) -> int {
                    const auto* s = static_cast<Shot*>(lua_touserdata(L, lua_upvalueindex(1)));
                    ++*s->count;
                    if (s->kills) {
                        s->kills->begin_dying();
                    }
                    return 0;
                },
                1);
            lua_rawset(g.L, -3);
            guns[n]->lua_table_ref = luaL_ref(g.L, LUA_REGISTRYINDEX);
            guns[n]->script_class = true;
        }
        sim.entity_registry().advance_coords();
        sim.tick();
        return shots;
    };

    const std::vector<int> serial = fired(true);
    CHECK(serial.front() == 1);
    CHECK(serial[serial.size() - 2] == 1);
    CHECK(serial.back() == 0);
    CHECK(fired(false) == serial);
}

TEST_CASE("S1 speculative parallel weapon commit matches forced-serial across query_digest, "
          "one-way alliance, and non-world Lua callbacks",
          "[weapon][targets][pool][wave6]") {
    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;
    osc::WorkerPool::instance().set_enabled(true);

    struct MutateCtx {
        SimState* sim = nullptr;
        Weapon* range_shrunk_weapon = nullptr;
        Unit* cloaked_enemy = nullptr;
        int calls = 0;
        int harmless_calls = 0;
    };

    const auto run_sim = [](bool force_serial) {
        LuaGuard g;
        SimState sim(g.L, nullptr);
        sim.set_force_serial_weapons(force_serial);
        std::vector<osc::u16> heights(257 * 257, 1000);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.build_spatial_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.add_army("ARMY_3", "ARMY_3");
        // Army 2 starts neutral to Army 0; callback will flip one-way to Enemy.
        sim.set_alliance(0, 2, osc::sim::Alliance::Neutral);
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");

        std::vector<Unit*> shooters;
        std::vector<Unit*> enemies;
        for (int i = 0; i < 64; ++i) {
            const int row = i / 8;
            const f32 x = 24.0f + static_cast<f32>(i % 8) * 24.0f;
            const f32 z = 24.0f + static_cast<f32>(row) * 24.0f;
            Unit* s = unit(sim, 0, x, z);
            auto w = std::make_unique<Weapon>();
            w->max_range = 18.0f;
            w->damage = 10.0f;
            w->fire_clock = 100000;
            w->target_check_period = 1;
            w->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
            s->add_weapon(std::move(w));
            shooters.push_back(s);

            // Half are army 1 enemies, last 8 also have a closer army 2 (initially neutral) unit.
            Unit* e = unit(sim, 1, x + 12.0f, z);
            enemies.push_back(e);
            if (i >= 56) {
                unit(sim, 2, x + 4.0f, z);
            }
        }

        // Harmless OnGotTarget callback on shooter #5: must NOT bump target_world_epoch_.
        MutateCtx ctx{&sim, shooters[12]->weapons()[0].get(), enemies[14], 0, 0};
        const auto make_weapon_table = [&](lua_CFunction fn) {
            lua_pushlightuserdata(g.L, &ctx);
            lua_pushcclosure(g.L, fn, 1);
            lua_newtable(g.L);
            lua_pushstring(g.L, "OnGotTarget");
            lua_pushvalue(g.L, -3);
            lua_rawset(g.L, -3);
            const int ref = luaL_ref(g.L, LUA_REGISTRYINDEX);
            lua_pop(g.L, 1);
            return ref;
        };

        const int harmless_ref = make_weapon_table([](lua_State* L) -> int {
            auto* c = static_cast<MutateCtx*>(lua_touserdata(L, lua_upvalueindex(1)));
            ++c->harmless_calls;
            return 0;
        });
        shooters[5]->weapons()[0]->script_class = true;
        shooters[5]->weapons()[0]->lua_table_ref = harmless_ref;

        // Mutating OnGotTarget on shooter #10: shrinks shooter #12's max_range directly
        // (tests Weapon::query_digest()), cloaks enemy #14, and flips Army 0 -> Army 2 one-way
        // directly on ArmyBrain (tests alliance_digest()).
        const int mut_ref = make_weapon_table([](lua_State* L) -> int {
            auto* c = static_cast<MutateCtx*>(lua_touserdata(L, lua_upvalueindex(1)));
            ++c->calls;
            if (c->range_shrunk_weapon) c->range_shrunk_weapon->max_range = 2.0f;
            if (c->cloaked_enemy) c->cloaked_enemy->set_do_not_target(true);
            if (c->sim) {
                if (auto* b = c->sim->get_army(0)) {
                    b->set_alliance(2, osc::sim::Alliance::Enemy);
                }
            }
            return 0;
        });
        shooters[10]->weapons()[0]->script_class = true;
        shooters[10]->weapons()[0]->lua_table_ref = mut_ref;

        sim.entity_registry().advance_coords();
        sim.tick();

        std::vector<osc::sim::EntityId> targets;
        targets.reserve(shooters.size());
        for (const Unit* s : shooters) {
            targets.push_back(s->weapons()[0]->target_entity_id);
        }
        return std::tuple{ctx.harmless_calls, ctx.calls, sim.beat_checksum().total(),
                          std::move(targets)};
    };

    const auto [s_harmless, s_mut, s_csum, s_targets] = run_sim(true);
    const auto [p_harmless, p_mut, p_csum, p_targets] = run_sim(false);
    CHECK(s_harmless == 1);
    CHECK(s_mut == 1);
    CHECK(p_harmless == s_harmless);
    CHECK(p_mut == s_mut);
    CHECK(p_csum == s_csum);
    CHECK(p_targets == s_targets);
    // Shooter #12 had max_range shrunk to 2.0 mid-tick -> must have no target.
    CHECK_FALSE(p_targets[12]);
    // Shooter #14's enemy became do_not_target mid-tick -> must not target enemy #14.
    CHECK(p_targets[14] == s_targets[14]);
}

TEST_CASE(
    "What a weapon's script does to its unit counts for the unit's next weapon the same tick, "
    "with the worker pool and without it",
    "[weapon][targets][pool]") {
    struct Case {
        const char* name;
        bool at_missiles;
        void (*before)(Unit&, Weapon&);
        void (*script)(Unit&);
        bool acts;
    };
    const Case c = GENERATE(
        Case{"nothing", false, nullptr, [](Unit&) {}, true},
        Case{"busy", false, nullptr, [](Unit& u) { u.set_busy(true); }, false},
        Case{"busy no more", false, [](Unit& u, Weapon&) { u.set_busy(true); },
             [](Unit& u) { u.set_busy(false); }, true},
        Case{"stunned", false, nullptr, [](Unit& u) { u.set_stunned(5.0); }, false},
        Case{"stunned no more", false, [](Unit& u, Weapon&) { u.set_stunned(5.0); },
             [](Unit& u) { u.set_stunned(0.0); }, true},
        Case{"Immobile no more", false,
             [](Unit& u, Weapon&) {
                 u.set_need_unpack(true);
                 u.set_immobile(true);
             },
             [](Unit& u) { u.set_immobile(false); }, false},
        Case{"under way", false,
             [](Unit& u, Weapon& w) {
                 osc::sim::AirCombatRules air;
                 air.winged = true;
                 u.set_air_combat_rules(air);
                 u.set_max_airspeed(10.0f);
                 w.auto_initiate_attack_command = true;
             },
             [](Unit& u) { u.set_speed_mult(0.0f); }, true},
        Case{"nothing, at missiles", true, nullptr, [](Unit&) {}, true},
        Case{"busy, at missiles", true, nullptr, [](Unit& u) { u.set_busy(true); }, false},
        Case{"its last missile gone", true,
             [](Unit& u, Weapon& w) {
                 w.counted_projectile = true;
                 u.give_tactical_silo_ammo(1);
             },
             [](Unit& u) { u.remove_tactical_silo_ammo(1); }, false},
        Case{"its first missile given", true, [](Unit&, Weapon& w) { w.counted_projectile = true; },
             [](Unit& u) { u.give_tactical_silo_ammo(1); }, true});
    const bool serial = GENERATE(true, false);
    CAPTURE(c.name, serial);

    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;
    osc::WorkerPool::instance().set_enabled(true);

    LuaGuard g;
    SimState sim(g.L, nullptr);
    sim.set_force_serial_weapons(serial);
    std::vector<osc::u16> heights(257 * 257, 1000);
    osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    sim.build_pathfinding_grid();
    sim.build_spatial_grid();
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");
    sim.set_fog_of_war("none");
    sim.set_victory_condition("sandbox");

    struct Hook {
        Unit* unit;
        void (*script)(Unit&);
    };
    constexpr int kUnits = 40;
    std::vector<Hook> hooks;
    hooks.reserve(kUnits);
    std::vector<Weapon*> seconds;
    const auto scripted = [&](Weapon& w, Hook* hook) {
        lua_newtable(g.L);
        if (hook) {
            lua_pushstring(g.L, "OnGotTarget");
            lua_pushlightuserdata(g.L, hook);
            lua_pushcclosure(
                g.L,
                [](lua_State* L) -> int {
                    const auto* h = static_cast<Hook*>(lua_touserdata(L, lua_upvalueindex(1)));
                    h->script(*h->unit);
                    return 0;
                },
                1);
            lua_rawset(g.L, -3);
        }
        w.lua_table_ref = luaL_ref(g.L, LUA_REGISTRYINDEX);
        w.script_class = true;
    };
    for (int i = 0; i < kUnits; ++i) {
        const int row = i / 8;
        const f32 x = 24.0f + static_cast<f32>(i % 8) * 28.0f;
        const f32 z = 24.0f + static_cast<f32>(row) * 28.0f;
        Unit* u = unit(sim, 0, x, z);
        Unit* enemy = unit(sim, 1, x + 10.0f, z);
        hooks.push_back({u, c.script});
        for (int n = 0; n < 2; ++n) {
            auto w = std::make_unique<Weapon>();
            w->max_range = 12.0f;
            w->damage = 1.0f;
            w->fire_clock = n == 0 ? 100000 : 1;
            w->target_check_period = 100000;
            w->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
            u->add_weapon(std::move(w));
        }
        Weapon& first = *u->weapons()[0];
        Weapon& second = *u->weapons()[1];
        scripted(first, &hooks.back());
        if (c.at_missiles) {
            second.targets_projectiles = true;
            auto p = std::make_unique<osc::sim::Projectile>();
            p->set_army(1);
            p->set_position({x, 30.0f, z + 5.0f});
            p->lifetime_end = 1000000;
            p->collide_entity = false;
            p->collide_surface = false;
            auto info = std::make_shared<osc::sim::ProjectileBlueprintInfo>();
            info->desired_shooter_cap = 3;
            p->set_blueprint_info(std::move(info));
            sim.entity_registry().register_entity(std::move(p));
        } else {
            scripted(second, nullptr);
            second.target_entity_id = enemy->entity_id();
            second.target_check_clock = 100000;
        }
        if (c.before) {
            c.before(*u, second);
        }
        seconds.push_back(&second);
    }

    sim.entity_registry().advance_coords();
    sim.tick();

    int acted = 0;
    for (const Weapon* w : seconds) {
        if (c.at_missiles ? static_cast<bool>(w->target_entity_id) : w->shots_at_target > 0) {
            ++acted;
        }
    }
    CHECK(acted == (c.acts ? kUnits : 0));
}
