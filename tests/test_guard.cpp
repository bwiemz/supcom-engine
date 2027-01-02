// A guard takes on enemies near it and goes home after, as Moho's
// CUnitGuardTask does; its fights, and a patrol's, are leashed at
// AI.GuardReturnRadius (CAcquireTargetTask::CheckTargetGuardExempt). See
// docs/plans/2026-10-05-guard-engagement-design.md.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/footprint.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/manipulator.hpp"
#include "sim/prepare_move.hpp"
#include "sim/prop.hpp"
#include "sim/shield.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_state.hpp"
#include "sim/steering.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "sim/work_range.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using osc::f32;
using osc::sim::CommandType;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::test::tick_until;

namespace {

void run_lua(lua_State* L, const char* code) {
    REQUIRE(luaL_loadbuffer(L, code, std::strlen(code), "c") == 0);
    REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
}

struct LuaGuard {
    lua_State* L = lua_open();
    LuaGuard() { run_lua(L, "__blueprints = { tank = { Economy = { BuildTime = 100000 } } }"); }
    ~LuaGuard() { lua_close(L); }
    LuaGuard(const LuaGuard&) = delete;
    LuaGuard& operator=(const LuaGuard&) = delete;
};

void flat(SimState& sim, f32 height = 0.0f) {
    std::vector<osc::u16> heights(129 * 129, static_cast<osc::u16>(height * 128.0f));
    osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    sim.build_pathfinding_grid();
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");
    sim.set_fog_of_war("none");
    sim.set_victory_condition("sandbox");
}

Unit* walker(SimState& sim, int army, f32 x, f32 z, f32 speed = 5.0f) {
    auto u = std::make_unique<Unit>();
    u->set_army(army);
    u->set_max_speed(speed);
    u->set_position({x, 0.0f, z});
    u->set_max_health(100.0f);
    u->set_health(100.0f);
    Unit::Drive drive;
    drive.max_accel = 50.0f;
    u->set_drive(drive);
    auto* raw = u.get();
    sim.entity_registry().register_entity(std::move(u));
    return raw;
}

void stands_on_land(Unit& u) {
    osc::blueprints::UnitFootprints footprints;
    footprints.main.size_x = 1;
    footprints.main.size_z = 1;
    footprints.main.caps = osc::blueprints::occupancy::kLand;
    u.set_footprint_size(1.0f, 1.0f);
    u.set_footprints(footprints);
}

/// A walker with a gun of range 5 (no damage: what it shoots at lives).
Unit* armed(SimState& sim, int army, f32 x, f32 z) {
    Unit* u = walker(sim, army, x, z);
    u->set_motion_type("RULEUMT_Land");
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 5.0f;
    u->add_weapon(std::move(gun));
    u->set_guard_scan_radius(20.0f);
    return u;
}

Unit* still(SimState& sim, int army, f32 x, f32 z) {
    return walker(sim, army, x, z, 0.0f);
}

UnitCommand guard(const Unit* of, osc::u32 id, osc::sim::Vector3 point = {}) {
    UnitCommand c;
    c.type = CommandType::Guard;
    c.target_id = of ? of->entity_id() : osc::sim::EntityId();
    c.target_pos = of ? of->position() : point;
    c.command_id = id;
    return c;
}

/// The fight a guard broke off for, at the head of its queue, or null.
const UnitCommand* fight(const Unit& u) {
    const auto& q = u.command_queue();
    return !q.empty() && q.front().from_guard && q.front().type == CommandType::Attack ? &q.front()
                                                                                       : nullptr;
}

f32 dist(const Unit& a, const Unit& b) {
    return std::hypot(a.position().x - b.position().x, a.position().z - b.position().z);
}

} // namespace

TEST_CASE("A guard takes on an enemy within its GuardScanRadius of itself, not one beyond",
          "[guard]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = still(sim, 0, 50.0f, 50.0f);
    Unit* tank = armed(sim, 0, 55.0f, 50.0f);
    Unit* far = still(sim, 1, 80.0f, 50.0f); // 25 from the tank
    tank->push_command(guard(ward, 7), true);
    for (int t = 0; t < 30; ++t) sim.tick();
    CHECK(fight(*tank) == nullptr);

    Unit* near = still(sim, 1, 70.0f, 55.0f); // 15.8 from the tank
    tick_until([&] { sim.tick(); }, "the guard takes on the near enemy", 20,
               [&] { return fight(*tank) != nullptr; });
    const UnitCommand* f = fight(*tank);
    CHECK(f->target_id == near->entity_id());
    CHECK(f->command_id == 7);
    CHECK(f->leash_anchor_id == ward->entity_id());
    // Fighting, it still guards.
    CHECK(tank->guarded_unit_id() == ward->entity_id());
    CHECK(tank->guard_order() != nullptr);
    (void)far;
}

TEST_CASE("Back from its fight, a guard goes home before it looks about again", "[guard]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = still(sim, 0, 30.0f, 50.0f);
    Unit* tank = armed(sim, 0, 35.0f, 50.0f);
    Unit* enemy = still(sim, 1, 50.0f, 50.0f);
    tank->push_command(guard(ward, 1), true);
    tick_until([&] { sim.tick(); }, "the guard takes on the enemy", 20,
               [&] { return fight(*tank) != nullptr; });
    tick_until([&] { sim.tick(); }, "the guard is up to the enemy, in range", 120,
               [&] { return dist(*tank, *enemy) <= 5.5f; });

    // Its target gone, the guard is back at the head, on its way home; a new
    // enemy within its scan of where it stands, but not home, waits.
    sim.entity_registry().unregister_entity(enemy->entity_id());
    Unit* other = still(sim, 1, 62.0f, 50.0f);
    sim.tick();
    REQUIRE(!tank->command_queue().empty());
    CHECK(tank->command_queue().front().type == CommandType::Guard);
    CHECK(tank->command_queue().front().guard_returning);
    tick_until(
        [&] {
            sim.tick();
            CHECK(fight(*tank) == nullptr);
        },
        "the guard is home", 200, [&] { return !tank->command_queue().front().guard_returning; });
    CHECK(dist(*tank, *ward) <= 10.5f); // its footprint (0) and half its scan
    CHECK(dist(*tank, *other) > 20.0f); // home, the other is out of its scan
}

TEST_CASE("A guard's ward moved while the guard fights moves, before its tick too",
          "[guard][order_edit]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = still(sim, 0, 50.0f, 50.0f);
    Unit* other = still(sim, 0, 40.0f, 40.0f);
    Unit* tank = armed(sim, 0, 55.0f, 50.0f);
    still(sim, 1, 70.0f, 55.0f);
    tank->push_command(guard(ward, 7), true);
    tick_until([&] { sim.tick(); }, "the guard takes on the enemy", 20,
               [&] { return fight(*tank) != nullptr; });
    osc::sim::SimCallbackEntry cb;
    cb.func_name = osc::sim::kSetCommandTargetCallback;
    cb.args["Command"] = 7.0;
    cb.args["Target"] = static_cast<double>(other->entity_id().key());
    cb.unit_ids = {tank->entity_id()};
    sim.submit_callback(cb);
    const auto pending = sim.queues_with_pending();
    REQUIRE(pending.count(tank->entity_id()) == 1);
    const auto& orders = pending.at(tank->entity_id()).orders;
    REQUIRE(orders.size() == 2);
    CHECK(orders[1].target_id == other->entity_id());
    sim.tick();
    CHECK(tank->guarded_unit_id() == other->entity_id());
}

TEST_CASE("A guard's fight ends at GuardReturnRadius from what it guards, once it has been in "
          "range",
          "[guard]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = still(sim, 0, 10.0f, 50.0f);
    Unit* tank = armed(sim, 0, 15.0f, 50.0f);
    tank->set_guard_return_radius(30.0f);
    // It reaches the runner (9 off, slower) well within the leash, then
    // follows it out until it is 30 from what it guards.
    Unit* runner = walker(sim, 1, 24.0f, 50.0f, 3.0f);
    UnitCommand away;
    away.type = CommandType::Move;
    away.target_pos = {120.0f, 0.0f, 50.0f};
    away.command_id = 2;
    runner->push_command(away, true);
    tank->push_command(guard(ward, 1), true);
    bool armed_once = false;
    f32 farthest = 0;
    tick_until(
        [&] {
            sim.tick();
            farthest = std::max(farthest, dist(*tank, *ward));
            if (const UnitCommand* f = fight(*tank)) {
                armed_once = armed_once || f->leash_armed;
            }
        },
        "the fight ends at the leash", 400, [&] { return armed_once && !fight(*tank); });
    CHECK(farthest <= 32.0f);                         // GRR 30, and its stop and turn
    CHECK(runner->position().x > tank->position().x); // it got away
    // It goes home, and lets the runner go (beyond its scan).
    tick_until([&] { sim.tick(); }, "the guard is home", 400,
               [&] { return dist(*tank, *ward) <= 10.5f; });
    CHECK(fight(*tank) == nullptr);
}

TEST_CASE("An engineer guarding an engineer helps, and takes on no enemies", "[guard]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = still(sim, 0, 50.0f, 50.0f);
    ward->add_category("ENGINEER");
    Unit* acu = armed(sim, 0, 55.0f, 50.0f);
    acu->add_category("ENGINEER");
    still(sim, 1, 65.0f, 50.0f);
    acu->push_command(guard(ward, 1), true);
    for (int t = 0; t < 60; ++t) {
        sim.tick();
        CHECK(fight(*acu) == nullptr);
    }

    // Guarding a tank, the same engineer does.
    Unit* tank = still(sim, 0, 55.0f, 45.0f);
    acu->push_command(guard(tank, 2), true);
    tick_until([&] { sim.tick(); }, "the engineer guarding a tank takes on the enemy", 20,
               [&] { return fight(*acu) != nullptr; });
}

TEST_CASE("A guard of a point goes there and takes on enemies near it", "[guard]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* tank = armed(sim, 0, 10.0f, 10.0f);
    Unit* enemy = still(sim, 1, 70.0f, 60.0f);
    tank->push_command(guard(nullptr, 1, {60.0f, 0.0f, 60.0f}), true);
    tick_until([&] { sim.tick(); }, "the guard takes on the enemy near its point", 300,
               [&] { return fight(*tank) != nullptr; });
    const UnitCommand* f = fight(*tank);
    CHECK(f->target_id == enemy->entity_id());
    CHECK_FALSE(f->leash_anchor_id);
    CHECK(f->leash_anchor_pos.x == 60.0f);
    CHECK(f->leash_anchor_pos.z == 60.0f);
    CHECK_FALSE(tank->guarded_unit_id());
    CHECK(tank->guard_order() != nullptr);

    sim.entity_registry().unregister_entity(enemy->entity_id());
    tick_until(
        [&] { sim.tick(); }, "the guard is back at its point", 400,
        [&] { return std::hypot(tank->position().x - 60.0f, tank->position().z - 60.0f) <= 2.5f; });
    REQUIRE(!tank->command_queue().empty());
    CHECK(tank->command_queue().front().type == CommandType::Guard);
}

TEST_CASE("A guard leaves alone what its own queue captures", "[guard]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = still(sim, 0, 50.0f, 50.0f);
    Unit* tank = armed(sim, 0, 55.0f, 50.0f);
    Unit* prize = still(sim, 1, 65.0f, 50.0f);
    tank->push_command(guard(ward, 1), true);
    UnitCommand capture;
    capture.type = CommandType::Capture;
    capture.target_id = prize->entity_id();
    capture.target_pos = prize->position();
    capture.command_id = 2;
    tank->push_command(capture, false);
    for (int t = 0; t < 60; ++t) {
        sim.tick();
        CHECK(fight(*tank) == nullptr);
    }
    tank->push_command(guard(ward, 3), true);
    tick_until([&] { sim.tick(); }, "with no capture queued, the guard takes on the prize", 20,
               [&] {
                   const UnitCommand* f = fight(*tank);
                   return f && f->target_id == prize->entity_id();
               });
}

namespace {

int lua_ref_of(lua_State* L, const char* source) {
    const std::string code = std::string("return ") + source;
    REQUIRE(luaL_loadbuffer(L, code.c_str(), code.size(), "t") == 0);
    REQUIRE(lua_pcall(L, 0, 1, 0) == 0);
    return luaL_ref(L, LUA_REGISTRYINDEX);
}

} // namespace

TEST_CASE("Engineers assisting a shield generator regenerate its bubble while it is on",
          "[guard]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    run_lua(g.L, "on = true\n"
                 "__blueprints = { gen = { Economy = { BuildTime = 100 },"
                 " Defense = { Shield = { RegenAssistMult = 60 } } } }");
    Unit* gen = still(sim, 0, 50.0f, 50.0f);
    gen->set_unit_id("gen");
    gen->add_category("SHIELD");
    gen->set_lua_table_ref(lua_ref_of(g.L, "{ ShieldIsOn = function() return on end }"));
    auto bubble_owned = std::make_unique<osc::sim::Shield>();
    osc::sim::Shield* bubble = bubble_owned.get();
    bubble->set_army(0);
    bubble->set_max_health(9000.0f);
    bubble->set_health(1000.0f);
    sim.entity_registry().register_entity(std::move(bubble_owned));
    bubble->set_lua_table_ref(lua_ref_of(g.L, "{ RegenRate = 120 }"));
    gen->set_focus_entity_id(bubble->entity_id());

    Unit* eng = walker(sim, 0, 53.0f, 50.0f);
    stands_on_land(*eng);
    eng->add_category("ENGINEER");
    eng->add_category("REPAIR");
    eng->set_build_rate(5.0f);
    eng->set_max_build_distance(5.0f);
    eng->push_command(guard(gen, 1), true);
    tick_until(
        [&] { sim.tick(); }, "the engineer regenerates the bubble", 20,
        [&] { return eng->repair_target_id() == gen->entity_id() && bubble->health() > 1005.0f; });

    const f32 off_at = bubble->health();
    run_lua(g.L, "on = false");
    for (int t = 0; t < 10; ++t) {
        sim.tick();
    }
    CHECK_FALSE(eng->repair_target_id());
    CHECK(bubble->health() == off_at);

    run_lua(g.L, "on = true");
    gen->set_health(50.0f);
    tick_until([&] { sim.tick(); }, "the engineer repairs the generator again", 13,
               [&] { return eng->repair_target_id() == gen->entity_id(); });
    sim.tick();
    const f32 before = bubble->health();
    sim.tick();
    CHECK(std::abs(bubble->health() - before - 0.5f) < 1e-3f);
}

TEST_CASE("On FAF's data an engineer repairing a damaged shield generator leaves its bubble "
          "alone while it is off",
          "[guard]") {
    // FA-Binary-Patches hooks/ShieldRepairRegenFix.hook: Moho asks ShieldIsOn
    // only of an undamaged generator, so a damaged one's off bubble regains
    // health; FAF's exe always asks, and repairs only the hull
    for (const bool faf : {false, true}) {
        INFO("FAF's exe " << faf);
        LuaGuard g;
        SimState sim(g.L, nullptr);
        flat(sim);
        sim.set_faf_exe(faf);
        run_lua(g.L, "__blueprints = { gen = { Economy = { BuildTime = 100 },"
                     " Defense = { Shield = { RegenAssistMult = 60 } } } }");
        Unit* gen = still(sim, 0, 50.0f, 50.0f);
        gen->set_unit_id("gen");
        gen->add_category("SHIELD");
        gen->set_lua_table_ref(lua_ref_of(g.L, "{ ShieldIsOn = function() return false end }"));
        gen->set_health(50.0f);
        auto bubble_owned = std::make_unique<osc::sim::Shield>();
        osc::sim::Shield* bubble = bubble_owned.get();
        bubble->set_army(0);
        bubble->set_max_health(9000.0f);
        bubble->set_health(1000.0f);
        sim.entity_registry().register_entity(std::move(bubble_owned));
        bubble->set_lua_table_ref(lua_ref_of(g.L, "{ RegenRate = 120 }"));
        gen->set_focus_entity_id(bubble->entity_id());

        Unit* eng = walker(sim, 0, 53.0f, 50.0f);
        stands_on_land(*eng);
        eng->add_category("ENGINEER");
        eng->add_category("REPAIR");
        eng->set_build_rate(5.0f);
        eng->set_max_build_distance(5.0f);
        eng->push_command(guard(gen, 1), true);
        for (int t = 0; t < 10; ++t) {
            sim.tick();
        }
        CHECK(eng->repair_target_id() == gen->entity_id());
        CHECK(gen->health() > 50.0f);
        if (faf) {
            CHECK(bubble->health() == 1000.0f);
        } else {
            CHECK(bubble->health() > 1000.0f);
        }
    }
}

namespace {

struct ShieldAssist {
    LuaGuard g;
    SimState sim{g.L, nullptr};
    Unit* gen = nullptr;
    osc::sim::Shield* bubble = nullptr;
    Unit* eng = nullptr;
    double energy_a_tick;

    ShieldAssist(bool faf, double energy) : energy_a_tick(energy) {
        flat(sim);
        sim.set_faf_exe(faf);
        run_lua(g.L, "__blueprints = { gen = { Economy = { BuildTime = 100, BuildCostEnergy = 400"
                     " }, Defense = { Shield = { RegenAssistMult = 60 } } } }");
        gen = still(sim, 0, 50.0f, 50.0f);
        gen->set_unit_id("gen");
        gen->add_category("SHIELD");
        gen->set_lua_table_ref(lua_ref_of(g.L, "{ ShieldIsOn = function() return true end }"));
        auto bubble_owned = std::make_unique<osc::sim::Shield>();
        bubble = bubble_owned.get();
        bubble->set_army(0);
        bubble->set_max_health(9000.0f);
        bubble->set_health(1000.0f);
        sim.entity_registry().register_entity(std::move(bubble_owned));
        bubble->set_lua_table_ref(lua_ref_of(g.L, "{ RegenRate = 120 }"));
        gen->set_focus_entity_id(bubble->entity_id());

        eng = walker(sim, 0, 53.0f, 50.0f);
        stands_on_land(*eng);
        eng->add_category("ENGINEER");
        eng->add_category("REPAIR");
        eng->set_build_rate(5.0f);
        eng->set_max_build_distance(5.0f);
        eng->push_command(guard(gen, 1), true);
    }

    void tick() {
        sim.get_army(0)->set_stored_resources(0.0, energy_a_tick);
        sim.tick();
    }
};

} // namespace

TEST_CASE("An engineer granted nothing regenerates no shield generator's bubble", "[guard]") {
    for (const bool faf : {false, true}) {
        INFO("FAF's exe " << faf);
        ShieldAssist s(faf, 0.0);
        for (int t = 0; t < 10; ++t) {
            s.tick();
        }
        CHECK(s.eng->repair_target_id() == s.gen->entity_id());
        CHECK(s.eng->economy().resource_consumed == 0.0);
        CHECK(s.bubble->health() == 1000.0f);
    }
}

TEST_CASE("On FAF's data an engineer regenerates a shield generator's bubble at the share of its "
          "request granted",
          "[guard]") {
    for (const bool faf : {false, true}) {
        INFO("FAF's exe " << faf);
        ShieldAssist s(faf, 0.5);
        for (int t = 0; t < 10; ++t) {
            s.tick();
        }
        CHECK(s.eng->repair_target_id() == s.gen->entity_id());
        CHECK(std::abs(s.eng->economy().resource_consumed - 0.25) < 1e-6);
        const f32 before = s.bubble->health();
        s.tick();
        CHECK(std::abs(s.bubble->health() - before - (faf ? 0.25f : 1.0f)) < 1e-4f);
    }
}

namespace {

struct FactoryAtWork {
    Unit* factory;
    Unit* unit;
};

Unit* build_unit(SimState& sim, Unit& factory, f32 x, f32 z) {
    Unit* unit = still(sim, 0, x, z);
    unit->set_is_being_built(true);
    unit->set_fraction_complete(0.1f);
    unit->set_health(0.1f * unit->max_health());
    unit->set_unit_id("tank");
    unit->set_creator_id(factory.entity_id());
    factory.set_build_target_id(unit->entity_id());
    return unit;
}

/// A T1 land factory's shape (ueb0101): its skirt [x - 4, x + 4] by [z - 4, z + 4].
Unit* idle_factory(SimState& sim, f32 x, f32 z) {
    Unit* factory = still(sim, 0, x, z);
    factory->add_category("FACTORY");
    factory->set_footprint_size(5.0f, 5.0f);
    factory->set_skirt(8.0f, 8.0f, -1.5f, -1.5f);
    factory->set_build_time(100000.0);
    return factory;
}

FactoryAtWork factory_at_work(SimState& sim, f32 x, f32 z, f32 unit_x, f32 unit_z) {
    Unit* factory = idle_factory(sim, x, z);
    return {factory, build_unit(sim, *factory, unit_x, unit_z)};
}

Unit* engineer_of(SimState& sim, f32 x, f32 z) {
    Unit* eng = walker(sim, 0, x, z, 1.9f);
    stands_on_land(*eng);
    eng->add_category("ENGINEER");
    eng->add_category("REPAIR");
    eng->set_build_rate(5.0f);
    eng->set_max_build_distance(5.0f);
    return eng;
}

/// A T1 power generator's shape (ueb1101): its skirt [x - 1, x + 1] by [z - 1, z + 1].
Unit* generator(SimState& sim, f32 x, f32 z) {
    Unit* pgen = still(sim, 0, x, z);
    pgen->add_category("STRUCTURE");
    pgen->set_footprint_size(1.0f, 1.0f);
    pgen->set_skirt(2.0f, 2.0f, -0.5f, -0.5f);
    return pgen;
}

bool heads_for(const Unit& u, f32 x, f32 z) {
    const osc::sim::Vector3& goal = u.navigator().goal();
    return u.navigator().busy() && goal.x == x && goal.z == z;
}

void stands_at(SimState& sim, f32 x, f32 z) {
    still(sim, 0, x, z)
        ->set_collision_shape(
            {osc::sim::CollisionShapeType::BOX, 0.0f, 0.5f, 0.0f, 0.5f, 0.5f, 0.5f});
}

} // namespace

TEST_CASE("A sacrifice walks to the place clear of its recipient's skirt, the skirt from the "
          "footprint's corner rounded to a cell, as Moho's",
          "[guard][sacrifice]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* pgen = still(sim, 0, 30.0f, 30.0f);
    pgen->add_category("STRUCTURE");
    pgen->set_footprint_size(1.0f, 1.0f);
    pgen->set_skirt(2.0f, 2.0f, -0.5f, -0.5f);
    pgen->set_health(50.0f);
    Unit* eng = engineer_of(sim, 20.5f, 30.5f);
    const auto clear_of = [&](osc::sim::MoveExclusion skirt) {
        osc::sim::Vector3 place = pgen->position();
        REQUIRE(osc::sim::prepare_move(*eng, *sim.terrain(), sim.occupancy(), sim.move_bounds(0),
                                       place, 1, &skirt));
        return place;
    };
    const osc::sim::Vector3 rounded = clear_of({29.5f, 29.5f, 31.5f, 31.5f});
    const osc::sim::Vector3 as_fell = clear_of({29.0f, 29.0f, 31.0f, 31.0f});
    REQUIRE((rounded.x != as_fell.x || rounded.z != as_fell.z));
    UnitCommand sacrifice;
    sacrifice.type = CommandType::Sacrifice;
    sacrifice.target_id = pgen->entity_id();
    sacrifice.target_pos = pgen->position();
    eng->push_command(sacrifice, true);

    sim.tick();
    REQUIRE(eng->is_moving());
    CHECK(eng->navigator().goal().x == rounded.x);
    CHECK(eng->navigator().goal().z == rounded.z);
}

TEST_CASE("A guarding engineer walks up to an idle factory at once, to the nearest place two cells "
          "apart clear of its skirt",
          "[guard][assist]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* factory = idle_factory(sim, 60.5f, 50.5f);
    struct Case {
        const char* what;
        f32 x, z;
        f32 place_x, place_z;
    };
    const Case c = GENERATE(Case{"within twice its reach", 52.2f, 53.1f, 54.5f, 52.5f},
                            Case{"beyond it", 77.5f, 55.7f, 66.5f, 56.5f});
    CAPTURE(c.what);
    Unit* eng = engineer_of(sim, c.x, c.z);
    eng->push_command(guard(factory, 1), true);

    sim.tick();
    REQUIRE(eng->is_moving());
    CHECK(eng->navigator().goal().x == c.place_x);
    CHECK(eng->navigator().goal().z == c.place_z);
    tick_until([&] { sim.tick(); }, "the engineer arrives", 240, [&] { return !eng->is_moving(); });
    CHECK(std::hypot(eng->position().x - c.place_x, eng->position().z - c.place_z) < 0.5f);
    for (int t = 0; t < 30; ++t) {
        sim.tick();
        REQUIRE_FALSE(eng->is_moving());
        REQUIRE_FALSE(eng->is_building());
    }
}

TEST_CASE("A guarding engineer walks up to a factory, or to the reclaim it is handed, by a move "
          "task; it follows its ward without one",
          "[guard][steering]") {
    const std::string work = GENERATE("factory", "reclaim", "follow");
    CAPTURE(work);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    const Unit* const standing = still(sim, 0, 20.5f, 90.5f);
    Unit* eng = engineer_of(sim, 20.5f, 50.5f);
    Unit* ward =
        work == "factory" ? idle_factory(sim, 60.5f, 50.5f) : engineer_of(sim, 60.5f, 50.5f);
    eng->set_footprint_size(2.0f, 2.0f);
    REQUIRE(osc::sim::outranks(*eng, *standing));
    if (work == "reclaim") {
        eng->add_category("RECLAIM");
        run_lua(g.L, "__blueprints.builder = { Economy = { BuildableCategory = { 'ENGINEER' } } }");
        eng->set_blueprint_id("builder");
    }
    Unit* const wreck = still(sim, 1, 62.5f, 50.5f);
    wreck->add_category("RECLAIMABLE");
    const auto tick = [&] {
        if (work == "reclaim") {
            ward->set_reclaim_target_id(wreck->entity_id());
            ward->set_focus_entity_id(wreck->entity_id());
            ward->set_unit_state("Reclaiming", true);
        }
        sim.tick();
    };
    eng->push_command(guard(ward, 1), true);
    const CommandType task = work == "reclaim" ? CommandType::Reclaim : CommandType::Guard;
    tick_until(tick, "the engineer sets out", 10, [&] {
        return eng->navigator().busy() && eng->command_queue().front().type == task;
    });
    CHECK(osc::sim::outranks(*standing, *eng) == (work != "follow"));
    if (work == "factory") {
        tick_until([&] { sim.tick(); }, "it is there", 400,
                   [&] { return eng->command_queue().front().guard_prepared; });
        eng->navigator().set_goal({90.5f, 0.0f, 50.5f});
        REQUIRE(eng->navigator().busy());
        CHECK_FALSE(osc::sim::outranks(*standing, *eng));
    }
}

TEST_CASE("A sacrifice's place and a guarding engineer's are no place another unit stands on",
          "[guard]") {
    const bool sacrifice = GENERATE(true, false);
    const bool stands = GENERATE(false, true);
    CAPTURE(sacrifice, stands);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* eng = nullptr;
    if (sacrifice) {
        Unit* pgen = generator(sim, 30.0f, 30.0f);
        pgen->set_health(50.0f);
        if (stands) {
            stands_at(sim, 28.5f, 30.5f);
        }
        eng = engineer_of(sim, 20.5f, 30.5f);
        UnitCommand order;
        order.type = CommandType::Sacrifice;
        order.target_id = pgen->entity_id();
        order.target_pos = pgen->position();
        eng->push_command(order, true);
    } else {
        Unit* factory = idle_factory(sim, 60.5f, 50.5f);
        if (stands) {
            stands_at(sim, 66.5f, 56.5f);
        }
        eng = engineer_of(sim, 77.5f, 55.7f);
        eng->push_command(guard(factory, 1), true);
    }

    sim.tick();
    REQUIRE(eng->is_moving());
    if (sacrifice) {
        CHECK(eng->navigator().goal().x == 28.5f);
        CHECK(eng->navigator().goal().z == (stands ? 28.5f : 30.5f));
    } else {
        CHECK(eng->navigator().goal().x == 66.5f);
        CHECK(eng->navigator().goal().z == (stands ? 54.5f : 56.5f));
    }
}

TEST_CASE("An engineer that walked up to an idle factory helps its first build from where it "
          "stands, a tick after the build begins",
          "[guard][assist]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* factory = idle_factory(sim, 60.5f, 50.5f);
    Unit* eng = engineer_of(sim, 52.2f, 53.1f);
    eng->push_command(guard(factory, 1), true);
    sim.tick();
    tick_until([&] { sim.tick(); }, "the engineer arrives", 240, [&] { return !eng->is_moving(); });
    for (int t = 0; t < 10; ++t) {
        sim.tick();
    }
    const osc::sim::Vector3 stood = eng->position();

    const Unit* unit = build_unit(sim, *factory, 60.5f, 47.5f);
    sim.tick();
    CHECK_FALSE(eng->is_building());
    CHECK_FALSE(eng->is_moving());
    sim.tick();
    CHECK(eng->is_building());
    CHECK(eng->build_target_id() == unit->entity_id());
    CHECK(eng->position().x == stood.x);
    CHECK(eng->position().z == stood.z);
}

TEST_CASE("Engineers ordered together to guard a factory walk up to places apart",
          "[guard][assist]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* factory = idle_factory(sim, 60.5f, 50.5f);
    Unit* first = engineer_of(sim, 77.5f, 55.7f);
    Unit* second = engineer_of(sim, 77.5f, 55.7f);
    first->push_command(guard(factory, 1), true);
    second->push_command(guard(factory, 2), true);

    sim.tick();
    const osc::sim::Vector3 a = first->navigator().goal();
    const osc::sim::Vector3 b = second->navigator().goal();
    INFO("first " << a.x << "," << a.z << " second " << b.x << "," << b.z);
    CHECK(a.x == 66.5f);
    CHECK(a.z == 56.5f);
    CHECK((b.x != a.x || b.z != a.z));
    CHECK(std::hypot(b.x - 60.5f, b.z - 50.5f) < 9.0f);
}

TEST_CASE("An engineer guarding an idle building from beyond twice its reach walks up to the "
          "nearest place two cells from it and keeps that place; from within, it stays put",
          "[guard]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    const f32 x = GENERATE(50.5f, 39.5f);
    const bool walks = x > 40.5f;
    CAPTURE(x);
    const Unit* pgen = generator(sim, 30.5f, 30.5f);
    Unit* eng = engineer_of(sim, x, 30.5f);
    eng->push_command(guard(pgen, 1), true);

    sim.tick();
    CHECK(heads_for(*eng, 32.5f, 30.5f) == walks);
    for (int t = 0; t < 200; ++t) {
        sim.tick();
    }
    CHECK_FALSE(eng->navigator().busy());
    CHECK(std::abs(eng->position().x - (walks ? 32.5f : x)) < 1.5f);
    CHECK(eng->order_reservation().held == walks);
    if (walks) {
        CHECK(eng->order_reservation().reserved.x0 == 32);
        CHECK(eng->order_reservation().reserved.z0 == 30);
    }
}

TEST_CASE("Engineers ordered together to guard an idle building walk up to places apart",
          "[guard]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    const Unit* pgen = generator(sim, 30.5f, 30.5f);
    Unit* first = engineer_of(sim, 50.5f, 30.5f);
    Unit* second = engineer_of(sim, 50.5f, 30.5f);
    first->push_command(guard(pgen, 1), true);
    second->push_command(guard(pgen, 2), true);

    sim.tick();
    CHECK(heads_for(*first, 32.5f, 30.5f));
    CHECK((heads_for(*second, 32.5f, 28.5f) || heads_for(*second, 32.5f, 32.5f)));
}

TEST_CASE("An engineer whose ward moves heads for the place it took until the ward is twice its "
          "reach from that place",
          "[guard]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = generator(sim, 30.5f, 30.5f);
    ward->add_category("ENGINEER");
    ward->set_motion_type("RULEUMT_Land");
    Unit* eng = engineer_of(sim, 60.5f, 30.5f);
    eng->push_command(guard(ward, 1), true);
    const auto drive = [&] {
        const osc::sim::Vector3& at = ward->position();
        ward->set_position({at.x, at.y, at.z + 0.2f});
        sim.tick();
    };

    for (int t = 0; t < 45; ++t) {
        drive();
        CAPTURE(t, eng->navigator().goal().x, eng->navigator().goal().z);
        REQUIRE(heads_for(*eng, 32.5f, 30.5f));
    }
    for (int t = 0; t < 10; ++t) {
        drive();
    }
    CHECK(eng->navigator().goal().z > 36.0f);
}

TEST_CASE("A support commander walks up to a building it guards from within twice its reach too, "
          "and keeps its place once the building is gone",
          "[guard]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* pgen = generator(sim, 30.5f, 30.5f);
    sim.occupy_ground(pgen->entity_id(), {osc::blueprints::occupancy::kLand, {{30, 30, 31, 31}}});
    Unit* scu = engineer_of(sim, 37.5f, 30.5f);
    scu->add_category("REBUILDER");
    scu->push_command(guard(pgen, 1), true);

    sim.tick();
    CHECK(heads_for(*scu, 32.5f, 30.5f));
    tick_until([&] { sim.tick(); }, "the commander arrives", 120,
               [&] { return !scu->navigator().busy(); });
    CHECK(std::abs(scu->position().x - 32.5f) < 1.5f);

    const osc::sim::Vector3 stood = scu->position();
    pgen->mark_destroyed();
    for (int t = 0; t < 30; ++t) {
        sim.tick();
    }
    CHECK(scu->position().x == stood.x);
    CHECK(scu->position().z == stood.z);
    REQUIRE_FALSE(scu->command_queue().empty());
    CHECK(scu->command_queue().front().type == CommandType::Guard);
}

TEST_CASE("A support commander with several buildings to guard walks up to the nearest",
          "[guard]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* scu = engineer_of(sim, 50.5f, 50.5f);
    scu->add_category("REBUILDER");
    scu->push_command(guard(generator(sim, 20.5f, 50.5f), 1), true);
    scu->push_command(guard(generator(sim, 65.5f, 50.5f), 2), false);

    sim.tick();
    CHECK(heads_for(*scu, 65.5f, 50.5f));
}

TEST_CASE("Back from its fight, an engineer guarding a building heads for its place by it",
          "[guard]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    const Unit* pgen = generator(sim, 30.5f, 30.5f);
    Unit* acu = armed(sim, 0, 33.5f, 30.5f);
    stands_on_land(*acu);
    acu->add_category("ENGINEER");
    const Unit* enemy = still(sim, 1, 52.5f, 30.5f);
    acu->push_command(guard(pgen, 1), true);
    tick_until([&] { sim.tick(); }, "the guard is up to the enemy, in range", 120,
               [&] { return fight(*acu) != nullptr && dist(*acu, *enemy) <= 5.5f; });

    sim.entity_registry().unregister_entity(enemy->entity_id());
    tick_until([&] { sim.tick(); }, "it heads for its place", 5,
               [&] { return heads_for(*acu, 32.5f, 30.5f); });
    CHECK(acu->command_queue().front().guard_returning);
    tick_until([&] { sim.tick(); }, "it arrives", 200, [&] { return !acu->navigator().busy(); });
    CHECK(std::abs(acu->position().x - 32.5f) < 1.5f);
}

TEST_CASE("A support commander away from the place it keeps heads back to it, or to the nearest "
          "place off a unit come to stand on it",
          "[guard]") {
    const bool stands = GENERATE(false, true);
    CAPTURE(stands);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* pgen = generator(sim, 30.5f, 30.5f);
    sim.occupy_ground(pgen->entity_id(), {osc::blueprints::occupancy::kLand, {{30, 30, 31, 31}}});
    Unit* scu = engineer_of(sim, 37.5f, 30.5f);
    scu->add_category("REBUILDER");
    scu->push_command(guard(pgen, 1), true);
    sim.tick();
    REQUIRE(heads_for(*scu, 32.5f, 30.5f));
    tick_until([&] { sim.tick(); }, "the commander arrives", 120,
               [&] { return !scu->navigator().busy(); });

    scu->warp(sim.terrain(), {40.5f, 0.0f, 30.5f});
    if (stands) {
        stands_at(sim, 32.5f, 30.5f);
    }
    tick_until([&] { sim.tick(); }, "it walks back", 20, [&] { return scu->navigator().busy(); });
    CHECK(heads_for(*scu, stands ? 34.5f : 32.5f, 30.5f));
}

TEST_CASE("An engineer by a building it guards, back from a fight, is never home on ground higher "
          "than its home distance: it neither helps nor looks about again",
          "[guard]") {
    const f32 ground = GENERATE(5.0f, 20.0f);
    const bool home = ground == 5.0f;
    CAPTURE(ground);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim, ground);
    const auto on_ground = [&](Unit* u) {
        u->set_position({u->position().x, ground, u->position().z});
        return u;
    };
    Unit* pgen = on_ground(generator(sim, 30.5f, 30.5f));
    pgen->set_unit_id("tank");
    Unit* acu = on_ground(armed(sim, 0, 33.5f, 30.5f));
    stands_on_land(*acu);
    acu->add_category("ENGINEER");
    acu->add_category("REPAIR");
    acu->set_build_rate(5.0f);
    acu->set_max_build_distance(10.0f);
    const Unit* enemy = on_ground(still(sim, 1, 37.5f, 30.5f));
    acu->push_command(guard(pgen, 1), true);
    tick_until([&] { sim.tick(); }, "the guard takes on the enemy", 20,
               [&] { return fight(*acu) != nullptr; });
    sim.entity_registry().unregister_entity(enemy->entity_id());
    for (int t = 0; t < 15; ++t) {
        sim.tick();
    }
    REQUIRE(fight(*acu) == nullptr);

    SECTION("a second enemy") {
        on_ground(still(sim, 1, 37.5f, 30.5f));
        for (int t = 0; t < 30; ++t) {
            sim.tick();
        }
        CHECK((fight(*acu) != nullptr) == home);
    }
    SECTION("the building damaged") {
        pgen->set_health(50.0f);
        for (int t = 0; t < 30; ++t) {
            sim.tick();
        }
        CHECK(acu->is_repairing() == home);
    }
}

TEST_CASE("A guard's fight begins 6 ticks after the guard takes the enemy on", "[guard]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    const Unit* ward = still(sim, 0, 50.0f, 50.0f);
    Unit* tank = armed(sim, 0, 55.0f, 50.0f);
    still(sim, 1, 70.0f, 50.0f);
    tank->push_command(guard(ward, 1), true);
    tick_until([&] { sim.tick(); }, "the guard takes on the enemy", 20,
               [&] { return fight(*tank) != nullptr; });
    for (int t = 0; t < 6; ++t) {
        CHECK_FALSE(tank->navigator().busy());
        sim.tick();
    }
    CHECK(tank->navigator().busy());
}

TEST_CASE("A support commander helps build what a mobile unit it guards builds, not a structure",
          "[guard][assist]") {
    const bool mobile = GENERATE(false, true);
    CAPTURE(mobile);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    const auto [factory, unit] = factory_at_work(sim, 60.5f, 50.5f, 60.5f, 47.5f);
    if (mobile) {
        factory->set_motion_type("RULEUMT_Land");
    }
    Unit* scu = engineer_of(sim, 53.0f, 50.9f);
    scu->add_category("REBUILDER");
    scu->push_command(guard(factory, 1), true);
    bool helped = false;
    for (int t = 0; t < 80; ++t) {
        sim.tick();
        helped = helped || (scu->is_building() && scu->build_target_id() == unit->entity_id());
    }
    CHECK(helped == mobile);
}

TEST_CASE("A guard that is no engineer helps a factory at work from where it stands within reach",
          "[guard][assist]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    const auto [factory, unit] = factory_at_work(sim, 60.5f, 50.5f, 60.5f, 47.5f);
    Unit* bot = walker(sim, 0, 53.0f, 50.9f, 3.6f);
    stands_on_land(*bot);
    bot->add_category("REPAIR");
    bot->set_build_rate(1.0f);
    bot->set_max_build_distance(5.0f);
    bot->push_command(guard(factory, 1), true);
    tick_until(
        [&] {
            sim.tick();
            REQUIRE_FALSE(bot->is_moving());
        },
        "the bot starts helping", 40, [&] { return bot->is_building(); });
    CHECK(bot->build_target_id() == unit->entity_id());
}

TEST_CASE("A guarding engineer walks up to a factory before it helps it, even within reach",
          "[guard][assist]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    // The factory's skirt is 8 across, [56.5, 64.5] by [46.5, 54.5]; the engineer
    // stands 4 from it, within its MaxBuildDistance of 5.
    const auto [factory, unit] = factory_at_work(sim, 60.5f, 50.5f, 60.5f, 60.5f);
    Unit* eng = engineer_of(sim, 52.5f, 50.5f);
    eng->push_command(guard(factory, 1), true);

    sim.tick();
    const osc::sim::Vector3 place = eng->navigator().goal();
    const f32 cell_x = std::floor(place.x);
    const f32 cell_z = std::floor(place.z);
    INFO("place " << place.x << "," << place.z);
    CHECK((cell_x + 1.0f < 55.5f || cell_x > 65.5f || cell_z + 1.0f < 45.5f || cell_z > 55.5f));

    tick_until(
        [&] {
            sim.tick();
            if (eng->is_moving()) {
                CHECK_FALSE(eng->is_building());
            }
        },
        "the engineer starts helping", 240, [&] { return eng->is_building(); });
    CHECK(std::hypot(eng->position().x - place.x, eng->position().z - place.z) < 1.5f);
}

TEST_CASE("A guarding engineer that walked up to a factory waits two ticks before it helps",
          "[guard][assist]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    const auto [factory, unit] = factory_at_work(sim, 60.5f, 50.5f, 60.5f, 47.5f);
    Unit* eng = engineer_of(sim, 52.5f, 50.5f);
    eng->push_command(guard(factory, 1), true);
    sim.tick();
    REQUIRE(eng->is_moving());
    tick_until([&] { sim.tick(); }, "the engineer arrives", 240, [&] { return !eng->is_moving(); });
    for (int t = 0; t < 2; ++t) {
        CHECK_FALSE(eng->is_building());
        sim.tick();
    }
    CHECK_FALSE(eng->is_building());
    sim.tick();
    for (int t = 0; t < 10; ++t) {
        REQUIRE(eng->is_building());
        sim.tick();
    }
}

TEST_CASE("A guarding engineer that walked up to a factory goes on helping on every tick",
          "[guard][assist]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    // From its build place the unit under construction is within twice the engineer's reach;
    // from where its reach first met the skirt (14 from the factory's centre) it is not.
    const auto [factory, unit] = factory_at_work(sim, 60.5f, 50.5f, 60.5f, 47.5f);
    Unit* eng = engineer_of(sim, 60.5f, 80.5f);
    eng->push_command(guard(factory, 1), true);

    tick_until([&] { sim.tick(); }, "the engineer starts helping", 400,
               [&] { return eng->is_building(); });
    CHECK(eng->build_target_id() == unit->entity_id());
    for (int t = 0; t < 100; ++t) {
        sim.tick();
        REQUIRE(eng->is_building());
    }
    CHECK(unit->fraction_complete() > 0.1f);
}

TEST_CASE("A guarding engineer that walked up to a mobile factory keeps chasing it, never a "
          "place it has left",
          "[guard][assist]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    const auto [factory, unit] = factory_at_work(sim, 60.5f, 50.5f, 60.5f, 47.5f);
    factory->set_motion_type("RULEUMT_Land");
    Unit* eng = engineer_of(sim, 60.5f, 80.5f);
    eng->push_command(guard(factory, 1), true);
    sim.tick();
    tick_until([&] { sim.tick(); }, "the engineer walks up", 400,
               [&] { return !eng->is_moving(); });

    for (int t = 0; t < 100; ++t) {
        factory->set_position({factory->position().x + 0.2f, 0.0f, factory->position().z});
        unit->set_position({unit->position().x + 0.2f, 0.0f, unit->position().z});
        sim.tick();
        if (!eng->is_moving()) {
            continue;
        }
        const auto goal = eng->navigator().goal();
        INFO("tick " << t << " goal " << goal.x << "," << goal.z << " factory "
                     << factory->position().x);
        REQUIRE(std::hypot(goal.x - factory->position().x, goal.z - factory->position().z) <
                2.0f * eng->max_build_distance() + 0.5f);
    }
    CHECK(factory->position().x > 79.0f);
    CHECK(eng->position().x > 65.0f);
}

TEST_CASE("A guarding engineer displaced between a factory's builds walks back to the build place "
          "for the next",
          "[guard][assist]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    const auto [factory, first] = factory_at_work(sim, 60.5f, 50.5f, 60.5f, 47.5f);
    Unit* eng = engineer_of(sim, 60.5f, 80.5f);
    eng->push_command(guard(factory, 1), true);

    sim.tick();
    const osc::sim::Vector3 place = eng->navigator().goal();
    tick_until([&] { sim.tick(); }, "the engineer starts helping", 400,
               [&] { return eng->is_building(); });

    factory->set_build_target_id({});
    first->set_is_being_built(false);
    first->set_health(first->max_health());
    sim.tick();
    REQUIRE_FALSE(eng->is_building());

    eng->set_position({60.5f, 0.0f, 80.5f});
    const Unit* second = build_unit(sim, *factory, 60.5f, 47.5f);
    tick_until([&] { sim.tick(); }, "the engineer starts helping the next build", 400,
               [&] { return eng->is_building(); });
    CHECK(eng->build_target_id() == second->entity_id());
    CHECK(std::hypot(eng->position().x - place.x, eng->position().z - place.z) < 1.5f);
    for (int t = 0; t < 100; ++t) {
        sim.tick();
        REQUIRE(eng->is_building());
    }
}

namespace {

UnitCommand move_to(f32 x, f32 z, osc::u32 id) {
    UnitCommand c;
    c.type = CommandType::Move;
    c.target_pos = {x, 0.0f, z};
    c.command_id = id;
    return c;
}

bool heads(const Unit& u, CommandType type, osc::u32 id) {
    const auto& q = u.command_queue();
    return !q.empty() && q.front().type == type && q.front().command_id == id;
}

} // namespace

TEST_CASE("An engineer's or a pod's guard with nothing to help ends as it begins when an order is "
          "queued behind it",
          "[guard][guard_abort]") {
    const bool queued = GENERATE(false, true);
    const std::string role = GENERATE("ENGINEER", "POD", "TANK");
    const bool rebuilder = GENERATE(false, true);
    CAPTURE(queued, role, rebuilder);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = still(sim, 0, 50.0f, 50.0f);
    Unit* guard_unit = walker(sim, 0, 53.0f, 50.0f);
    guard_unit->add_category(role);
    guard_unit->add_category("REPAIR");
    if (rebuilder) {
        guard_unit->add_category("REBUILDER");
    }
    guard_unit->push_command(guard(ward, 1), true);
    if (queued) {
        guard_unit->push_command(move_to(80.0f, 50.0f, 2), false);
    }
    const bool ends = queued && role != "TANK" && !rebuilder;

    sim.tick();
    CHECK(heads(*guard_unit, CommandType::Move, 2) == ends);
    if (!ends) {
        for (int t = 0; t < 30; ++t) {
            sim.tick();
        }
        CHECK(heads(*guard_unit, CommandType::Guard, 1));
    }
}

TEST_CASE("A guard with nothing to help ends on its task's next run after an order is queued: the "
          "next tick guarding an engineer, every 6 ticks guarding another unit",
          "[guard][guard_abort]") {
    const bool ward_engineer = GENERATE(false, true);
    CAPTURE(ward_engineer);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = still(sim, 0, 50.0f, 50.0f);
    if (ward_engineer) {
        ward->add_category("ENGINEER");
    }
    Unit* eng = engineer_of(sim, 53.0f, 50.0f);
    eng->push_command(guard(ward, 1), true);
    for (int t = 1; t <= 3; ++t) {
        sim.tick();
    }
    eng->push_command(move_to(80.0f, 50.0f, 2), false);
    int ended = 0;
    for (int t = 4; t <= 20 && !ended; ++t) {
        sim.tick();
        if (heads(*eng, CommandType::Move, 2)) {
            ended = t;
        }
    }
    CHECK(ended == (ward_engineer ? 4 : 7));
}

TEST_CASE("An engineer's guard of a structure unfinished or upgrading as it began ends once the "
          "structure has nothing to do, with nothing queued behind it",
          "[guard][guard_abort]") {
    const std::string state = GENERATE("finished", "being built", "upgrading");
    const std::string kind = GENERATE("structure", "FACTORY", "SHIELD", "SILO", "mobile");
    CAPTURE(state, kind);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = still(sim, 0, 50.0f, 50.0f);
    if (kind == "mobile") {
        ward->set_motion_type("RULEUMT_Land");
    } else if (kind != "structure") {
        ward->add_category(kind);
    }
    if (state == "being built") {
        ward->set_is_being_built(true);
    } else if (state == "upgrading") {
        ward->set_unit_state("Upgrading", true);
    }
    Unit* eng = walker(sim, 0, 53.0f, 50.0f);
    eng->add_category("ENGINEER");
    eng->push_command(guard(ward, 1), true);
    const bool ends = state != "finished" && kind == "structure";

    sim.tick();
    CHECK(eng->command_queue().empty() == ends);
    for (int t = 0; t < 20; ++t) {
        sim.tick();
    }
    CHECK(eng->command_queue().empty() == ends);
}

TEST_CASE("An upgrade's new unit takes over the old one's guards, with the orders behind them",
          "[guard][guard_abort]") {
    const std::string role = GENERATE("ENGINEER", "TANK");
    const bool factory = GENERATE(false, true);
    const bool queued = GENERATE(false, true);
    CAPTURE(role, factory, queued);
    osc::lua::LuaState state;
    SimState sim(state.raw(), nullptr);
    osc::lua::register_moho_bindings(state, sim);
    osc::lua::register_sim_bindings(state, sim);
    run_lua(state.raw(), "__blueprints = { tank = { Economy = { BuildTime = 100000 } } }");
    flat(sim);
    Unit* from = still(sim, 0, 50.5f, 50.5f);
    Unit* to = still(sim, 0, 50.5f, 50.5f);
    for (const auto& [name, ward] : {std::pair{"from", from}, std::pair{"to", to}}) {
        ward->set_unit_id("tank");
        if (factory) {
            ward->add_category("FACTORY");
        }
        lua_newtable(state.raw());
        lua_pushstring(state.raw(), "_c_object");
        lua_pushlightuserdata(state.raw(), ward);
        lua_rawset(state.raw(), -3);
        lua_setglobal(state.raw(), name);
    }
    from->set_health(50.0f);
    from->set_unit_state("Upgrading", true);
    std::vector<Unit*> guards;
    for (const f32 z : {48.5f, 52.5f}) {
        Unit* u = role == "ENGINEER" ? engineer_of(sim, 54.5f, z) : walker(sim, 0, 54.5f, z);
        u->push_command(guard(from, 1), true);
        if (queued) {
            u->push_command(move_to(100.0f, 50.0f, 2), false);
        }
        guards.push_back(u);
    }
    for (int t = 0; t < 10; ++t) {
        sim.tick();
    }
    for (const Unit* u : guards) {
        REQUIRE(u->guarded_unit_id() == from->entity_id());
    }

    run_lua(state.raw(), "NotifyUpgrade(from, to)");
    from->mark_destroyed();
    for (int t = 0; t < 10; ++t) {
        sim.tick();
    }
    for (const Unit* u : guards) {
        CHECK(u->guarded_unit_id() == to->entity_id());
        CHECK(u->command_queue().back().type == (queued ? CommandType::Move : CommandType::Guard));
    }

    to->set_health(to->max_health());
    for (int t = 0; t < 30; ++t) {
        sim.tick();
    }
    const bool ends = role == "ENGINEER" && (queued || !factory);
    for (const Unit* u : guards) {
        CHECK((u->guarded_unit_id() == to->entity_id()) == !ends);
        CHECK(heads(*u, CommandType::Move, 2) == (ends && queued));
    }
}

TEST_CASE("An engineer's guard with an order queued stays while its ward walks to a build the "
          "engineer can make, which it takes up, or needs fuel",
          "[guard][guard_abort]") {
    const std::string work = GENERATE("a build it can make", "a build it can't make", "fuel");
    CAPTURE(work);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    run_lua(g.L, "__blueprints = { eng = { Economy = { BuildableCategory = { 'pgen' } } },"
                 " eng2 = { Economy = { BuildableCategory = { 'radar' } } },"
                 " pgen = { Economy = { BuildTime = 100 } } }");
    Unit* ward = walker(sim, 0, 50.0f, 50.0f, 1.0f);
    ward->add_category("ENGINEER");
    ward->set_blueprint_id("eng");
    ward->set_lua_table_ref(
        lua_ref_of(g.L, "{ CheckBuildRestriction = function() return true end }"));
    Unit* eng = engineer_of(sim, 53.0f, 50.0f);
    eng->set_blueprint_id(work == "a build it can't make" ? "eng2" : "eng");
    if (work == "fuel") {
        ward->set_fuel_use_time(100.0f);
        ward->set_fuel_ratio(0.5f);
    } else {
        UnitCommand build;
        build.type = CommandType::BuildMobile;
        build.blueprint_id = "pgen";
        build.target_pos = {90.5f, 0.0f, 50.5f};
        build.command_id = 3;
        ward->push_command(build, true);
    }
    eng->push_command(guard(ward, 1), true);
    eng->push_command(move_to(20.0f, 50.0f, 2), false);
    const bool ends = work == "a build it can't make";

    for (int t = 0; t < 10; ++t) {
        sim.tick();
    }
    const auto& q = eng->command_queue();
    CHECK(heads(*eng, CommandType::Move, 2) == ends);
    CHECK(std::any_of(q.begin(), q.end(), [](const UnitCommand& c) {
              return c.type == CommandType::Guard && c.command_id == 1;
          }) == !ends);
    if (work == "a build it can make") {
        REQUIRE_FALSE(q.empty());
        CHECK(q.front().from_guard);
        CHECK(q.front().type == CommandType::BuildMobile);
        CHECK(q.front().blueprint_id == "pgen");
    }
}

TEST_CASE("A guarding engineer with an order queued ends its guard the tick the factory's build "
          "it helps ends",
          "[guard][guard_abort]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    const auto [factory, unit] = factory_at_work(sim, 60.5f, 50.5f, 60.5f, 47.5f);
    Unit* eng = engineer_of(sim, 52.2f, 53.1f);
    eng->push_command(guard(factory, 1), true);
    eng->push_command(move_to(20.0f, 50.0f, 2), false);
    tick_until([&] { sim.tick(); }, "the engineer starts helping", 400,
               [&] { return eng->is_building(); });
    for (int t = 0; t < 5; ++t) {
        sim.tick();
        REQUIRE(eng->is_building());
    }

    factory->set_build_target_id({});
    unit->set_is_being_built(false);
    unit->set_health(unit->max_health());
    sim.tick();
    CHECK_FALSE(eng->is_building());
    CHECK(heads(*eng, CommandType::Move, 2));
}

TEST_CASE("An engineer guarding a point with an order queued ends at once, unless an allied unit "
          "near the point needs work",
          "[guard][guard_abort]") {
    struct Case {
        const char* what;
        int army;
        f32 x;
        bool damaged;
        bool stays;
    };
    const Case c = GENERATE(Case{"no unit", -1, 0.0f, false, false},
                            Case{"a whole ally near", 0, 64.0f, false, false},
                            Case{"a damaged ally near", 0, 64.0f, true, true},
                            Case{"a damaged enemy near", 1, 64.0f, true, false},
                            Case{"a damaged ally beyond its scan", 0, 85.0f, true, false});
    CAPTURE(c.what);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    if (c.army >= 0) {
        Unit* near = still(sim, c.army, c.x, 50.0f);
        near->set_collision_shape({osc::sim::CollisionShapeType::SPHERE, 0, 0, 0, 1, 1, 1});
        if (c.damaged) {
            near->set_health(40.0f);
        }
    }
    Unit* eng = engineer_of(sim, 40.0f, 50.0f);
    eng->set_guard_scan_radius(20.0f);
    eng->push_command(guard(nullptr, 1, {60.0f, 0.0f, 50.0f}), true);
    eng->push_command(move_to(20.0f, 50.0f, 2), false);

    sim.tick();
    const auto& q = eng->command_queue();
    CHECK(std::any_of(q.begin(), q.end(), [](const UnitCommand& o) {
              return o.type == CommandType::Guard && o.command_id == 1;
          }) == c.stays);
    CHECK(heads(*eng, CommandType::Move, 2) == !c.stays);
}

TEST_CASE("An armed guard takes on no enemy while a repair it handed out is yet to start or under "
          "way, and does on the tick the repair ends",
          "[guard]") {
    LuaGuard g;
    const std::string bps =
        "__blueprints = { tank = { Economy = { BuildTime = 10, BuildCostMass = 1, "
        "BuildCostEnergy = 1 } } }";
    REQUIRE(luaL_loadbuffer(g.L, bps.c_str(), bps.size(), "bps") == 0);
    REQUIRE(lua_pcall(g.L, 0, 0, 0) == 0);
    SimState sim(g.L, nullptr);
    flat(sim);
    sim.get_army(0)->set_extra_storage(100000.0, 100000.0);
    sim.get_army(0)->set_stored_resources(100000.0, 100000.0);
    Unit* ward = still(sim, 0, 50.0f, 50.0f);
    ward->set_unit_id("tank");
    ward->set_health(50.0f);
    Unit* eng = armed(sim, 0, 53.0f, 50.0f);
    stands_on_land(*eng);
    eng->add_category("ENGINEER");
    eng->add_category("REPAIR");
    eng->set_build_rate(5.0f);
    eng->set_max_build_distance(5.0f);
    eng->push_command(guard(ward, 1), true);
    sim.tick();
    sim.tick();
    still(sim, 1, 60.0f, 50.0f);
    const auto whole = [&] { return ward->health() >= ward->max_health(); };
    tick_until(
        [&] {
            sim.tick();
            if (!whole()) {
                REQUIRE(fight(*eng) == nullptr);
            }
        },
        "the tank is whole", 400, whole);
    CHECK(fight(*eng) != nullptr);
}

TEST_CASE("A guard whose ward is a candidate for help it hands nothing out for stands on its "
          "task's runs, instead of following",
          "[guard]") {
    const bool low_fuel = GENERATE(false, true);
    CAPTURE(low_fuel);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = still(sim, 0, 80.0f, 50.0f);
    ward->set_fuel_use_time(2.0f);
    ward->set_fuel_ratio(low_fuel ? 0.5f : 1.0f);
    Unit* eng = engineer_of(sim, 50.0f, 50.0f);
    eng->push_command(guard(ward, 1), true);
    for (int t = 0; t < 40; ++t) {
        sim.tick();
    }
    if (low_fuel) {
        CHECK(eng->position().x == 50.0f);
    } else {
        CHECK(eng->position().x > 52.0f);
    }
}

TEST_CASE("A guard whose task runs every 6 ticks sets its goal following a moving ward only on "
          "those runs; one guarding an engineer, on any tick",
          "[guard]") {
    const bool every_tick = GENERATE(false, true);
    CAPTURE(every_tick);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = walker(sim, 0, 50.0f, 50.0f, 2.0f);
    Unit* guard_unit = every_tick ? engineer_of(sim, 40.0f, 50.0f) : walker(sim, 0, 40.0f, 50.0f);
    if (every_tick) {
        ward->add_category("ENGINEER");
        ward->set_motion_type("RULEUMT_Land");
        guard_unit->set_max_build_distance(1.0f);
    }
    ward->push_command(move_to(110.0f, 50.0f, 9), true);
    guard_unit->push_command(guard(ward, 1), true);
    std::vector<int> changes;
    osc::sim::Vector3 last = guard_unit->navigator().goal();
    for (int t = 1; t <= 60; ++t) {
        sim.tick();
        const osc::sim::Vector3 goal = guard_unit->navigator().goal();
        if (goal.x != last.x || goal.z != last.z) {
            changes.push_back(t);
        }
        last = goal;
    }
    CAPTURE(changes);
    REQUIRE(changes.size() > 2);
    const bool off_run =
        std::any_of(changes.begin(), changes.end(), [](int t) { return (t - 1) % 6 != 0; });
    CHECK(off_run == every_tick);
}

namespace {

void with_repair_blueprints(lua_State* L) {
    run_lua(L, "__blueprints = { tank = { Economy = { BuildTime = 10, BuildCostMass = 1, "
               "BuildCostEnergy = 1 } } }");
}

const UnitCommand* handed_out(const Unit& u) {
    const auto& q = u.command_queue();
    return !q.empty() && q.front().from_guard ? &q.front() : nullptr;
}

} // namespace

TEST_CASE("A guard repairs an enhancing ward, by its own order or a script's, as Moho's guard "
          "task hands its enhancement a repair",
          "[guard][enhance]") {
    const bool by_script = GENERATE(false, true);
    CAPTURE(by_script);
    LuaGuard g;
    with_repair_blueprints(g.L);
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = still(sim, 0, 50.0f, 50.0f);
    ward->set_unit_id("tank");
    if (by_script) {
        ward->set_unit_state("Enhancing", true);
    } else {
        ward->set_enhancing(true);
    }
    Unit* eng = engineer_of(sim, 53.0f, 50.0f);
    eng->push_command(guard(ward, 1), true);
    tick_until([&] { sim.tick(); }, "the guard repairs its ward", 20,
               [&] { return eng->repair_target_id() == ward->entity_id(); });
}

TEST_CASE("A guard helps with its ward's work before it, in Moho's order: the ward's own damage, "
          "then the unit it repairs, the enemy it captures",
          "[guard]") {
    const std::string work = GENERATE("repair", "capture", "damaged factory");
    CAPTURE(work);
    LuaGuard g;
    with_repair_blueprints(g.L);
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* eng = engineer_of(sim, 53.0f, 50.0f);
    if (work == "damaged factory") {
        const auto [factory, unit] = factory_at_work(sim, 50.5f, 50.5f, 50.5f, 46.5f);
        factory->set_unit_id("tank");
        factory->set_health(50.0f);
        eng->push_command(guard(factory, 1), true);
        tick_until([&] { sim.tick(); }, "the guard repairs the factory", 60,
                   [&] { return eng->repair_target_id() == factory->entity_id(); });
        CHECK_FALSE(eng->build_target_id());
        return;
    }
    Unit* ward = still(sim, 0, 50.0f, 50.0f);
    ward->add_category("ENGINEER");
    Unit* work_on = still(sim, work == "capture" ? 1 : 0, 50.0f, 54.0f);
    work_on->set_unit_id("tank");
    if (work == "repair") {
        work_on->set_health(50.0f);
        ward->set_repair_target_id(work_on->entity_id());
    } else {
        ward->set_focus_entity_id(work_on->entity_id());
    }
    eng->push_command(guard(ward, 1), true);
    sim.tick();
    const UnitCommand* task = handed_out(*eng);
    REQUIRE(task != nullptr);
    CHECK(task->type == (work == "repair" ? CommandType::Repair : CommandType::Capture));
    CHECK(task->target_id == work_on->entity_id());
    CHECK(task->command_id == 1);
}

TEST_CASE("A guard of a point repairs the nearest damaged ally within its GuardScanRadius of the "
          "point, not an enemy or one beyond it",
          "[guard]") {
    LuaGuard g;
    with_repair_blueprints(g.L);
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* eng = engineer_of(sim, 50.0f, 50.0f);
    eng->set_guard_scan_radius(20.0f);
    const auto damaged = [&](int army, f32 x) {
        Unit* u = still(sim, army, x, 50.0f);
        u->set_collision_shape({osc::sim::CollisionShapeType::SPHERE, 0, 0, 0, 1, 1, 1});
        u->set_unit_id("tank");
        u->set_health(50.0f);
        return u;
    };
    damaged(1, 52.0f);
    damaged(0, 75.0f);
    Unit* hurt = damaged(0, 62.0f);
    eng->push_command(guard(nullptr, 1, {50.0f, 0.0f, 50.0f}), true);
    sim.tick();
    const UnitCommand* task = handed_out(*eng);
    REQUIRE(task != nullptr);
    CHECK(task->type == CommandType::Repair);
    CHECK(task->target_id == hurt->entity_id());
}

TEST_CASE("A guard of a silo, or of a point by it, lends its missile its build power, as a repair "
          "Moho's guard task hands out for it, until the missile is built, the silo paused or not",
          "[guard][silo]") {
    const bool guards_silo = GENERATE(true, false);
    CAPTURE(guards_silo);
    LuaGuard g;
    run_lua(g.L, "__blueprints = { missile = { Economy = { BuildTime = 100000, "
                 "BuildCostEnergy = 1, BuildCostMass = 1 } } }");
    SimState sim(g.L, nullptr);
    flat(sim);
    sim.get_army(0)->set_extra_storage(100000.0, 100000.0);
    sim.get_army(0)->set_stored_resources(100000.0, 100000.0);
    Unit* eng = engineer_of(sim, 50.0f, 50.0f);
    eng->set_guard_scan_radius(20.0f);
    Unit* silo = still(sim, 0, 53.0f, 50.0f);
    silo->set_collision_shape({osc::sim::CollisionShapeType::SPHERE, 0, 0, 0, 1, 1, 1});
    silo->set_build_rate(1.0f);
    auto launcher = std::make_unique<osc::sim::Weapon>();
    launcher->counted_projectile = true;
    launcher->nuke_weapon = true;
    launcher->max_projectile_storage = 5;
    launcher->projectile_bp_id = "missile";
    silo->add_weapon(std::move(launcher));
    silo->order_silo_build(true);
    sim.tick();
    sim.tick();
    REQUIRE(silo->silo_building());

    eng->push_command(guard(guards_silo ? silo : nullptr, 1, {50.0f, 0.0f, 50.0f}), true);
    tick_until([&] { sim.tick(); }, "the guard lends the silo its build power", 20,
               [&] { return eng->silo_assist_id() == silo->entity_id(); });
    const UnitCommand* task = handed_out(*eng);
    REQUIRE(task != nullptr);
    CHECK(task->type == CommandType::Repair);
    CHECK(task->target_id == silo->entity_id());
    CHECK(eng->has_unit_state("Repairing"));
    const double own_steps = 5 * 1.0 * 0.1 / 100000.0;
    const double before = silo->silo_build().progress();
    for (int i = 0; i < 5; ++i) {
        sim.tick();
    }
    CHECK(eng->silo_assist_id() == silo->entity_id());
    CHECK(silo->silo_build().progress() - before > 2.0 * own_steps);

    silo->set_paused(true);
    const double paused = silo->silo_build().progress();
    for (int i = 0; i < 5; ++i) {
        sim.tick();
        REQUIRE(eng->silo_assist_id() == silo->entity_id());
    }
    CHECK(std::abs(silo->silo_build().progress() - paused - 5.0 * own_steps) < 1e-9);
    CHECK(silo->work_progress() == static_cast<f32>(silo->silo_build().progress()));

    silo->stop_silo_build(g.L);
    sim.tick();
    CHECK(eng->silo_assist_id() == osc::sim::EntityId());
    CHECK_FALSE(eng->has_unit_state("Repairing"));
    REQUIRE_FALSE(eng->command_queue().empty());
    CHECK(eng->command_queue().front().type == CommandType::Guard);
}

TEST_CASE("A guard of a damaged unit that upgrades, by its order or a script's state, helps the "
          "upgrade, not the unit's damage, as Moho's repair task for a guard does",
          "[guard]") {
    const bool by_order = GENERATE(true, false);
    CAPTURE(by_order);
    LuaGuard g;
    with_repair_blueprints(g.L);
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* eng = engineer_of(sim, 53.0f, 50.0f);
    const auto [factory, upgrade] = factory_at_work(sim, 50.5f, 50.5f, 50.5f, 50.5f);
    factory->set_unit_id("tank");
    factory->set_health(50.0f);
    if (by_order) {
        UnitCommand up;
        up.type = CommandType::Upgrade;
        up.blueprint_id = "tank";
        up.begun = true;
        factory->push_command(up, true);
    } else {
        factory->set_unit_state("Upgrading", true);
    }
    eng->push_command(guard(factory, 1), true);
    tick_until([&] { sim.tick(); }, "the guard helps the upgrade", 60,
               [&] { return eng->build_target_id() == upgrade->entity_id(); });
    CHECK_FALSE(eng->repair_target_id());
    CHECK(factory->health() == 50.0f);
}

TEST_CASE("A repair a guard hands out for a unit a factory builds is in reach of the factory, as "
          "Moho's repair task for a guard measures it",
          "[guard]") {
    LuaGuard g;
    with_repair_blueprints(g.L);
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* eng = engineer_of(sim, 62.5f, 50.5f);
    eng->set_guard_scan_radius(20.0f);
    const auto [factory, unit] = factory_at_work(sim, 50.5f, 50.5f, 50.5f, 50.5f);
    unit->set_collision_shape({osc::sim::CollisionShapeType::SPHERE, 0, 0, 0, 1, 1, 1});
    eng->push_command(guard(nullptr, 1, eng->position()), true);
    tick_until([&] { sim.tick(); }, "the guard builds the factory's unit", 40,
               [&] { return eng->build_target_id() == unit->entity_id(); });
    CHECK(eng->position().x == 62.5f);
}

TEST_CASE("A repair whose walk ends short of a unit a factory builds begins in reach of the "
          "factory, as Moho's repair task has it",
          "[guard][assist]") {
    const bool by_factory = GENERATE(true, false);
    CAPTURE(by_factory);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    const auto [factory, unit] = factory_at_work(sim, 50.5f, 50.5f, 50.5f, 50.5f);
    if (!by_factory) {
        unit->set_creator_id(still(sim, 0, 50.5f, 30.5f)->entity_id());
    }
    Unit* eng = engineer_of(sim, 68.5f, 50.5f);
    UnitCommand repair = guard(unit, 1);
    repair.type = CommandType::Repair;
    eng->push_command(repair, true);
    tick_until([&] { sim.tick(); }, "the engineer walks to it", 100,
               [&] { return eng->position().x < 63.0f; });
    eng->abort_move();
    tick_until([&] { sim.tick(); }, "the repair begins or is given up", 20,
               [&] { return eng->is_building() || eng->command_queue().empty(); });
    CHECK(eng->is_building() == by_factory);
}

TEST_CASE("Help with a build, once begun, goes on within twice the helper's reach, and from any "
          "distance while the unit hangs in its factory, as Moho's repair task has it",
          "[guard][assist]") {
    const bool by_guard = GENERATE(true, false);
    const bool attached = GENERATE(true, false);
    const f32 reaches = GENERATE(0.5f, 1.5f, 2.5f);
    CAPTURE(by_guard, attached, reaches);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    const auto [factory, unit] = factory_at_work(sim, 50.5f, 50.5f, 50.5f, 50.5f);
    unit->set_unit_state("Attached", attached);
    Unit* eng = engineer_of(sim, 50.5f, 42.5f);
    UnitCommand help = guard(by_guard ? factory : unit, 1);
    help.type = by_guard ? CommandType::Guard : CommandType::Repair;
    eng->push_command(help, true);
    tick_until([&] { sim.tick(); }, "the engineer starts helping", 240,
               [&] { return eng->build_target_id() == unit->entity_id(); });

    const f32 away = osc::sim::footprint_extent(*eng) + osc::sim::skirt_extent(*unit) +
                     reaches * eng->max_build_distance();
    eng->set_position({50.5f, 0.0f, 50.5f - away});
    sim.tick();
    const bool goes_on = attached || reaches < 2.0f;
    for (int t = 0; t < (goes_on ? 20 : 1); ++t) {
        sim.tick();
        REQUIRE(eng->is_building() == goes_on);
    }
}

TEST_CASE("GetGuards lists the units of any army whose current Guard is of the unit, in the "
          "order they were made",
          "[guard]") {
    osc::lua::LuaState state;
    lua_State* L = state.raw();
    SimState sim(L, nullptr);
    osc::lua::register_moho_bindings(state, sim);
    osc::lua::register_sim_bindings(state, sim);
    flat(sim);
    sim.add_army("ARMY_3", "ARMY_3");

    std::vector<Unit*> units;
    const auto make = [&](const std::string& name, int army) {
        Unit* u = still(sim, army, 10.0f + 3.0f * static_cast<f32>(units.size()), 10.0f);
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, u);
        lua_rawset(L, -3);
        lua_pushstring(L, "name");
        lua_pushstring(L, name.c_str());
        lua_rawset(L, -3);
        lua_pushvalue(L, -1);
        u->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        lua_setglobal(L, name.c_str());
        units.push_back(u);
        return u;
    };
    Unit* ward = make("ward", 1);
    Unit* other = make("other", 0);
    Unit* a = make("a", 2);
    Unit* b = make("b", 0);
    Unit* c = make("c", 1);
    Unit* d = make("d", 0);
    const auto guards = [&](const std::string& of) {
        const std::string code = "names = '' for _, u in ipairs(moho.unit_methods.GetGuards(" + of +
                                 ")) do names = names .. u.name end";
        run_lua(L, code.c_str());
        lua_getglobal(L, "names");
        std::string names = lua_tostring(L, -1);
        lua_pop(L, 1);
        return names;
    };
    CHECK(guards("ward").empty());

    d->push_command(guard(ward, 1), true);
    b->push_command(guard(ward, 2), true);
    c->push_command(guard(ward, 3), true);
    a->push_command(guard(ward, 4), true);
    CHECK(guards("ward") == "abcd");
    CHECK(guards("other").empty());

    UnitCommand move;
    move.type = CommandType::Move;
    move.command_id = 5;
    b->push_command(move, true);
    b->push_command(guard(ward, 6), false);
    CHECK(guards("ward") == "acd");
    osc::sim::SimContext ctx = sim.sim_context();
    ctx.L = L;
    b->remove_command(5, ctx);
    CHECK(guards("ward") == "abcd");

    UnitCommand attack;
    attack.type = CommandType::Attack;
    attack.from_guard = true;
    attack.command_id = 10;
    attack.insert_before = 6;
    attack.leash_anchor_id = ward->entity_id();
    b->insert_command(attack);
    REQUIRE(b->command_queue().front().command_id == 10);
    CHECK(guards("ward") == "abcd");

    c->push_command(guard(other, 7), true);
    CHECK(guards("ward") == "abd");
    CHECK(guards("other") == "c");
    c->push_command(guard(ward, 8), true);
    CHECK(guards("ward") == "abcd");

    d->push_command(guard(ward, 9), false);
    d->remove_command(1, ctx);
    CHECK(guards("ward") == "abcd");

    a->retarget_guard(ward->entity_id(), *other);
    CHECK(guards("ward") == "bcd");
    CHECK(guards("other") == "a");

    osc::sim::SimCallbackEntry cb;
    cb.func_name = osc::sim::kSetCommandTargetCallback;
    cb.args["Command"] = 9.0;
    cb.args["Target"] = static_cast<double>(other->entity_id().key());
    cb.args["X"] = 0.0;
    cb.args["Y"] = 0.0;
    cb.args["Z"] = 0.0;
    cb.unit_ids = {d->entity_id()};
    other->set_army(1); // an order moves only within its old target's army
    sim.submit_callback(cb);
    sim.tick();
    REQUIRE(d->guarded_unit_id() == other->entity_id());
    CHECK(guards("other") == "ad");

    Unit* e = make("e", 0);
    UnitCommand ahead;
    ahead.type = CommandType::Move;
    ahead.command_id = 11;
    e->push_command(ahead, true);
    UnitCommand structure = guard(ward, 12);
    structure.blueprint_id = "fac1";
    e->push_command(structure, false);
    e->retarget_guard(ward->entity_id(), *other);
    e->remove_command(11, ctx);
    CHECK(guards("other") == "ade");

    sim.entity_registry().invalidate_unit_indexes();
    CHECK(guards("other") == "ade");
    CHECK(guards("ward") == "bc");

    ward->mark_destroyed();
    CHECK(guards("ward") == "bc");
    b->mark_destroyed();
    CHECK(guards("ward") == "c");
}

namespace {

/// The tick in (from, to] on which the unit's guard, its order 1, gave way to its Move, order 2;
/// 0 if it hasn't.
int guard_gave_way(SimState& sim, const Unit& u, int from, int to) {
    for (int t = from + 1; t <= to; ++t) {
        sim.tick();
        if (heads(u, CommandType::Move, 2)) {
            return t;
        }
    }
    return 0;
}

UnitCommand sacrifice_to(const Unit& to, osc::u32 id) {
    UnitCommand c;
    c.type = CommandType::Sacrifice;
    c.target_id = to.entity_id();
    c.target_pos = to.position();
    c.command_id = id;
    return c;
}

} // namespace

TEST_CASE(
    "A guard ends once a transport has its ward, not while a factory holds it as it builds it",
    "[guard][guard_end]") {
    const std::string held = GENERATE("by a transport", "as it is built", "not at all");
    CAPTURE(held);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = walker(sim, 0, 50.0f, 50.0f);
    ward->set_motion_type("RULEUMT_Land");
    Unit* guard_unit = walker(sim, 0, 53.0f, 50.0f);
    guard_unit->push_command(guard(ward, 1), true);
    guard_unit->push_command(move_to(80.0f, 50.0f, 2), false);
    REQUIRE(guard_gave_way(sim, *guard_unit, 0, 3) == 0);
    if (held == "by a transport") {
        Unit* transport = still(sim, 0, 50.0f, 50.0f);
        transport->set_transport_capacity(10);
        ward->attach_to_transport(transport, sim.entity_registry(), g.L);
    } else if (held == "as it is built") {
        ward->set_is_being_built(true);
        ward->set_unit_state("Attached", true);
    }
    CHECK(guard_gave_way(sim, *guard_unit, 3, 30) == (held == "by a transport" ? 7 : 0));
}

TEST_CASE("A guard ends on its task's next run after its ward is killed, its death still playing, "
          "or taken out of the game: the next tick guarding an engineer, every 6 ticks guarding "
          "another unit",
          "[guard][guard_end]") {
    const bool every_tick = GENERATE(false, true);
    const std::string end = GENERATE("lives", "killed", "taken out");
    CAPTURE(every_tick, end);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = still(sim, 0, 50.0f, 50.0f);
    Unit* guard_unit = walker(sim, 0, 53.0f, 50.0f);
    if (every_tick) {
        ward->add_category("ENGINEER");
        guard_unit->add_category("ENGINEER");
        guard_unit->add_category("REPAIR");
        // Else a builder with nothing to help goes on to its next order
        ward->set_fuel_use_time(2.0f);
        ward->set_fuel_ratio(0.5f);
    }
    guard_unit->push_command(guard(ward, 1), true);
    guard_unit->push_command(move_to(80.0f, 50.0f, 2), false);
    REQUIRE(guard_gave_way(sim, *guard_unit, 0, 3) == 0);
    if (end == "killed") {
        ward->begin_dying();
    } else if (end == "taken out") {
        sim.entity_registry().destroy(*ward);
    }
    CHECK(guard_gave_way(sim, *guard_unit, 3, 15) == (end == "lives" ? 0 : every_tick ? 4 : 7));
}

TEST_CASE("An engineer on its walk up to a factory it guards walks on as the factory dies or is "
          "taken out of the game, and its guard ends there",
          "[guard][guard_end]") {
    const bool taken_out = GENERATE(false, true);
    CAPTURE(taken_out);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* factory = idle_factory(sim, 80.5f, 50.5f);
    Unit* eng = engineer_of(sim, 60.0f, 50.5f);
    eng->push_command(guard(factory, 1), true);
    eng->push_command(move_to(20.0f, 50.0f, 2), false);
    sim.tick();
    sim.tick();
    const osc::sim::Vector3 place = eng->navigator().goal();
    REQUIRE(eng->is_moving());
    if (taken_out) {
        sim.entity_registry().destroy(*factory);
    } else {
        factory->begin_dying();
    }
    tick_until([&] { sim.tick(); }, "the guard ends", 200,
               [&] { return heads(*eng, CommandType::Move, 2); });
    CHECK(std::hypot(eng->position().x - place.x, eng->position().z - place.z) < 1.5f);
}

TEST_CASE("The place an engineer walks to for its sacrifice is no place for another unit until its "
          "order ends",
          "[guard][sacrifice]") {
    const std::string first = GENERATE("walks", "stopped", "gone", "recipient gone");
    CAPTURE(first);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* pgen = generator(sim, 30.0f, 30.0f);
    pgen->set_health(50.0f);
    Unit* other = generator(sim, 30.0f, 30.0f);
    other->set_health(50.0f);
    Unit* a = engineer_of(sim, 14.5f, 30.5f);
    Unit* b = engineer_of(sim, 14.5f, 30.5f);
    a->push_command(sacrifice_to(*pgen, 1), true);
    sim.tick();
    REQUIRE(heads_for(*a, 28.5f, 30.5f));
    if (first == "stopped") {
        a->clear_commands();
        sim.tick();
    } else if (first == "gone") {
        sim.entity_registry().unregister_entity(a->entity_id());
    } else if (first == "recipient gone") {
        sim.entity_registry().unregister_entity(pgen->entity_id());
        tick_until([&] { sim.tick(); }, "its order ends", 200,
                   [&] { return a->command_queue().empty(); });
    }
    b->push_command(sacrifice_to(*other, 2), true);
    sim.tick();
    REQUIRE(b->navigator().busy());
    CHECK(heads_for(*b, 28.5f, 30.5f) == (first != "walks"));
}

TEST_CASE("A sacrifice with no place clear of its recipient reserves the recipient's own and walks "
          "to it",
          "[guard][sacrifice]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* yard = generator(sim, 60.5f, 60.5f);
    yard->set_skirt(40.0f, 40.0f, -19.5f, -19.5f);
    yard->set_health(50.0f);
    Unit* eng = engineer_of(sim, 20.5f, 60.5f);
    eng->push_command(sacrifice_to(*yard, 1), true);
    sim.tick();
    CHECK(heads_for(*eng, 60.5f, 60.5f));
    REQUIRE(eng->order_reservation().held);
    CHECK(eng->order_reservation().reserved.x0 == 60);
    CHECK(eng->order_reservation().reserved.z0 == 60);
}

TEST_CASE("A sacrifice to an enhancing unit begins only while the unit asks for resources",
          "[guard][sacrifice]") {
    struct Case {
        const char* what;
        bool order;
        bool state;
        bool asks;
        bool begins;
    };
    const Case c = GENERATE(Case{"enhancing order, asking", true, false, true, true},
                            Case{"enhancing order, its consumption off", true, false, false, false},
                            Case{"Enhancing state, asking", false, true, true, true},
                            Case{"Enhancing state, its consumption off", false, true, false, false},
                            Case{"not enhancing", false, false, false, true});
    CAPTURE(c.what);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* to = generator(sim, 30.0f, 30.0f);
    to->set_health(50.0f);
    to->set_enhancing(c.order);
    to->set_unit_state("Enhancing", c.state);
    to->economy().consumption_mass = 10.0;
    to->economy().consumption_energy = 100.0;
    to->economy().consumption_active = c.asks;
    Unit* eng = engineer_of(sim, 26.5f, 30.5f);
    eng->push_command(sacrifice_to(*to, 1), true);
    bool began = false;
    tick_until([&] { sim.tick(); }, "the sacrifice begins or its order ends", 120,
               [&] {
                   const auto& q = eng->command_queue();
                   began = began || (!q.empty() && q.front().started);
                   return began || q.empty();
               });
    CHECK(began == c.begins);
}

namespace {

/// A player's drag of order `id` of `u` onto `target`.
void move_order(SimState& sim, const Unit& u, osc::u32 id, const Unit& target) {
    osc::sim::SimCallbackEntry cb;
    cb.func_name = osc::sim::kSetCommandTargetCallback;
    cb.args["Command"] = static_cast<double>(id);
    cb.args["Target"] = static_cast<double>(target.entity_id().key());
    cb.unit_ids = {u.entity_id()};
    sim.run_sim_callback(cb);
}

void move_order(SimState& sim, const Unit& u, osc::u32 id, f32 x, f32 z) {
    osc::sim::SimCallbackEntry cb;
    cb.func_name = osc::sim::kSetCommandTargetCallback;
    cb.args["Command"] = static_cast<double>(id);
    cb.args["X"] = static_cast<double>(x);
    cb.args["Z"] = static_cast<double>(z);
    cb.unit_ids = {u.entity_id()};
    sim.run_sim_callback(cb);
}

} // namespace

TEST_CASE("A guard's repair turns to the unit its Guard is moved onto: it repairs one hurt, and "
          "ends on one whole",
          "[guard][guard_moved]") {
    const bool hurt = GENERATE(true, false);
    CAPTURE(hurt);
    LuaGuard g;
    with_repair_blueprints(g.L);
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = still(sim, 0, 50.0f, 50.0f);
    ward->set_unit_id("tank");
    ward->set_health(50.0f);
    Unit* next = still(sim, 0, 50.0f, 54.0f);
    next->set_unit_id("tank");
    if (hurt) {
        next->set_health(50.0f);
    }
    Unit* eng = engineer_of(sim, 53.0f, 50.0f);
    eng->push_command(guard(ward, 1), true);
    tick_until([&] { sim.tick(); }, "the guard repairs its ward", 20,
               [&] { return eng->repair_target_id() == ward->entity_id(); });
    const osc::f32 left = ward->health();
    move_order(sim, *eng, 1, *next);
    REQUIRE(handed_out(*eng));
    CHECK(handed_out(*eng)->type == CommandType::Repair);
    CHECK(handed_out(*eng)->target_id == next->entity_id());
    CHECK_FALSE(eng->repair_target_id() == ward->entity_id());
    if (hurt) {
        tick_until([&] { sim.tick(); }, "the guard repairs the unit", 20,
                   [&] { return eng->repair_target_id() == next->entity_id(); });
    } else {
        tick_until([&] { sim.tick(); }, "the guard's repair ends", 20,
                   [&] { return handed_out(*eng) == nullptr; });
        CHECK(eng->command_queue().front().target_id == next->entity_id());
    }
    CHECK(ward->health() == left);
}

TEST_CASE("A guard's capture, its Guard moved onto a unit of its own army, ends",
          "[guard][guard_moved]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = engineer_of(sim, 50.0f, 50.0f);
    const Unit* prize = still(sim, 1, 56.0f, 50.0f);
    Unit* next = still(sim, 0, 50.0f, 56.0f);
    Unit* eng = engineer_of(sim, 47.0f, 50.0f);
    eng->add_category("CAPTURE");
    UnitCommand capture;
    capture.type = CommandType::Capture;
    capture.target_id = prize->entity_id();
    capture.target_pos = prize->position();
    capture.command_id = 1;
    capture.from_guard = true;
    eng->push_command(capture, true);
    eng->push_command(guard(ward, 1), false);
    move_order(sim, *eng, 1, *next);
    REQUIRE(handed_out(*eng));
    CHECK(handed_out(*eng)->target_id == next->entity_id());
    tick_until([&] { sim.tick(); }, "the capture ends", 10,
               [&] { return handed_out(*eng) == nullptr; });
    CHECK(eng->command_queue().front().type == CommandType::Guard);
    CHECK(eng->command_queue().front().target_id == next->entity_id());
}

TEST_CASE("A guard's fight turns on the unit its Guard is moved onto, one of its own army",
          "[guard][guard_moved]") {
    const bool moved = GENERATE(true, false);
    CAPTURE(moved);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = still(sim, 0, 50.0f, 50.0f);
    const Unit* next = still(sim, 0, 53.0f, 53.0f);
    Unit* tank = armed(sim, 0, 55.0f, 50.0f);
    const Unit* enemy = still(sim, 1, 58.0f, 50.0f);
    tank->push_command(guard(ward, 1), true);
    tick_until([&] { sim.tick(); }, "the guard takes on the enemy", 20,
               [&] { return fight(*tank) != nullptr; });
    if (moved) {
        move_order(sim, *tank, 1, *next);
    }
    for (int t = 0; t < 10; ++t) {
        sim.tick();
    }
    const Unit* aim = moved ? next : enemy;
    REQUIRE(fight(*tank));
    CHECK(fight(*tank)->target_id == aim->entity_id());
    CHECK(tank->weapons().front()->target_entity_id == aim->entity_id());
}

TEST_CASE("A guard's fight, its Guard moved onto a unit, is leashed to that unit",
          "[guard][guard_moved]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* ward = still(sim, 0, 50.0f, 50.0f);
    const Unit* next = still(sim, 0, 53.0f, 53.0f);
    Unit* tank = armed(sim, 0, 55.0f, 50.0f);
    tank->set_guard_return_radius(20.0f);
    still(sim, 1, 58.0f, 50.0f);
    tank->push_command(guard(ward, 1), true);
    tick_until([&] { sim.tick(); }, "the guard's fight is leashed", 20,
               [&] { return fight(*tank) && fight(*tank)->leash_armed; });
    move_order(sim, *tank, 1, *next);
    ward->set_position({100.0f, 0.0f, 50.0f});
    for (int t = 0; t < 10; ++t) {
        sim.tick();
    }
    REQUIRE(fight(*tank));
    CHECK(fight(*tank)->target_id == next->entity_id());
}

TEST_CASE("A guard's fight ends as its Guard of a place is moved, and the guard goes on",
          "[guard][guard_moved]") {
    const bool moved = GENERATE(true, false);
    CAPTURE(moved);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* tank = armed(sim, 0, 55.0f, 50.0f);
    still(sim, 1, 58.0f, 50.0f);
    tank->push_command(guard(nullptr, 1, {55.0f, 0.0f, 50.0f}), true);
    tick_until([&] { sim.tick(); }, "the guard takes on the enemy", 20,
               [&] { return fight(*tank) != nullptr; });
    if (moved) {
        move_order(sim, *tank, 1, 20.0f, 50.0f);
    }
    for (int t = 0; t < 10; ++t) {
        sim.tick();
    }
    CHECK((fight(*tank) != nullptr) == !moved);
    if (moved) {
        REQUIRE_FALSE(tank->command_queue().empty());
        CHECK(tank->command_queue().front().type == CommandType::Guard);
        CHECK(tank->command_queue().front().target_pos.x == 20.0f);
    }
}
