#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "core/worker_pool.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "renderer/input_handler.hpp"
#include "sim/army_brain.hpp"
#include "sim/manipulator.hpp"
#include "sim/navigator.hpp"
#include "sim/prop.hpp"
#include "sim/prop_script.hpp"
#include "sim/saved_game.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/shield.hpp"
#include "sim/sim_state.hpp"
#include "sim/state_io.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "support/builder.hpp"
#include "support/target_bones.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using osc::sim::CommandType;
using osc::sim::EntityId;
using osc::sim::Prop;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::test::tick_until;

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

void flat(SimState& sim) {
    std::vector<osc::u16> heights(129 * 129, 0);
    osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    sim.build_pathfinding_grid();
    sim.build_spatial_grid();
}

Unit* walker(SimState& sim, osc::f32 x, osc::f32 z) {
    auto u = std::make_unique<Unit>();
    u->set_army(0);
    u->set_motion_type("RULEUMT_Land");
    u->set_max_speed(5.0f);
    u->set_position({x, 0.0f, z});
    Unit::Drive drive;
    drive.max_accel = 50.0f;
    u->set_drive(drive);
    u->add_command_cap("RULEUCC_Patrol");
    auto* raw = u.get();
    sim.entity_registry().register_entity(std::move(u));
    return raw;
}

osc::sim::UnitCommand patrol(osc::f32 x, osc::f32 z, osc::u32 id) {
    osc::sim::UnitCommand c;
    c.type = CommandType::Patrol;
    c.target_pos = {x, 0.0f, z};
    c.command_id = id;
    c.serial = id;
    return c;
}

void two_armies(SimState& sim) {
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");
    sim.set_fog_of_war("none");
    sim.set_victory_condition("sandbox");
}

Unit* engineer(SimState& sim, osc::f32 x, osc::f32 z) {
    Unit* u = walker(sim, x, z);
    u->add_category("PATROLHELPER");
    u->add_category("RECLAIM");
    return u;
}

osc::sim::CollisionShape box_shape(osc::f32 half_x, osc::f32 half_z) {
    osc::sim::CollisionShape s;
    s.type = osc::sim::CollisionShapeType::BOX;
    s.sx = half_x;
    s.sy = 0.25f;
    s.sz = half_z;
    return s;
}

Unit* still(SimState& sim, int army, osc::f32 x, osc::f32 z) {
    auto u = std::make_unique<Unit>();
    u->set_army(army);
    u->set_position({x, 0.0f, z});
    u->set_default_collision_shape(box_shape(0.25f, 0.25f));
    u->set_max_health(100.0f);
    u->set_health(100.0f);
    auto* raw = u.get();
    sim.entity_registry().register_entity(std::move(u));
    return raw;
}

Prop* rock(SimState& sim, osc::f32 x, osc::f32 z, osc::f32 mass, osc::f32 energy,
           bool reclaimable = true,
           const osc::sim::CollisionShape& shape = box_shape(0.25f, 0.25f)) {
    auto p = std::make_unique<Prop>();
    p->set_position({x, 0.0f, z});
    p->set_default_collision_shape(shape);
    p->reclaimable_category = reclaimable;
    p->reclaim_mass_max = mass;
    p->reclaim_energy_max = energy;
    auto* raw = p.get();
    sim.entity_registry().register_entity(std::move(p));
    return raw;
}

std::vector<EntityId> break_offs(SimState& sim, Unit& u, CommandType type, int ticks) {
    std::vector<EntityId> seen;
    bool was = false;
    for (int t = 0; t < ticks; ++t) {
        sim.tick();
        const auto& q = u.command_queue();
        const bool is = !q.empty() && q.front().from_patrol && q.front().type == type;
        if (is && !was) {
            seen.push_back(q.front().target_id);
        }
        was = is;
    }
    return seen;
}

void store(SimState& sim, double mass, double energy) {
    // Storage of 1000 each that outlives the economy's recount (the army
    // has no units with storage)
    sim.army_at(0)->set_extra_storage(1000.0, 1000.0);
    auto& economy = sim.army_at(0)->economy();
    economy.mass.stored = mass;
    economy.energy.stored = energy;
}

} // namespace

TEST_CASE("A patrol clicked once runs between the click and where it was given", "[patrol]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* u = walker(sim, 10.0f, 10.0f);
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({u->entity_id()});
    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = "RULEUCC_Patrol";
    REQUIRE(input.click_in_command_mode(sim, mode, 60.0f, 10.0f, false));
    bool there = false;
    bool back = false;
    tick_until(
        [&] {
            sim.tick();
            there |= u->position().x > 53.0f;
            back |= there && u->position().x < 17.0f;
        },
        "the patrol reaches the click and comes back", 600, [&] { return back; });
}

TEST_CASE("A patrol point added to a running patrol joins the loop after the last", "[patrol]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* u = walker(sim, 10.0f, 10.0f);
    u->push_command(patrol(60.0f, 10.0f, 1), true);
    u->push_command(patrol(60.0f, 60.0f, 2), false);
    tick_until([&] { sim.tick(); }, "the patrol reaches its first point", 400,
               [&] { return u->command_queue().front().command_id == 2; });
    u->push_command(patrol(10.0f, 60.0f, 3), false);
    REQUIRE(u->command_queue().size() == 3);
    CHECK(u->command_queue()[1].command_id == 3);
    CHECK(u->command_queue()[2].command_id == 1);
}

TEST_CASE("A patrol point added to a running patrol goes before its oldest by when made, not by id",
          "[patrol]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* u = walker(sim, 10.0f, 10.0f);
    const auto point = [](osc::f32 x, osc::f32 z, osc::u32 id, osc::u32 serial) {
        osc::sim::UnitCommand c = patrol(x, z, id);
        c.serial = serial;
        return c;
    };
    u->push_command(point(60.0f, 10.0f, 0x80000009u, 1), true);
    u->push_command(point(60.0f, 60.0f, 0x80000008u, 2), false);
    tick_until([&] { sim.tick(); }, "the patrol reaches its first point", 400,
               [&] { return u->command_queue().front().command_id == 0x80000008u; });
    u->push_command(point(10.0f, 60.0f, 0x80000007u, 3), false);
    REQUIRE(u->command_queue().size() == 3);
    CHECK(u->command_queue()[1].command_id == 0x80000007u);
    CHECK(u->command_queue()[2].command_id == 0x80000009u);
}

TEST_CASE("A queued patrol starts where the orders before it end even before they run",
          "[patrol]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* u = walker(sim, 10.0f, 10.0f);
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({u->entity_id()});
    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = "RULEUCC_Patrol";
    REQUIRE_FALSE(input.right_click_at(sim, 60.0f, 60.0f, false).empty());
    REQUIRE(input.click_in_command_mode(sim, mode, 90.0f, 60.0f, true));
    REQUIRE(input.click_in_command_mode(sim, mode, 90.0f, 90.0f, true));
    sim.tick();
    const auto& q = u->command_queue();
    REQUIRE(q.size() == 4);
    CHECK(q[0].type == CommandType::Move);
    CHECK(q[1].type == CommandType::Patrol);
    CHECK(q[1].target_pos.x == 60.0f);
    CHECK(q[1].target_pos.z == 60.0f);
    CHECK(q[3].target_pos.x == 90.0f);
    CHECK(q[3].target_pos.z == 90.0f);

    osc::sim::UnitCommand stop;
    stop.type = CommandType::Stop;
    sim.set_human_input_active(true);
    sim.route_player_command({u->entity_id()}, stop, true);
    sim.set_human_input_active(false);
    const osc::sim::Vector3 at = u->position();
    REQUIRE(input.click_in_command_mode(sim, mode, 30.0f, 10.0f, true));
    sim.tick();
    REQUIRE(q.size() == 2);
    const auto anchored = [&](const osc::sim::UnitCommand& c) {
        return c.target_pos.x == at.x && c.target_pos.z == at.z;
    };
    CHECK((anchored(q[0]) || anchored(q[1])));
}

TEST_CASE("A queued patrol starts where the last unit with orders ends them", "[patrol]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* busy = walker(sim, 10.0f, 10.0f);
    Unit* idle = walker(sim, 10.0f, 30.0f);
    osc::sim::UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {60.0f, 0.0f, 60.0f};
    busy->push_command(move, true);
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({busy->entity_id(), idle->entity_id()});
    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = "RULEUCC_Patrol";
    REQUIRE(input.click_in_command_mode(sim, mode, 90.0f, 10.0f, true));
    sim.tick();
    REQUIRE(idle->command_queue().size() == 2);
    CHECK(idle->command_queue()[0].target_pos.x == 60.0f);
    CHECK(idle->command_queue()[0].target_pos.z == 60.0f);
}

namespace {

/// A stationary factory that patrols: its moves and patrols are factory
/// commands, into its rally orders (SimState::route_player_command)
Unit* rally_factory(SimState& sim, osc::f32 x, osc::f32 z) {
    auto u = std::make_unique<Unit>();
    u->set_army(0);
    u->set_position({x, 0.0f, z});
    u->add_category("FACTORY");
    u->add_category("RALLYPOINT");
    u->add_command_cap("RULEUCC_Patrol");
    auto* raw = u.get();
    sim.entity_registry().register_entity(std::move(u));
    return raw;
}

/// Its rally orders, as "Move 40,10 Patrol 40,10 ..."
std::string rally_route(const Unit& factory) {
    std::string out;
    for (const auto& c : factory.rally_orders()) {
        out += out.empty() ? "" : " ";
        out += c.type == CommandType::Move     ? "Move"
               : c.type == CommandType::Patrol ? "Patrol"
                                               : "Other";
        out += " " + std::to_string(static_cast<int>(c.target_pos.x)) + "," +
               std::to_string(static_cast<int>(c.target_pos.z));
    }
    return out;
}

/// A factory selected in the patrol order's mode
struct FactoryPatrol {
    LuaGuard g;
    SimState sim{g.L, nullptr};
    Unit* factory = nullptr;
    osc::renderer::InputHandler input;
    osc::renderer::CommandMode mode;
    FactoryPatrol() {
        flat(sim);
        factory = rally_factory(sim, 10.0f, 10.0f);
        input.set_player_army(0);
        input.set_selected({factory->entity_id()});
        mode.mode = "order";
        mode.name = "RULEUCC_Patrol";
    }
    /// An exit click, then three Shift patrol clicks, each in its own beat
    /// or all in one
    void exit_and_patrol(bool beat_each) {
        REQUIRE_FALSE(input.right_click_at(sim, 40.0f, 10.0f, false).empty());
        const std::pair<osc::f32, osc::f32> points[] = {
            {40.0f, 40.0f}, {70.0f, 40.0f}, {70.0f, 70.0f}};
        for (const auto& [x, z] : points) {
            if (beat_each) {
                sim.tick();
            }
            REQUIRE(input.click_in_command_mode(sim, mode, x, z, true));
        }
        sim.tick();
    }
};

// Moho's patrol arm (IssuePatrolOrderForDrag) anchors a queued patrol on the
// last order of each unit's queue, a stationary unit's factory command queue
// (ResolveGroupMoveAnchorOrDetectPatrol): after the exit, one patrol at the
// exit, then the points, with none at the factory between them.
constexpr const char* kFactoryPatrol =
    "Move 40,10 Patrol 40,10 Patrol 40,40 Patrol 70,40 Patrol 70,70";

} // namespace

TEST_CASE("A queued patrol given to a factory starts where its rally orders end", "[patrol]") {
    FactoryPatrol t;
    t.exit_and_patrol(true);
    CHECK(rally_route(*t.factory) == kFactoryPatrol);
    CHECK(t.factory->command_queue().empty());
}

TEST_CASE("A factory's patrol clicked within one beat starts where its pending rally orders end",
          "[patrol]") {
    FactoryPatrol t;
    t.exit_and_patrol(false);
    CHECK(rally_route(*t.factory) == kFactoryPatrol);
}

TEST_CASE("A factory with builds queued anchors its patrol on its rally orders", "[patrol]") {
    // A build order from the UI has no place: neither it nor (0, 0) is the
    // anchor.
    FactoryPatrol t;
    osc::test::make_builder(t.g.L, *t.factory, "ueb0101", {"uel0101"});
    osc::sim::UnitCommand build;
    build.type = CommandType::BuildFactory;
    build.blueprint_id = "uel0101";
    t.factory->push_command(build, false);
    t.factory->push_command(build, false);
    t.factory->set_paused(true); // the builds stay queued
    t.exit_and_patrol(true);
    CHECK(rally_route(*t.factory) == kFactoryPatrol);
    CHECK(t.factory->command_queue().size() == 2);
}

TEST_CASE("A factory and mobile units given one patrol share one anchor", "[patrol]") {
    // Moho resolves the anchor over the whole selection for both halves, the
    // factory's factory command and the others' order.
    FactoryPatrol t;
    REQUIRE_FALSE(t.input.right_click_at(t.sim, 40.0f, 10.0f, false).empty());
    t.sim.tick();
    Unit* tank = walker(t.sim, 10.0f, 30.0f);
    t.input.set_selected({t.factory->entity_id(), tank->entity_id()});
    REQUIRE(t.input.click_in_command_mode(t.sim, t.mode, 70.0f, 70.0f, true));
    t.sim.tick();
    CHECK(rally_route(*t.factory) == "Move 40,10 Patrol 40,10 Patrol 70,70");
    const auto& q = tank->command_queue();
    REQUIRE(q.size() == 2);
    CHECK(q[0].target_pos.x == 40.0f);
    CHECK(q[0].target_pos.z == 10.0f);
    CHECK(q[1].target_pos.x == 70.0f);
    CHECK(q[1].target_pos.z == 70.0f);
}

namespace {

/// An air transport, flying, as retail's ferries are (TRANSPORTATION and AIR)
Unit* air_transport(SimState& sim, osc::f32 x, osc::f32 z) {
    Unit* u = walker(sim, x, z);
    u->set_position({x, 20.0f, z});
    u->set_motion_type("RULEUMT_Air");
    u->add_category("AIR");
    u->add_category("TRANSPORTATION");
    u->add_command_cap("RULEUCC_Transport");
    u->add_command_cap("RULEUCC_Ferry");
    return u;
}

/// A unit's orders, those not yet applied too, as Moho's UserCommandQueue
/// holds them: "Ferry 20,30 Ferry 80,60"
std::string queued_route(const SimState& sim, const Unit& u) {
    const auto queues = sim.queues_with_pending();
    const auto it = queues.find(u.entity_id());
    const std::vector<osc::sim::UnitCommand> orders =
        it != queues.end() ? it->second.orders
                           : std::vector<osc::sim::UnitCommand>(u.command_queue().begin(),
                                                                u.command_queue().end());
    std::string out;
    for (const auto& c : orders) {
        out += out.empty() ? "" : " ";
        out += c.type == CommandType::Ferry ? "Ferry" : "Other";
        out += " " + std::to_string(static_cast<int>(c.target_pos.x)) + "," +
               std::to_string(static_cast<int>(c.target_pos.z));
    }
    return out;
}

} // namespace

TEST_CASE("A ferry clicked once runs from its transports' mean position to the click",
          "[transport]") {
    // Moho's ferry arm (IssueFerryOrderForDrag) gives the selection's air
    // transports two orders: a Ferry at their mean position on the surface,
    // where they load, then one at the click, where they unload.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* a = air_transport(sim, 10.0f, 10.0f);
    Unit* b = air_transport(sim, 30.0f, 50.0f);
    Unit* tank = walker(sim, 90.0f, 90.0f);
    tank->set_motion_type("RULEUMT_Land");
    tank->add_command_cap("RULEUCC_Ferry");
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({a->entity_id(), b->entity_id(), tank->entity_id()});
    std::vector<osc::renderer::IssuedCommand> reported;
    osc::renderer::CommandModeHooks hooks;
    hooks.issued = [&](const osc::renderer::IssuedCommand& c) { reported.push_back(c); };
    input.set_command_mode_hooks(hooks);
    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = "RULEUCC_Ferry";
    const auto issued = input.click_in_command_mode(sim, mode, 80.0f, 60.0f, false);
    REQUIRE(issued);
    CHECK(queued_route(sim, *a) == "Ferry 20,30 Ferry 80,60");
    CHECK(queued_route(sim, *b) == "Ferry 20,30 Ferry 80,60");
    CHECK(queued_route(sim, *tank).empty());
    // The anchor is on the ground under the transports, not in the air.
    const auto queues = sim.queues_with_pending();
    REQUIRE(queues.count(a->entity_id()) == 1);
    CHECK(queues.at(a->entity_id()).orders.front().target_pos.y == 0.0f);
    // Each order tells OnCommandIssued (ISSUE_Command's UI_OnCommandIssued):
    // the anchor's replaced the queues, the click's is added behind it.
    REQUIRE(reported.size() == 1);
    CHECK(reported[0].type == "Ferry");
    CHECK(reported[0].clear);
    CHECK(reported[0].position.x == 20.0f);
    CHECK(reported[0].position.z == 30.0f);
    CHECK_FALSE(issued->clear);
    CHECK(issued->position.x == 80.0f);
    CHECK(issued->units == std::vector<EntityId>{a->entity_id(), b->entity_id()});
}

TEST_CASE("A Shift ferry click adds to the route its transports run; another transport makes the "
          "route start where they all are",
          "[transport]") {
    // Moho's ResolveGroupFerryAnchorOrDetectFerry: when every transport's
    // last order, issued or not yet applied, is a Ferry, the click alone is
    // issued. Otherwise the route starts at the mean of where each one's
    // orders end, or where it is when it has none.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* a = air_transport(sim, 10.0f, 10.0f);
    Unit* b = air_transport(sim, 30.0f, 50.0f);
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({a->entity_id(), b->entity_id()});
    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = "RULEUCC_Ferry";
    REQUIRE(input.click_in_command_mode(sim, mode, 80.0f, 60.0f, false));
    REQUIRE(input.click_in_command_mode(sim, mode, 90.0f, 90.0f, true));
    CHECK(queued_route(sim, *a) == "Ferry 20,30 Ferry 80,60 Ferry 90,90");
    CHECK(queued_route(sim, *b) == "Ferry 20,30 Ferry 80,60 Ferry 90,90");

    Unit* c = air_transport(sim, 60.0f, 30.0f);
    input.set_selected({a->entity_id(), b->entity_id(), c->entity_id()});
    REQUIRE(input.click_in_command_mode(sim, mode, 100.0f, 100.0f, true));
    CHECK(queued_route(sim, *a) == "Ferry 20,30 Ferry 80,60 Ferry 90,90 Ferry 80,70 Ferry 100,100");
    CHECK(queued_route(sim, *c) == "Ferry 80,70 Ferry 100,100");

    // With every route ending in a Ferry, a click without Shift is issued
    // alone too, and replaces them (the resolver has no Shift test, unlike
    // the patrol arm's).
    REQUIRE(input.click_in_command_mode(sim, mode, 40.0f, 40.0f, false));
    CHECK(queued_route(sim, *a) == "Ferry 40,40");
    CHECK(queued_route(sim, *c) == "Ferry 40,40");
}

TEST_CASE("A ferry route starts at the unit a transport's last order targets", "[transport]") {
    // Moho's resolver takes the position of the last order's target: the
    // unit it names, wherever it now is. A plain click clears the order, but
    // the route still starts there.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* t = air_transport(sim, 10.0f, 10.0f);
    const Unit* tank = still(sim, 0, 40.0f, 80.0f);
    osc::sim::UnitCommand guard;
    guard.type = CommandType::Guard;
    guard.target_id = tank->entity_id();
    t->push_command(guard, true);
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({t->entity_id()});
    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = "RULEUCC_Ferry";
    REQUIRE(input.click_in_command_mode(sim, mode, 100.0f, 10.0f, false));
    CHECK(queued_route(sim, *t) == "Ferry 40,80 Ferry 100,10");
}

TEST_CASE("A patrol breaks off to attack an enemy within its GuardScanRadius of the route",
          "[patrol]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* tank = walker(sim, 10.0f, 10.0f);
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 5.0f;
    tank->add_weapon(std::move(gun));
    tank->set_guard_scan_radius(20.0f);
    Unit* near = still(sim, 1, 40.0f, 25.0f);
    still(sim, 1, 70.0f, 40.0f);
    tank->push_command(patrol(100.0f, 10.0f, 1), true);
    const auto first = break_offs(sim, *tank, CommandType::Attack, 80);
    REQUIRE(first == std::vector<EntityId>{near->entity_id()});
    sim.entity_registry().unregister_entity(near->entity_id());
    const auto rest = break_offs(sim, *tank, CommandType::Attack, 300);
    CHECK(rest.empty());
    CHECK(tank->position().x > 95.0f);
}

TEST_CASE("A NeedUnpack patrol breaks off only for an enemy it can hit from where it stands",
          "[patrol]") {
    // FindBestEnemy: a NeedUnpack unit's candidate needs an Available firing
    // solution, so its patrol leaves alone what is within GuardScanRadius but
    // out of its weapon's reach.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* tank = walker(sim, 10.0f, 10.0f);
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 5.0f;
    tank->add_weapon(std::move(gun));
    tank->set_guard_scan_radius(20.0f);
    tank->set_need_unpack(true);
    still(sim, 1, 40.0f, 25.0f);
    Unit* on_route = still(sim, 1, 60.0f, 12.0f);
    tank->push_command(patrol(100.0f, 10.0f, 1), true);
    const auto seen = break_offs(sim, *tank, CommandType::Attack, 300);
    REQUIRE(!seen.empty());
    CHECK(seen.front() == on_route->entity_id());
}

TEST_CASE("A patrol's chase ends at GuardReturnRadius from where it broke off", "[patrol]") {
    // Moho's patrol task keeps where it broke off (GuardedPos), and the
    // acquire task's leash ends the attack once the unit, having reached its
    // target, is GuardReturnRadius from there.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* tank = walker(sim, 10.0f, 10.0f);
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 5.0f;
    gun->target_check_period = 3; // a patrol goes by its weapons' looks
    tank->add_weapon(std::move(gun));
    tank->set_guard_scan_radius(20.0f);
    tank->set_guard_return_radius(30.0f);
    Unit* runner = walker(sim, 22.0f, 18.0f);
    runner->set_army(1);
    runner->set_collision_shape(box_shape(0.25f, 0.25f));
    runner->set_max_speed(3.0f);
    osc::sim::UnitCommand away;
    away.type = CommandType::Move;
    away.target_pos = {22.0f, 0.0f, 120.0f};
    away.command_id = 9;
    runner->push_command(away, true);
    tank->push_command(patrol(100.0f, 10.0f, 1), true);
    const auto fighting = [&] {
        const auto& q = tank->command_queue();
        return !q.empty() && q.front().from_patrol && q.front().type == CommandType::Attack;
    };
    tick_until([&] { sim.tick(); }, "the patrol breaks off to chase the runner", 60, fighting);
    const osc::sim::Vector3 from = tank->command_queue().front().leash_anchor_pos;
    CHECK(std::hypot(from.x - tank->position().x, from.z - tank->position().z) < 1.0f);
    float farthest = 0;
    bool armed = false;
    tick_until(
        [&] {
            sim.tick();
            farthest =
                std::max(farthest, static_cast<float>(std::hypot(tank->position().x - from.x,
                                                                 tank->position().z - from.z)));
            armed = armed || (fighting() && tank->command_queue().front().leash_armed);
        },
        "the chase ends", 400, [&] { return !fighting(); });
    CHECK(armed);
    CHECK(farthest <= 32.0f);
    REQUIRE(!tank->command_queue().empty());
    CHECK(tank->command_queue().front().type == CommandType::Patrol);
}

TEST_CASE("A patrol goes for an enemy ahead on its route only within its GuardScanRadius",
          "[patrol]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* tank = walker(sim, 10.0f, 10.0f);
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 5.0f;
    tank->add_weapon(std::move(gun));
    still(sim, 1, 90.0f, 10.0f);
    tank->push_command(patrol(100.0f, 10.0f, 1), true);
    tick_until([&] { sim.tick(); }, "the patrol breaks off", 300,
               [&] { return tank->command_queue().front().from_patrol; });
    REQUIRE(tank->command_queue().front().type == CommandType::Attack);
    CHECK(tank->position().x >= 65.0f);
}

TEST_CASE("A patrolling engineer reclaims a RECLAIMABLE prop on its route once a leg", "[patrol]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    rock(sim, 30.0f, 12.0f, 1.0f, 0.0f, false);
    const EntityId stone = rock(sim, 50.0f, 14.0f, 1.0f, 0.0f)->entity_id();
    eng->push_command(patrol(90.0f, 10.0f, 1), true);
    const auto seen = break_offs(sim, *eng, CommandType::Reclaim, 400);
    CHECK(seen == std::vector<EntityId>{stone});
}

TEST_CASE("A patrol's search finds a prop by its shape in the search box, not by where it stands",
          "[patrol]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    eng->set_guard_scan_radius(10.0f);
    // The box reaches z = 20 at x = 50: a box 1.5 deep at z = 21 reaches into it; one at z = 18
    // whose shape lies 4 beyond it doesn't.
    const bool standing_inside = GENERATE(false, true);
    CAPTURE(standing_inside);
    osc::sim::CollisionShape offset = box_shape(1.0f, 1.0f);
    offset.cz = 4.0f;
    const EntityId stone =
        (standing_inside ? rock(sim, 50.0f, 18.0f, 1.0f, 0.0f, true, offset)
                         : rock(sim, 50.0f, 21.0f, 1.0f, 0.0f, true, box_shape(1.5f, 1.5f)))
            ->entity_id();
    eng->push_command(patrol(90.0f, 10.0f, 1), true);
    const auto seen = break_offs(sim, *eng, CommandType::Reclaim, 400);
    if (standing_inside) {
        CHECK(seen.empty());
    } else {
        CHECK(seen == std::vector<EntityId>{stone});
    }
}

TEST_CASE("Of two props as near, a patrol reclaims the one its search finds first", "[patrol]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    // Mirrored about the leg; the later one's cells come first, a row nearer z = 0.
    const EntityId upper = rock(sim, 60.0f, 12.0f, 1.0f, 0.0f)->entity_id();
    const EntityId lower = rock(sim, 60.0f, 8.0f, 1.0f, 0.0f)->entity_id();
    REQUIRE(upper < lower);
    eng->push_command(patrol(90.0f, 10.0f, 1), true);
    const auto seen = break_offs(sim, *eng, CommandType::Reclaim, 400);
    REQUIRE_FALSE(seen.empty());
    CHECK(seen.front() == lower);
}

TEST_CASE("A patrol back from reclaiming looks for the next prop at once", "[patrol]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    rock(sim, 30.0f, 14.0f, 1.0f, 0.0f);
    rock(sim, 24.0f, 14.0f, 1.0f, 0.0f);
    eng->push_command(patrol(90.0f, 10.0f, 1), true);
    const auto patrolling = [&] { return !eng->command_queue().front().from_patrol; };
    tick_until([&] { sim.tick(); }, "the patrol breaks off", 400, [&] { return !patrolling(); });
    tick_until([&] { sim.tick(); }, "the patrol is back from reclaiming", 400, patrolling);
    const auto claimed = [&] { return eng->command_queue().back().patrol_claimed.size(); };
    const int heading_on = tick_until([&] { sim.tick(); }, "the patrol claims the next prop", 400,
                                      [&] { return !patrolling() || claimed() >= 2; });
    CHECK(claimed() == 2);
    CHECK(heading_on == 0);
}

TEST_CASE("A patrol leg looks over all of itself, behind the unit too", "[patrol]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    eng->push_command(patrol(110.0f, 10.0f, 1), true);
    tick_until([&] { sim.tick(); }, "the patrol passes x 70", 400,
               [&] { return eng->position().x >= 70.0f; });
    Prop* behind = rock(sim, 12.0f, 14.0f, 1.0f, 0.0f);
    CHECK(break_offs(sim, *eng, CommandType::Reclaim, 7) ==
          std::vector<EntityId>{behind->entity_id()});
}

TEST_CASE("A patrol's break-off starts 6 ticks after the patrol looked", "[patrol]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    rock(sim, 30.0f, 14.0f, 1.0f, 0.0f);
    eng->push_command(patrol(90.0f, 10.0f, 1), true);
    tick_until([&] { sim.tick(); }, "the patrol breaks off", 24,
               [&] { return eng->command_queue().front().from_patrol; });
    std::vector<bool> walking;
    for (int t = 0; t < 6; ++t) {
        sim.tick();
        walking.push_back(eng->command_queue().front().approached);
    }
    CHECK(walking == std::vector<bool>{false, false, false, false, false, true});
}

TEST_CASE("A patrol back from an attack picks from the enemies there were before it", "[patrol]") {
    // Moho's CUnitPatrolTask::FindTarget reads the unit's mBlipsInRange, and no weapon renews that
    // through an attack: what came meanwhile is found a look later, 6 ticks on.
    const bool came_later = GENERATE(false, true);
    INFO("the second enemy came " << (came_later ? "during" : "before") << " the attack");
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* tank = walker(sim, 10.0f, 10.0f);
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 15.0f;
    gun->fire_clock = 100000;
    gun->target_check_period = 3;
    gun->auto_initiate_attack_command = true;
    tank->add_weapon(std::move(gun));
    tank->set_guard_scan_radius(20.0f);
    Unit* first = still(sim, 1, 18.0f, 12.0f);
    Unit* second = came_later ? nullptr : still(sim, 1, 24.0f, 12.0f);
    tank->push_command(patrol(100.0f, 10.0f, 1), true);
    const auto attacks = [&](const Unit* enemy) {
        const auto& head = tank->command_queue().front();
        return head.from_patrol && head.type == CommandType::Attack &&
               head.target_id == enemy->entity_id();
    };
    tick_until([&] { sim.tick(); }, "the patrol breaks off", 30, [&] { return attacks(first); });
    for (int t = 0; t < 12; ++t) sim.tick();
    if (came_later) second = still(sim, 1, 24.0f, 12.0f);
    for (int t = 0; t < 6; ++t) sim.tick();
    REQUIRE(attacks(first));
    first->begin_dying();
    sim.tick();
    CHECK(attacks(second) == !came_later);
    for (int t = 0; t < 5; ++t) sim.tick();
    CHECK(attacks(second) == !came_later);
    sim.tick();
    CHECK(attacks(second));
}

TEST_CASE("The enemies a patrol picks from are saved with its unit", "[patrol][savegame]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* tank = walker(sim, 10.0f, 10.0f);
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 5.0f;
    gun->target_check_period = 3;
    tank->add_weapon(std::move(gun));
    tank->set_guard_scan_radius(20.0f);
    still(sim, 1, 18.0f, 12.0f);
    still(sim, 1, 24.0f, 12.0f);
    still(sim, 1, 50.0f, 12.0f); // past its GuardScanRadius
    for (int t = 0; t < 4; ++t) sim.tick();
    const auto seen = tank->near_enemies_seen();
    CHECK(seen.first == 4); // its weapon looks at 1, 4, 7
    CHECK(seen.second == 2);

    std::vector<osc::u8> bytes;
    osc::sim::StateWriter w(bytes);
    osc::sim::StateIO::save(w, *tank);
    Unit back;
    osc::sim::StateReader r(bytes);
    osc::sim::StateIO::load(r, back, sim);
    CHECK(back.near_enemies_seen() == seen);
    std::vector<osc::u8> again; // the ids too
    osc::sim::StateWriter w2(again);
    osc::sim::StateIO::save(w2, back);
    CHECK(again == bytes);
}

TEST_CASE("A patrolling engineer reclaims a still enemy at half its distance's weight",
          "[patrol]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    rock(sim, 30.0f, 10.0f, 1.0f, 0.0f);
    Unit* enemy = still(sim, 1, 36.0f, 10.0f);
    enemy->add_category("RECLAIMABLE");
    eng->push_command(patrol(90.0f, 10.0f, 1), true);
    const auto seen = break_offs(sim, *eng, CommandType::Reclaim, 3);
    CHECK(seen == std::vector<EntityId>{enemy->entity_id()});
}

TEST_CASE("A patrol picks a target point on an enemy it breaks off to reclaim as it breaks off, "
          "none on a prop or an ally it repairs",
          "[patrol][targetpoints]") {
    const osc::sim::BoneData bones = osc::test::two_target_bones();
    for (const std::string work : {"enemy", "enemy without target bones", "prop", "ally"}) {
        CAPTURE(work);
        LuaGuard g;
        SimState sim(g.L, nullptr);
        flat(sim);
        two_armies(sim);
        sim.random().set_mt19937(true);
        sim.random().seed(1);
        Unit* eng = engineer(sim, 10.0f, 10.0f);
        if (work == "prop") {
            rock(sim, 36.0f, 10.0f, 1.0f, 0.0f);
        } else {
            Unit* u = still(sim, work == "ally" ? 0 : 1, 36.0f, 10.0f);
            u->add_category("RECLAIMABLE");
            if (work != "enemy without target bones") {
                u->set_bone_data(&bones);
            }
            if (work == "ally") {
                u->set_health(50.0f);
                store(sim, 900.0, 900.0);
            }
        }
        eng->push_command(patrol(90.0f, 10.0f, 1), true);
        osc::u64 drawn = 0;
        tick_until(
            [&] {
                drawn = sim.random().words_drawn();
                sim.tick();
            },
            "the patrol breaks off", 12, [&] { return eng->command_queue().front().from_patrol; });
        const osc::u64 picks = work == "enemy" ? 1 : 0;
        CHECK(sim.random().words_drawn() - drawn == picks);
        for (int t = 0; t < 10; ++t) {
            sim.tick();
        }
        CHECK(sim.random().words_drawn() == picks);
    }
}

TEST_CASE("A patrolling engineer repairs a damaged ally only with both stores nearly full",
          "[patrol]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    Unit* ally = still(sim, 0, 30.0f, 14.0f);
    ally->set_health(50.0f);
    eng->push_command(patrol(90.0f, 10.0f, 1), true);
    store(sim, 900.0, 100.0);
    CHECK(break_offs(sim, *eng, CommandType::Repair, 12).empty());
    store(sim, 900.0, 900.0);
    CHECK(break_offs(sim, *eng, CommandType::Repair, 12) ==
          std::vector<EntityId>{ally->entity_id()});
}

TEST_CASE("A patrolling engineer leaves a prop of a resource it has no room for", "[patrol]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    rock(sim, 25.0f, 10.0f, 1.0f, 0.0f);
    Prop* tree = rock(sim, 40.0f, 10.0f, 0.0f, 1.0f);
    eng->push_command(patrol(90.0f, 10.0f, 1), true);
    store(sim, 900.0, 100.0);
    CHECK(break_offs(sim, *eng, CommandType::Reclaim, 3) ==
          std::vector<EntityId>{tree->entity_id()});
}

TEST_CASE("A patrol point added while the patrol has broken off joins the loop", "[patrol]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    eng->push_command(patrol(60.0f, 10.0f, 1), true);
    eng->push_command(patrol(60.0f, 60.0f, 2), false);
    tick_until([&] { sim.tick(); }, "the patrol reaches its first point", 400,
               [&] { return eng->command_queue().front().command_id == 2; });
    rock(sim, 62.0f, 40.0f, 1.0f, 0.0f);
    tick_until([&] { sim.tick(); }, "the patrol breaks off for the rock", 24,
               [&] { return eng->command_queue().front().from_patrol; });
    eng->push_command(patrol(10.0f, 60.0f, 3), false);
    const auto& q = eng->command_queue();
    REQUIRE(q.size() == 4);
    CHECK(q[1].command_id == 2);
    CHECK(q[2].command_id == 3);
    CHECK(q[3].command_id == 1);
}

TEST_CASE("A patrol point moved while the patrol has broken off moves, before its tick too",
          "[patrol][order_edit]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    eng->push_command(patrol(60.0f, 10.0f, 1), true);
    eng->push_command(patrol(60.0f, 60.0f, 2), false);
    tick_until([&] { sim.tick(); }, "the patrol reaches its first point", 400,
               [&] { return eng->command_queue().front().command_id == 2; });
    rock(sim, 62.0f, 40.0f, 1.0f, 0.0f);
    tick_until([&] { sim.tick(); }, "the patrol breaks off for the rock", 24,
               [&] { return eng->command_queue().front().from_patrol; });
    osc::sim::SimCallbackEntry cb;
    cb.func_name = osc::sim::kSetCommandTargetCallback;
    cb.args["Command"] = 2.0;
    cb.args["X"] = 20.0;
    cb.args["Z"] = 60.0;
    cb.unit_ids = {eng->entity_id()};
    sim.submit_callback(cb);
    const auto leg_x = [](const auto& orders) {
        for (const auto& c : orders) {
            if (c.command_id == 2 && !c.from_patrol) {
                return c.target_pos.x;
            }
        }
        return -1.0f;
    };
    const auto pending = sim.queues_with_pending();
    REQUIRE(pending.count(eng->entity_id()) == 1);
    CHECK(leg_x(pending.at(eng->entity_id()).orders) == 20.0f);
    sim.tick();
    CHECK(leg_x(eng->command_queue()) == 20.0f);
}

TEST_CASE("The speed-through flag comes from a unit's orders, past the tasks its patrol or guard "
          "hands out",
          "[patrol][guard][speed_through]") {
    const bool guard = GENERATE(false, true);
    const bool handed_out = GENERATE(false, true);
    const CommandType task_type = GENERATE(CommandType::Attack, CommandType::Reclaim);
    const bool order_behind = GENERATE(false, true);
    CAPTURE(guard, handed_out, task_type, order_behind);
    Unit unit;
    osc::sim::UnitCommand task;
    task.type = task_type;
    task.from_patrol = handed_out && !guard;
    task.from_guard = handed_out && guard;
    unit.push_command(task, true);
    osc::sim::UnitCommand order = patrol(60.0f, 10.0f, 1);
    if (guard) {
        order.type = CommandType::Guard;
    }
    unit.push_command(order, false);
    if (order_behind) {
        osc::sim::UnitCommand move;
        move.type = CommandType::Move;
        move.target_pos = {60.0f, 0.0f, 60.0f};
        unit.push_command(move, false);
    }
    const bool expected = handed_out ? order_behind : task_type == CommandType::Attack;
    CHECK(unit.navigator().speed_through_goal() == expected);
}

TEST_CASE("A patrol that breaks off to reclaim walks to the prop at speed only with a leg after "
          "this one",
          "[patrol][speed_through]") {
    const bool two_legs = GENERATE(false, true);
    CAPTURE(two_legs);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    rock(sim, 30.0f, 14.0f, 1.0f, 0.0f);
    eng->push_command(patrol(90.0f, 10.0f, 1), true);
    if (two_legs) {
        eng->push_command(patrol(10.0f, 10.0f, 2), false);
    }
    tick_until([&] { sim.tick(); }, "the patrol sets out for the rock", 40,
               [&] {
                   const auto& head = eng->command_queue().front();
                   return head.from_patrol && head.approached;
               });
    CHECK(eng->navigator().speed_through_goal() == two_legs);
}

TEST_CASE("A unit that broke off its patrol is still Patrolling", "[patrol][lua]") {
    osc::lua::LuaState lua;
    SimState sim(lua.raw(), nullptr);
    osc::lua::register_moho_bindings(lua, sim);
    Unit unit;
    osc::sim::UnitCommand reclaim;
    reclaim.type = CommandType::Reclaim;
    reclaim.from_patrol = true;
    unit.push_command(reclaim, true);
    unit.push_command(patrol(60.0f, 10.0f, 1), false);
    lua_State* L = lua.raw();
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, &unit);
    lua_rawset(L, -3);
    lua_setglobal(L, "unit");
    const auto r = lua.do_string(R"(
        if not moho.unit_methods.IsUnitState(unit, 'Patrolling') then error('not patrolling') end
    )");
    if (!r) {
        FAIL(r.error().message);
    }
}

TEST_CASE("A patrol broken off to reclaim plays on the same after a restore",
          "[patrol][savegame][sync]") {
    const auto world = [](SimState& sim, lua_State* L) {
        flat(sim);
        two_armies(sim);
        lua_newtable(L);
        lua_pushstring(L, "/rock_prop.bp");
        lua_newtable(L);
        lua_pushstring(L, "Categories");
        lua_newtable(L);
        lua_pushstring(L, "RECLAIMABLE");
        lua_rawseti(L, -2, 1);
        lua_rawset(L, -3);
        lua_pushstring(L, "Economy");
        lua_newtable(L);
        lua_pushstring(L, "ReclaimMassMax");
        lua_pushnumber(L, 1);
        lua_rawset(L, -3);
        lua_rawset(L, -3);
        lua_rawset(L, -3);
        lua_setglobal(L, "__blueprints");
        Unit* eng = engineer(sim, 10.0f, 10.0f);
        for (const osc::f32 x : {30.0f, 50.0f, 70.0f}) {
            Prop* p = rock(sim, x, 14.0f, 0.0f, 0.0f, false);
            p->set_blueprint_id("/rock_prop.bp");
            osc::sim::read_prop_blueprint(L, *p);
        }
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 31;
        sim.set_game_setup(game);
        eng->push_command(patrol(90.0f, 10.0f, 1), true);
        eng->push_command(patrol(10.0f, 10.0f, 2), false);
        return eng->entity_id();
    };
    LuaGuard ga;
    SimState a(ga.L, nullptr);
    a.set_seed(31);
    const EntityId id = world(a, ga.L);
    a.set_recording(true);
    const auto* eng = static_cast<const Unit*>(a.entity_registry().find(id));
    tick_until([&] { a.tick(); }, "the patrol claims two props", 400,
               [&] { return eng->command_queue()[1].patrol_claimed.size() == 2; });
    const osc::sim::SavedGame save = osc::sim::save_game(a, "patrolling");
    bool moved = false;
    for (int t = 0; t < 300; ++t) {
        a.tick();
        moved = moved || eng->is_moving();
    }
    CHECK(moved);

    LuaGuard gb;
    SimState b(gb.L, nullptr);
    b.set_seed(31);
    REQUIRE(world(b, gb.L) == id);
    const std::string err = osc::sim::load_snapshot(b, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    b.adopt_history(save.game);
    for (int t = 0; t < 300; ++t) {
        b.tick();
    }
    CHECK(b.compute_sync_checksum() == a.compute_sync_checksum());
}

TEST_CASE("An attack-move goes for an enemy near its route, then ends where it arrives",
          "[patrol][attack-move]") {
    // Moho's AggressiveMove: one leg of its patrol task, the order removed
    // when the leg is done.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* tank = walker(sim, 10.0f, 10.0f);
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 5.0f;
    tank->add_weapon(std::move(gun));
    tank->set_guard_scan_radius(20.0f);
    Unit* near = still(sim, 1, 50.0f, 22.0f);
    osc::sim::UnitCommand go;
    go.type = CommandType::AggressiveMove;
    go.target_pos = {100.0f, 0.0f, 10.0f};
    go.command_id = 1;
    tank->push_command(go, true);
    const auto seen = break_offs(sim, *tank, CommandType::Attack, 120);
    REQUIRE(seen == std::vector<EntityId>{near->entity_id()});
    sim.entity_registry().unregister_entity(near->entity_id());
    tick_until([&] { sim.tick(); }, "the attack-move ends", 400,
               [&] { return tank->command_queue().empty(); });
    CHECK(tank->position().x > 95.0f);
}

TEST_CASE("A commander on attack-move leaves the reclaiming to others; on patrol it reclaims",
          "[patrol][attack-move]") {
    // Moho's patrol task in formation, as an attack-move's always is: COMMAND
    // and SUBCOMMANDER units skip the helpers' sweep.
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* acu = engineer(sim, 10.0f, 10.0f);
    acu->add_category("COMMAND");
    const EntityId stone = rock(sim, 50.0f, 14.0f, 1.0f, 0.0f)->entity_id();
    osc::sim::UnitCommand go;
    go.type = CommandType::AggressiveMove;
    go.target_pos = {90.0f, 0.0f, 10.0f};
    go.command_id = 1;
    acu->push_command(go, true);
    CHECK(break_offs(sim, *acu, CommandType::Reclaim, 300).empty());

    acu->push_command(patrol(10.0f, 10.0f, 2), true);
    CHECK(break_offs(sim, *acu, CommandType::Reclaim, 300) == std::vector<EntityId>{stone});
}

TEST_CASE("A commander that patrols or attack-moves with a formation reclaims on the way",
          "[patrol][attack-move][formation]") {
    // Moho's dispatch makes these patrol tasks not mInFormation.
    const CommandType type = GENERATE(CommandType::Patrol, CommandType::AggressiveMove);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* acu = engineer(sim, 10.0f, 10.0f);
    acu->add_category("COMMAND");
    const EntityId stone = rock(sim, 50.0f, 14.0f, 1.0f, 0.0f)->entity_id();
    osc::sim::UnitCommand go;
    go.type = type;
    go.target_pos = {90.0f, 0.0f, 10.0f};
    go.command_id = 1;
    go.formation = "AttackFormation";
    go.formed = true;
    acu->push_command(go, true);
    CHECK(break_offs(sim, *acu, CommandType::Reclaim, 300) == std::vector<EntityId>{stone});
}

TEST_CASE("A support commander on attack-move leaves the reclaiming to others, as retail's "
          "SUBCOMMANDER or FAF's SACU_BEHAVIOR",
          "[patrol][attack-move]") {
    for (const char* category : {"SUBCOMMANDER", "SACU_BEHAVIOR"}) {
        CAPTURE(category);
        LuaGuard g;
        SimState sim(g.L, nullptr);
        flat(sim);
        two_armies(sim);
        Unit* sacu = engineer(sim, 10.0f, 10.0f);
        sacu->add_category(category);
        const EntityId stone = rock(sim, 50.0f, 14.0f, 1.0f, 0.0f)->entity_id();
        osc::sim::UnitCommand go;
        go.type = CommandType::AggressiveMove;
        go.target_pos = {90.0f, 0.0f, 10.0f};
        go.command_id = 1;
        sacu->push_command(go, true);
        CHECK(break_offs(sim, *sacu, CommandType::Reclaim, 300).empty());

        sacu->push_command(patrol(10.0f, 10.0f, 2), true);
        CHECK(break_offs(sim, *sacu, CommandType::Reclaim, 300) == std::vector<EntityId>{stone});
    }
}

TEST_CASE("An Attack on bare ground attack-moves a mobile unit on ReturnFire, and not others",
          "[patrol][attack-move]") {
    // Moho's SplitSelectionForAggressiveMove (the UI's RULEUCC_Attack arm).
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eager = walker(sim, 10.0f, 10.0f);
    Unit* holding = walker(sim, 10.0f, 30.0f);
    for (Unit* u : {eager, holding}) {
        u->add_command_cap("RULEUCC_Attack");
        u->set_motion_type("RULEUMT_Land"); // mobile
    }
    holding->set_fire_state(1); // HoldFire
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({eager->entity_id(), holding->entity_id()});
    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = "RULEUCC_Attack";
    REQUIRE(input.click_in_command_mode(sim, mode, 90.0f, 60.0f, false));
    sim.tick();
    REQUIRE(!eager->command_queue().empty());
    CHECK(eager->command_queue().front().type == CommandType::AggressiveMove);
    CHECK(eager->command_queue().front().target_pos.x == 90.0f);
    for (const auto& c : holding->command_queue()) {
        CHECK(c.type != CommandType::AggressiveMove);
    }
}

TEST_CASE("Reclaim takes only what Moho lets it reclaim", "[reclaim]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    const auto takes = [&](const osc::sim::Entity& target) {
        osc::sim::UnitCommand reclaim;
        reclaim.type = CommandType::Reclaim;
        reclaim.target_id = target.entity_id();
        return sim.route_command({eng->entity_id()}, reclaim, true) != 0;
    };
    Unit* acu = still(sim, 1, 20.0f, 10.0f);
    CHECK_FALSE(takes(*acu));
    Unit* tank = still(sim, 1, 20.0f, 20.0f);
    tank->add_category("RECLAIMABLE");
    CHECK(takes(*tank));
    tank->set_reclaimable(false);
    CHECK_FALSE(takes(*tank));
    Unit* plane = still(sim, 1, 20.0f, 30.0f);
    plane->add_category("RECLAIMABLE");
    plane->set_layer("Air");
    CHECK_FALSE(takes(*plane));
    Unit* frame = still(sim, 1, 20.0f, 40.0f);
    frame->set_is_being_built(true);
    CHECK(takes(*frame));
    CHECK_FALSE(takes(*rock(sim, 30.0f, 10.0f, 5.0f, 0.0f, false)));
    CHECK(takes(*rock(sim, 30.0f, 20.0f, 5.0f, 0.0f)));
}

TEST_CASE("A queued Reclaim of what is not RECLAIMABLE is dropped", "[reclaim]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    eng->set_build_rate(10.0f);
    eng->set_max_build_distance(5.0f);
    Prop* bridge = rock(sim, 12.0f, 10.0f, 5.0f, 0.0f, false);
    lua_newtable(g.L);
    lua_pushstring(g.L, "MaxMassReclaim");
    lua_pushnumber(g.L, 500);
    lua_rawset(g.L, -3);
    bridge->set_lua_table_ref(luaL_ref(g.L, LUA_REGISTRYINDEX));
    osc::sim::UnitCommand reclaim;
    reclaim.type = CommandType::Reclaim;
    reclaim.target_id = bridge->entity_id();
    eng->push_command(reclaim, true);
    sim.tick();
    CHECK(eng->command_queue().empty());
    CHECK_FALSE(eng->is_reclaiming());
    CHECK(bridge->fraction_complete() == 1.0f);
}

TEST_CASE("The reclaim cursor and right-click pass over what is not RECLAIMABLE", "[reclaim]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    eng->add_command_cap("RULEUCC_Reclaim");
    eng->add_command_cap("RULEUCC_Move");
    rock(sim, 40.0f, 10.0f, 5.0f, 0.0f, false);
    still(sim, 1, 40.0f, 40.0f);
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({eng->entity_id()});
    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = "RULEUCC_Reclaim";
    CHECK_FALSE(input.click_in_command_mode(sim, mode, 40.0f, 10.0f, false));
    CHECK_FALSE(input.click_in_command_mode(sim, mode, 40.0f, 40.0f, false));
    const auto orders = input.right_click_orders(sim, 40.0f, 10.0f);
    REQUIRE(orders.size() == 1);
    CHECK(orders.front().first.type == CommandType::Move);
    rock(sim, 60.0f, 10.0f, 5.0f, 0.0f);
    CHECK(input.click_in_command_mode(sim, mode, 60.0f, 10.0f, false));
}

TEST_CASE("An upgrade's unfinished unit is hovered as the structure upgrading", "[hover]") {
    LuaGuard g;
    osc::blueprints::BlueprintStore store(g.L);
    for (const char* bp : {"return {BlueprintId = 'tier1', General = {UpgradesFrom = 'none'}}",
                           "return {BlueprintId = 'tier2', General = {UpgradesFrom = 'tier1'}}"}) {
        REQUIRE(luaL_loadbuffer(g.L, bp, std::strlen(bp), "bp") == 0);
        REQUIRE(lua_pcall(g.L, 0, 1, 0) == 0);
        store.register_blueprint(g.L, osc::blueprints::BlueprintType::Unit, lua_gettop(g.L));
        lua_pop(g.L, 1);
    }
    SimState sim(g.L, &store);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    eng->add_command_cap("RULEUCC_Repair");
    eng->add_command_cap("RULEUCC_Guard");
    eng->add_command_cap("RULEUCC_Move");
    Unit* old = still(sim, 0, 40.0f, 40.0f);
    old->set_blueprint_id("tier1");
    old->set_size_xz(4.0f, 4.0f);
    old->set_size_y(1.0f);
    Unit* next = still(sim, 0, 40.0f, 40.0f);
    next->set_blueprint_id("tier2");
    next->set_size_xz(5.0f, 5.0f);
    next->set_size_y(3.0f);
    next->set_is_being_built(true);
    next->set_creator_id(old->entity_id());
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({eng->entity_id()});
    const auto orders = input.right_click_orders(sim, 40.0f, 40.0f);
    REQUIRE(orders.size() == 1);
    CHECK(orders.front().first.type == CommandType::Guard);
    CHECK(orders.front().first.target_id == old->entity_id());
}

TEST_CASE("Past zoom 150 the cursor passes over props", "[reclaim]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    eng->add_command_cap("RULEUCC_Reclaim");
    eng->add_command_cap("RULEUCC_Move");
    rock(sim, 40.0f, 10.0f, 5.0f, 0.0f);
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({eng->entity_id()});
    input.set_camera_zoom(150.0f);
    CHECK(input.right_button_order(sim, 40.0f, 10.0f) == CommandType::Reclaim);
    input.set_camera_zoom(151.0f);
    CHECK(input.right_button_order(sim, 40.0f, 10.0f) == CommandType::Move);
    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = "RULEUCC_Reclaim";
    CHECK_FALSE(input.click_in_command_mode(sim, mode, 40.0f, 10.0f, false));
}

TEST_CASE("Capture targets the unit under the cursor, not one beside it", "[capture]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    eng->add_command_cap("RULEUCC_Capture");
    eng->add_command_cap("RULEUCC_Move");
    Unit* enemy = still(sim, 1, 40.0f, 10.0f);
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({eng->entity_id()});
    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = "RULEUCC_Capture";
    CHECK(input.right_button_order(sim, 40.3f, 10.0f) == CommandType::Capture);
    CHECK(input.right_button_order(sim, 43.0f, 10.0f) == CommandType::Move);
    CHECK_FALSE(input.click_in_command_mode(sim, mode, 43.0f, 10.0f, false));
    const auto issued = input.click_in_command_mode(sim, mode, 40.3f, 10.0f, false);
    REQUIRE(issued);
    CHECK(issued->target_id == enemy->entity_id());
}

TEST_CASE("Capture is offered only on a capturable unit that rides nothing", "[capture]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    eng->add_command_cap("RULEUCC_Capture");
    eng->add_command_cap("RULEUCC_Move");
    still(sim, 1, 40.0f, 10.0f)->set_capturable(false);
    Unit* carried = still(sim, 1, 40.0f, 40.0f);
    carried->set_parent(still(sim, 1, 70.0f, 70.0f)->entity_id(), 0);
    Unit* scrap = still(sim, 1, 70.0f, 10.0f);
    scrap->set_capturable(false);
    scrap->add_category("RECLAIMABLE");
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({eng->entity_id()});
    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = "RULEUCC_Capture";
    CHECK(input.right_button_order(sim, 40.0f, 10.0f) == CommandType::Move);
    CHECK(input.right_button_order(sim, 40.0f, 40.0f) == CommandType::Move);
    CHECK_FALSE(input.click_in_command_mode(sim, mode, 40.0f, 10.0f, false));
    CHECK_FALSE(input.click_in_command_mode(sim, mode, 40.0f, 40.0f, false));
    eng->add_command_cap("RULEUCC_Reclaim");
    CHECK(input.right_button_order(sim, 70.0f, 10.0f) == CommandType::Reclaim);
}

TEST_CASE("A right click attacks only an enemy a selected weapon can hit", "[attack]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* tank = walker(sim, 10.0f, 10.0f);
    tank->set_motion_type("RULEUMT_Land");
    tank->add_command_cap("RULEUCC_Attack");
    tank->add_command_cap("RULEUCC_Move");
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 20.0f;
    gun->fire_target_layer_caps = osc::sim::parse_layer_caps("Land|Water");
    tank->add_weapon(std::move(gun));
    Unit* enemy = still(sim, 1, 40.0f, 10.0f);
    enemy->add_category("RECLAIMABLE");
    Unit* bomber = still(sim, 1, 40.0f, 40.0f);
    bomber->set_layer("Air");
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({tank->entity_id()});
    CHECK(input.right_button_order(sim, 40.0f, 10.0f) == CommandType::Attack);
    CHECK(input.right_button_order(sim, 43.0f, 10.0f) == CommandType::Move);
    const auto issued = input.right_click_at(sim, 40.0f, 10.0f, false);
    REQUIRE(issued.size() == 1);
    CHECK(issued.front().type == "Attack");
    CHECK(issued.front().target_id == enemy->entity_id());

    Unit* eng = engineer(sim, 10.0f, 20.0f);
    eng->add_command_cap("RULEUCC_Capture");
    eng->add_command_cap("RULEUCC_Reclaim");
    eng->add_command_cap("RULEUCC_Move");
    input.set_selected({eng->entity_id()});
    CHECK(input.right_button_order(sim, 40.0f, 10.0f) == CommandType::Capture);
    input.set_selected({tank->entity_id()});
    CHECK_FALSE(input.right_button_order(sim, 40.0f, 40.0f));
    CHECK(input.right_click_invalid(sim, 40.0f, 40.0f));
    CHECK(input.right_click_at(sim, 40.0f, 40.0f, false).empty());

    Unit* flak = walker(sim, 12.0f, 10.0f);
    flak->set_motion_type("RULEUMT_Land");
    flak->add_command_cap("RULEUCC_Attack");
    auto aa = std::make_unique<osc::sim::Weapon>();
    aa->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    aa->fire_target_layer_caps = osc::sim::parse_layer_caps("Air");
    flak->add_weapon(std::move(aa));
    input.set_selected({tank->entity_id(), flak->entity_id()});
    CHECK(input.right_button_order(sim, 40.0f, 40.0f) == CommandType::Attack);
    CHECK_FALSE(input.right_click_invalid(sim, 40.0f, 40.0f));
}

TEST_CASE("A right click gives the whole selection one order", "[attack][capture]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* tank = walker(sim, 10.0f, 10.0f);
    tank->set_motion_type("RULEUMT_Land");
    tank->add_command_cap("RULEUCC_Attack");
    tank->add_command_cap("RULEUCC_Move");
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 20.0f;
    gun->fire_target_layer_caps = osc::sim::parse_layer_caps("Land|Water");
    tank->add_weapon(std::move(gun));
    Unit* eng = engineer(sim, 12.0f, 10.0f);
    eng->set_motion_type("RULEUMT_Land");
    eng->add_command_cap("RULEUCC_Move");
    eng->add_command_cap("RULEUCC_Capture");
    eng->add_command_cap("RULEUCC_Reclaim");
    Unit* flak = walker(sim, 14.0f, 10.0f);
    flak->set_motion_type("RULEUMT_Land");
    flak->add_command_cap("RULEUCC_Attack");
    auto aa = std::make_unique<osc::sim::Weapon>();
    aa->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    aa->fire_target_layer_caps = osc::sim::parse_layer_caps("Air");
    flak->add_weapon(std::move(aa));
    const Unit* enemy = still(sim, 1, 40.0f, 10.0f);
    rock(sim, 70.0f, 40.0f, 10.0f, 0.0f);
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    const auto one_order = [&](osc::f32 x, osc::f32 z) {
        const auto orders = input.right_click_orders(sim, x, z);
        REQUIRE(orders.size() == 1);
        return orders.front();
    };

    input.set_selected({tank->entity_id(), eng->entity_id()});
    auto order = one_order(40.0f, 10.0f);
    CHECK(order.first.type == CommandType::Attack);
    CHECK(order.first.target_id == enemy->entity_id());
    CHECK(order.second == std::vector<EntityId>{tank->entity_id(), eng->entity_id()});
    order = one_order(70.0f, 40.0f);
    CHECK(order.first.type == CommandType::Reclaim);
    CHECK(order.second.size() == 2);

    input.set_selected({eng->entity_id(), flak->entity_id()});
    order = one_order(40.0f, 10.0f);
    CHECK(order.first.type == CommandType::Capture);
    CHECK(order.second == std::vector<EntityId>{eng->entity_id(), flak->entity_id()});
}

TEST_CASE("A right click on an own unit gives the whole selection one order",
          "[guard][transport]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    const auto mobile = [&](osc::f32 x, osc::f32 z, const char* motion) {
        Unit* u = walker(sim, x, z);
        u->set_motion_type(motion);
        for (const char* cap : {"RULEUCC_Move", "RULEUCC_Guard", "RULEUCC_CallTransport"}) {
            u->add_command_cap(cap);
        }
        return u;
    };
    Unit* eng = mobile(10.0f, 10.0f, "RULEUMT_Land");
    eng->add_command_cap("RULEUCC_Repair");
    Unit* tank = mobile(12.0f, 10.0f, "RULEUMT_Land");
    Unit* fighter = mobile(14.0f, 10.0f, "RULEUMT_Air");
    Unit* frame = still(sim, 0, 40.0f, 10.0f);
    frame->set_is_being_built(true);
    Unit* factory = still(sim, 0, 40.0f, 40.0f);
    factory->add_category("FACTORY");
    factory->set_is_being_built(true);
    Unit* damaged = still(sim, 0, 70.0f, 10.0f);
    damaged->set_health(50.0f);
    Unit* transport = mobile(70.0f, 40.0f, "RULEUMT_Air");
    transport->add_category("TRANSPORTATION");
    Unit* pad = still(sim, 0, 100.0f, 10.0f);
    pad->add_category("AIRSTAGINGPLATFORM");
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    const auto one_order = [&](const Unit& on) {
        const auto orders = input.right_click_orders(sim, on.position().x, on.position().z);
        REQUIRE(orders.size() == 1);
        CHECK(orders.front().first.target_id == on.entity_id());
        return orders.front();
    };

    input.set_selected({eng->entity_id(), tank->entity_id()});
    auto order = one_order(*frame);
    CHECK(order.first.type == CommandType::Repair);
    CHECK(order.second == std::vector<EntityId>{eng->entity_id(), tank->entity_id()});
    CHECK(one_order(*factory).first.type == CommandType::Guard);
    CHECK(one_order(*damaged).first.type == CommandType::Guard);

    input.set_selected({tank->entity_id(), fighter->entity_id()});
    order = one_order(*transport);
    CHECK(order.first.type == CommandType::TransportLoad);
    CHECK(order.second == std::vector<EntityId>{tank->entity_id(), fighter->entity_id()});
    order = one_order(*pad);
    CHECK(order.first.type == CommandType::TransportLoad);
    CHECK(order.second == std::vector<EntityId>{tank->entity_id(), fighter->entity_id()});

    input.set_selected({tank->entity_id()});
    const auto orders = input.right_click_orders(sim, tank->position().x, tank->position().z);
    REQUIRE(orders.size() == 1);
    CHECK(orders.front().first.type == CommandType::Move);
    CHECK(orders.front().second == std::vector<EntityId>{tank->entity_id()});
}

TEST_CASE("A load order goes only to a unit its transport can carry", "[transport]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    two_armies(sim);
    const auto mobile = [&](osc::f32 x, const char* motion) {
        Unit* u = walker(sim, x, 10.0f);
        u->set_motion_type(motion);
        u->add_command_cap("RULEUCC_CallTransport");
        return u;
    };
    Unit* tank = mobile(10.0f, "RULEUMT_Land");
    Unit* fighter = mobile(12.0f, "RULEUMT_Air");
    fighter->add_category("AIR");
    Unit* acu = mobile(14.0f, "RULEUMT_Land");
    acu->add_category("COMMAND");
    Unit* walker_only = walker(sim, 16.0f, 10.0f);
    walker_only->set_motion_type("RULEUMT_Land");
    Unit* transport = mobile(40.0f, "RULEUMT_Air");
    transport->add_category("AIR");
    transport->add_category("TRANSPORTATION");
    transport->add_command_cap("RULEUCC_Transport");
    Unit* pad = still(sim, 0, 60.0f, 10.0f);
    pad->add_category("AIRSTAGINGPLATFORM");
    pad->add_command_cap("RULEUCC_Transport");
    Unit* beacon = still(sim, 0, 80.0f, 10.0f);
    beacon->add_category("FERRYBEACON");
    const Unit* other = still(sim, 0, 90.0f, 10.0f);
    const auto takes = [&](const Unit& u, CommandType type, const Unit& onto) {
        osc::sim::UnitCommand load;
        load.type = type;
        load.target_id = onto.entity_id();
        return sim.takes_command(u, load);
    };
    CHECK(takes(*tank, CommandType::TransportLoad, *transport));
    CHECK(takes(*transport, CommandType::TransportLoad, *transport));
    CHECK_FALSE(takes(*fighter, CommandType::TransportLoad, *transport));
    CHECK_FALSE(takes(*walker_only, CommandType::TransportLoad, *transport));
    CHECK_FALSE(takes(*acu, CommandType::TransportLoad, *transport));
    transport->add_category("CANTRANSPORTCOMMANDER");
    CHECK(takes(*acu, CommandType::TransportLoad, *transport));
    CHECK(takes(*fighter, CommandType::TransportLoad, *pad));
    CHECK(takes(*fighter, CommandType::Dock, *pad));
    CHECK_FALSE(takes(*tank, CommandType::TransportLoad, *pad));
    CHECK_FALSE(takes(*tank, CommandType::TransportLoad, *other));
    CHECK(takes(*tank, CommandType::WaitForFerry, *beacon));
    CHECK_FALSE(takes(*transport, CommandType::WaitForFerry, *beacon));
}

TEST_CASE("An attack order goes to no unarmed structure and onto no ally", "[attack]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    two_armies(sim);
    Unit* factory = still(sim, 0, 10.0f, 10.0f);
    Unit* tank = walker(sim, 12.0f, 10.0f);
    tank->set_motion_type("RULEUMT_Land");
    const Unit* enemy = still(sim, 1, 40.0f, 10.0f);
    const Unit* own = still(sim, 0, 40.0f, 40.0f);
    osc::sim::UnitCommand attack;
    attack.type = CommandType::Attack;
    attack.target_id = enemy->entity_id();
    CHECK(sim.takes_command(*tank, attack));
    CHECK_FALSE(sim.takes_command(*factory, attack));
    auto dummy = std::make_unique<osc::sim::Weapon>();
    dummy->dummy = true;
    factory->add_weapon(std::move(dummy));
    CHECK_FALSE(sim.takes_command(*factory, attack));
    factory->add_weapon(std::make_unique<osc::sim::Weapon>());
    CHECK(sim.takes_command(*factory, attack));
    attack.target_id = own->entity_id();
    CHECK_FALSE(sim.takes_command(*tank, attack));
}

TEST_CASE("A weapon takes its attack order's target of a neutral army before an enemy in reach",
          "[attack]") {
    const bool ordered = GENERATE(true, false);
    CAPTURE(ordered);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    sim.add_army("ARMY_3", "ARMY_3");
    sim.set_alliance(0, 1, osc::sim::Alliance::Neutral);
    Unit* tank = walker(sim, 10.0f, 10.0f);
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 5.0f;
    tank->add_weapon(std::move(gun));
    const Unit* civilian = still(sim, 1, 13.0f, 10.0f);
    const Unit* enemy = still(sim, 2, 10.0f, 13.0f);
    if (ordered) {
        osc::sim::UnitCommand attack;
        attack.type = CommandType::Attack;
        attack.target_id = civilian->entity_id();
        attack.target_pos = civilian->position();
        REQUIRE(sim.route_command({tank->entity_id()}, attack, true) != 0);
    }
    for (int t = 0; t < 10; ++t) {
        sim.tick();
    }
    const Unit* aim = ordered ? civilian : enemy;
    CHECK(tank->weapons().front()->target_entity_id == aim->entity_id());
}

TEST_CASE("A weapon takes its attack order's cloaked target before an enemy in reach, and fires",
          "[attack]") {
    const bool ordered = GENERATE(true, false);
    CAPTURE(ordered);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* tank = walker(sim, 10.0f, 10.0f);
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 5.0f;
    tank->add_weapon(std::move(gun));
    Unit* hidden = still(sim, 1, 13.0f, 10.0f);
    hidden->set_cloaked(true);
    const Unit* enemy = still(sim, 1, 10.0f, 13.0f);
    if (ordered) {
        osc::sim::UnitCommand attack;
        attack.type = CommandType::Attack;
        attack.target_id = hidden->entity_id();
        attack.target_pos = hidden->position();
        REQUIRE(sim.route_command({tank->entity_id()}, attack, true) != 0);
    }
    for (int t = 0; t < 10; ++t) {
        sim.tick();
    }
    const Unit* aim = ordered ? hidden : enemy;
    CHECK(tank->weapons().front()->target_entity_id == aim->entity_id());
    CHECK(tank->weapons().front()->shots_at_target > 0);
}

TEST_CASE("A unit with no weapon takes an attack order and drops it when it comes up", "[attack]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 20.0f);
    eng->set_motion_type("RULEUMT_Land");
    Unit* tank = walker(sim, 12.0f, 10.0f);
    tank->set_motion_type("RULEUMT_Land");
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 5.0f;
    tank->add_weapon(std::move(gun));
    const Unit* enemy = still(sim, 1, 40.0f, 10.0f);
    osc::sim::UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {60.0f, 0.0f, 20.0f};
    osc::sim::UnitCommand attack;
    attack.type = CommandType::Attack;
    attack.target_id = enemy->entity_id();
    attack.target_pos = enemy->position();
    const std::vector<EntityId> both{eng->entity_id(), tank->entity_id()};

    sim.route_command({eng->entity_id()}, move, true);
    sim.tick();
    CHECK(sim.route_command(both, attack, true) != 0);
    CHECK(eng->command_queue().size() == 1);
    sim.tick();
    CHECK(eng->command_queue().empty());
    CHECK(tank->command_queue().size() == 1);

    sim.route_command({eng->entity_id()}, move, true);
    sim.tick();
    sim.route_command(both, attack, false);
    REQUIRE(eng->command_queue().size() == 2);
    CHECK(eng->command_queue().back().type == CommandType::Attack);
    sim.tick();
    CHECK(eng->command_queue().size() == 2);
    tick_until([&] { sim.tick(); }, "the engineer's move ends", 400,
               [&] { return eng->command_queue().size() < 2; });
    sim.tick();
    CHECK(eng->command_queue().empty());
}

TEST_CASE("IssueAttack goes only to units with the Attack command", "[attack][lua]") {
    osc::lua::LuaState lua;
    SimState sim(lua.raw(), nullptr);
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_sim_bindings(lua, sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    eng->set_motion_type("RULEUMT_Land");
    Unit* tank = walker(sim, 12.0f, 10.0f);
    tank->set_motion_type("RULEUMT_Land");
    tank->add_command_cap("RULEUCC_Attack");
    tank->add_weapon(std::make_unique<osc::sim::Weapon>());
    const Unit* enemy = still(sim, 1, 40.0f, 10.0f);
    lua_State* L = lua.raw();
    const auto global = [&](const char* name, const Unit* u) {
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, static_cast<osc::sim::Entity*>(const_cast<Unit*>(u)));
        lua_rawset(L, -3);
        lua_setglobal(L, name);
    };
    global("eng", eng);
    global("tank", tank);
    global("enemy", enemy);
    const auto r = lua.do_string(R"(
        if IssueAttack({eng}, enemy) ~= nil then error('the engineer took it') end
        if IssueAttack({eng, tank}, enemy) == nil then error('the tank did not take it') end
    )");
    if (!r) {
        FAIL(r.error().message);
    }
    CHECK(eng->command_queue().empty());
    REQUIRE(tank->command_queue().size() == 1);
    CHECK(tank->command_queue().front().target_id == enemy->entity_id());
}

namespace {

/// A world for IssueFormAttack: two armies on flat ground, a Lua state with
/// the sim's bindings, and /lua/formations.lua standing in as one formation,
/// Line: two slots side by side (x across the formation).
struct FormAttackWorld {
    osc::lua::LuaState lua;
    SimState sim{lua.raw(), nullptr};
    FormAttackWorld() {
        osc::lua::register_moho_bindings(lua, sim);
        osc::lua::register_sim_bindings(lua, sim);
        flat(sim);
        two_armies(sim);
        const auto r = lua.do_string("function import(path) return { Line = function(units) return "
                                     "{ { -1, 0, {}, 0, true }, { 1, 0, {}, 0, true } } end } end "
                                     "function EntityCategoryContains() return true end");
        REQUIRE(r);
    }
    Unit* tank(osc::f32 x, osc::f32 z, osc::f32 range) {
        Unit* u = walker(sim, x, z);
        u->set_motion_type("RULEUMT_Land");
        u->add_command_cap("RULEUCC_Attack");
        auto gun = std::make_unique<osc::sim::Weapon>();
        gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
        gun->max_range = range;
        u->add_weapon(std::move(gun));
        osc::blueprints::UnitFootprints footprints;
        footprints.main.size_x = 1;
        footprints.main.size_z = 1;
        footprints.main.caps = osc::blueprints::occupancy::kLand;
        u->set_footprints(footprints);
        // Its script object, which a formation's script is handed
        lua_newtable(lua.raw());
        u->set_lua_table_ref(luaL_ref(lua.raw(), LUA_REGISTRYINDEX));
        return u;
    }
    void global(const char* name, const Unit* u) {
        lua_State* L = lua.raw();
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, static_cast<osc::sim::Entity*>(const_cast<Unit*>(u)));
        lua_rawset(L, -3);
        lua_setglobal(L, name);
    }
    void run(const char* chunk) {
        const auto r = lua.do_string(chunk);
        if (!r) FAIL(r.error().message);
    }
};

osc::f32 cell_middle(osc::f32 at) {
    return static_cast<osc::f32>(std::lrint(at - 0.5f)) + 0.5f;
}

} // namespace

TEST_CASE("IssueFormAttack lays its units out about the target, each making for its gun's square "
          "about its slot",
          "[attack][lua][formation]") {
    // CUnitAttackTargetTask::Update: SetWeaponGoal about GetFormationPosition
    FormAttackWorld w;
    Unit* a = w.tank(10.0f, 10.0f, 5.0f);
    Unit* b = w.tank(10.0f, 14.0f, 5.0f);
    const Unit* enemy = still(w.sim, 1, 60.0f, 12.0f);
    w.global("a", a);
    w.global("b", b);
    w.global("enemy", enemy);
    // Facing east (90): the formation lies across, north-south.
    w.run("if IssueFormAttack({a, b}, enemy, 'Line', 90) ~= nil then error('it returned') end");
    w.sim.tick();
    std::vector<std::array<osc::f32, 2>> offsets;
    for (const Unit* u : {a, b}) {
        REQUIRE(u->command_queue().size() == 1);
        const auto& cmd = u->command_queue().front();
        CHECK(cmd.type == CommandType::Attack);
        CHECK(cmd.target_id == enemy->entity_id());
        CHECK(cmd.form_attack);
        REQUIRE(cmd.has_slot);
        const osc::sim::Formation* formation = w.sim.formation_of(cmd);
        REQUIRE(formation);
        const auto& offset = formation->offsets.at(u->entity_id());
        CHECK(std::abs(offset[0]) < 1e-3f);
        CHECK(std::abs(offset[1]) > 1.0f);
        offsets.push_back(offset);
    }
    CHECK(std::abs(offsets[0][1] + offsets[1][1]) < 1e-3f);
    CHECK(a->command_queue().front().command_id == b->command_queue().front().command_id);

    for (int i = 0; i < 3; ++i) w.sim.tick();
    for (size_t i = 0; i < 2; ++i) {
        const Unit* u = i == 0 ? a : b;
        CHECK(u->navigator().goal().x == static_cast<osc::f32>(std::lrint(60.0f - 2.5f)));
        const auto z0 = static_cast<osc::f32>(std::lrint(12.0f + offsets[i][1] - 2.5f));
        CHECK(u->navigator().goal().z == std::clamp(i == 0 ? 10.0f : 14.0f, z0, z0 + 5.0f));
    }
}

TEST_CASE("A FormAttack in a formation the formations module lacks attacks without one",
          "[attack][lua][formation]") {
    // Retail's AI issues IssueFormAttack(units, target, 'NoFormation', 0),
    // and /lua/formations.lua has no such function. Its module table errors
    // on a name it lacks (FA's strict modules); the formation is read raw,
    // and none is taken, as Moho takes an unknown one.
    FormAttackWorld w;
    w.run("local formations = { Line = function() return {} end }\n"
          "setmetatable(formations, { __index = function(t, k) error('no ' .. k) end })\n"
          "function import(path) return formations end");
    Unit* a = w.tank(10.0f, 10.0f, 5.0f);
    Unit* b = w.tank(10.0f, 14.0f, 5.0f);
    const Unit* enemy = still(w.sim, 1, 60.0f, 12.0f);
    w.global("a", a);
    w.global("b", b);
    w.global("enemy", enemy);
    w.run("IssueFormAttack({a, b}, enemy, 'NoFormation', 0)");
    for (const Unit* u : {a, b}) {
        REQUIRE(u->command_queue().size() == 1);
        CHECK(u->command_queue().front().form_attack);
        CHECK_FALSE(u->command_queue().front().has_slot);
    }
}

TEST_CASE("A FormAttack's unit drops its slot once its weapon reaches the target",
          "[attack][lua][formation]") {
    // TaskTick's Processing: in reach, the task drops the formation and the
    // unit attacks as any other.
    FormAttackWorld w;
    Unit* a = w.tank(10.0f, 10.0f, 30.0f);
    Unit* b = w.tank(10.0f, 14.0f, 30.0f);
    const Unit* enemy = still(w.sim, 1, 50.0f, 12.0f);
    w.global("a", a);
    w.global("b", b);
    w.global("enemy", enemy);
    w.run("IssueFormAttack({a, b}, enemy, 'Line', 90)");
    w.sim.tick();
    REQUIRE(a->command_queue().front().has_slot);
    tick_until([&] { w.sim.tick(); }, "a drops its slot", 100,
               [&] { return !a->command_queue().front().has_slot; });
    REQUIRE(a->command_queue().size() == 1);
    CHECK(a->command_queue().front().form_attack);
    CHECK(a->position().x > 15.0f);
}

TEST_CASE("Of a form order's units only its formation's lead, as last noted, takes the "
          "speed-through flag",
          "[formation][speed_through]") {
    const bool form = GENERATE(false, true);
    CAPTURE(form);
    FormAttackWorld w;
    Unit* a = w.tank(10.0f, 10.0f, 5.0f);
    Unit* b = w.tank(10.0f, 14.0f, 5.0f);
    for (Unit* u : {a, b}) {
        u->add_command_cap("RULEUCC_Move");
    }
    w.global("a", a);
    w.global("b", b);
    w.run(form ? "IssueFormMove({a, b}, {60, 0, 12}, 'Line', 90)"
               : "IssueMove({a, b}, {60, 0, 12})");
    w.run("IssueMove({a, b}, {60, 0, 40})");
    w.sim.tick();
    const auto through = [](const Unit* u) { return u->navigator().speed_through_goal(); };
    CHECK(through(a));
    CHECK(through(b));
    const EntityId lead = w.sim.formation_leader(*a, a->command_queue().front());
    CHECK((lead == a->entity_id() || lead == b->entity_id()) == form);
    w.run("IssueMove({a, b}, {60, 0, 60})");
    for (const Unit* u : {a, b}) {
        CHECK(through(u) == (!form || u->entity_id() == lead));
    }
}

TEST_CASE(
    "A TARGETCHASER in a FormAttack heads for its gun's square about the target, not its slot",
    "[attack][lua][formation]") {
    // CUnitAttackTargetTask's constructor drops the formation for a
    // TARGETCHASER (and for a unit that can't move).
    FormAttackWorld w;
    Unit* a = w.tank(10.0f, 10.0f, 5.0f);
    Unit* chaser = w.tank(10.0f, 14.0f, 5.0f);
    chaser->add_category("TARGETCHASER");
    const Unit* enemy = still(w.sim, 1, 60.0f, 12.0f);
    w.global("a", a);
    w.global("chaser", chaser);
    w.global("enemy", enemy);
    w.run("IssueFormAttack({a, chaser}, enemy, 'Line', 90)");
    for (int i = 0; i < 3; ++i) w.sim.tick();
    CHECK_FALSE(chaser->command_queue().front().has_slot);
    // the square's nearest part (Moho's SetWeaponGoal): side 5 about the target, from (10, 14)
    CHECK(chaser->navigator().goal().x ==
          static_cast<osc::f32>(std::lrint(enemy->position().x - 2.5f)));
    CHECK(chaser->navigator().goal().z == 14.0f);
    CHECK(a->command_queue().front().has_slot);
}

TEST_CASE("A plain attack's unit with no weapon that can hit its target gives it up",
          "[attack][lua][formation]") {
    // CUnitAttackTargetTask::TaskTick's first test (Steam 0x5FA0C9): with no
    // target weapon, a task whose byte +0x8D is clear ends -- the one
    // UNITCOMMAND_Attack makes (0x5F9220 passes 0) -- unless its unit is
    // DIRECTFIRE, or a surfacing sub under water (AI.AutoSurfaceToAttack).
    FormAttackWorld w;
    Unit* plain = w.tank(10.0f, 10.0f, 20.0f);
    Unit* direct = w.tank(10.0f, 14.0f, 20.0f);
    direct->add_category("DIRECTFIRE");
    Unit* sub = w.tank(10.0f, 18.0f, 20.0f);
    sub->set_motion_type("RULEUMT_SurfacingSub");
    sub->set_layer("Sub");
    sub->set_auto_surface_mode(true);
    Unit* surfaced = w.tank(10.0f, 22.0f, 20.0f);
    surfaced->set_motion_type("RULEUMT_SurfacingSub");
    surfaced->set_layer("Water");
    // Each has only an anti-air gun, and the target is on land.
    for (Unit* u : {plain, direct, sub, surfaced}) {
        u->weapons().front()->fire_target_layer_caps = osc::sim::parse_layer_caps("Air");
    }
    const Unit* enemy = still(w.sim, 1, 60.0f, 12.0f);
    w.global("plain", plain);
    w.global("direct", direct);
    w.global("sub", sub);
    w.global("surfaced", surfaced);
    w.global("enemy", enemy);
    w.run("IssueAttack({plain, direct, sub, surfaced}, enemy)");
    for (const Unit* u : {plain, direct, sub, surfaced}) {
        REQUIRE(u->command_queue().size() == 1);
    }
    w.sim.tick();
    CHECK(plain->command_queue().empty());
    CHECK(direct->command_queue().size() == 1);
    CHECK(sub->command_queue().size() == 1);
    CHECK(sub->layer() == "Sub"); // still under water: kept for that
    CHECK(surfaced->command_queue().empty());
}

TEST_CASE("A plain attack goes on while a weapon's layers take its target", "[attack][lua]") {
    // Moho's UnitWeapon::CanAttackTarget (Steam 0x6DC1A0) asks only the
    // weapon's layers and target categories: a switched-off weapon still
    // counts (unless IgnoreIfDisabled), and a cloaked target, or one not to
    // be targeted, is still one it can hit.
    FormAttackWorld w;
    // A Cybran Ferret in its anti-air mode: its AA gun on, its land gun off
    Unit* off = w.tank(10.0f, 10.0f, 20.0f);
    off->weapons().front()->fire_target_layer_caps = osc::sim::parse_layer_caps("Air");
    auto land_gun = std::make_unique<osc::sim::Weapon>();
    land_gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    land_gun->max_range = 20.0f;
    land_gun->fire_target_layer_caps = osc::sim::parse_layer_caps("Land");
    land_gun->enabled = false;
    off->add_weapon(std::move(land_gun));
    Unit* on_cloaked = w.tank(10.0f, 14.0f, 20.0f);
    Unit* on_hidden = w.tank(10.0f, 18.0f, 20.0f);
    const Unit* enemy = still(w.sim, 1, 60.0f, 4.0f);
    Unit* cloaked = still(w.sim, 1, 60.0f, 12.0f);
    cloaked->set_cloaked(true);
    Unit* hidden = still(w.sim, 1, 60.0f, 20.0f);
    hidden->set_do_not_target(true);
    w.global("off", off);
    w.global("on_cloaked", on_cloaked);
    w.global("on_hidden", on_hidden);
    w.global("enemy", enemy);
    w.global("cloaked", cloaked);
    w.global("hidden", hidden);
    w.run("IssueAttack({off}, enemy) IssueAttack({on_cloaked}, cloaked) "
          "IssueAttack({on_hidden}, hidden)");
    for (const Unit* u : {off, on_cloaked, on_hidden}) {
        REQUIRE(u->command_queue().size() == 1);
    }
    for (int i = 0; i < 3; ++i) w.sim.tick();
    for (const Unit* u : {off, on_cloaked, on_hidden}) {
        CHECK(u->command_queue().size() == 1);
    }
}

TEST_CASE("A switched-off IgnoreIfDisabled weapon doesn't keep a plain attack going",
          "[attack][lua]") {
    // Moho's UnitWeapon::CanAttackTarget (faf-re UnitWeapon.cpp 0x006D5720) first passes over a
    // switched-off weapon whose blueprint has IgnoreIfDisabled: the Ferret above, its land gun so
    // marked, has no weapon for a land target, and its plain attack is given up.
    FormAttackWorld w;
    Unit* off = w.tank(10.0f, 10.0f, 20.0f);
    off->weapons().front()->fire_target_layer_caps = osc::sim::parse_layer_caps("Air");
    auto land_gun = std::make_unique<osc::sim::Weapon>();
    land_gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    land_gun->max_range = 20.0f;
    land_gun->fire_target_layer_caps = osc::sim::parse_layer_caps("Land");
    land_gun->enabled = false;
    land_gun->ignore_if_disabled = true;
    osc::sim::Weapon& gun = *land_gun;
    off->add_weapon(std::move(land_gun));
    const Unit* enemy = still(w.sim, 1, 60.0f, 4.0f);
    CHECK_FALSE(gun.can_attack(*enemy, &w.sim));
    gun.enabled = true;
    CHECK(gun.can_attack(*enemy, &w.sim));
    gun.enabled = false;
    w.global("off", off);
    w.global("enemy", enemy);
    w.run("IssueAttack({off}, enemy)");
    for (int i = 0; i < 3; ++i) w.sim.tick();
    CHECK(off->command_queue().empty());
}

TEST_CASE("A FormAttack's unit with no weapon that can hit its target keeps its slot",
          "[attack][lua][formation]") {
    // mIgnoreFormationUpdates keeps the task; SetPosGoal at GetAdjustedFormationPosition
    FormAttackWorld w;
    Unit* a = w.tank(10.0f, 10.0f, 5.0f);
    Unit* b = w.tank(10.0f, 14.0f, 5.0f);
    for (Unit* u : {a, b}) {
        u->weapons().front()->fire_target_layer_caps = osc::sim::parse_layer_caps("Air");
    }
    const Unit* enemy = still(w.sim, 1, 60.0f, 12.0f);
    w.global("a", a);
    w.global("b", b);
    w.global("enemy", enemy);
    w.run("IssueFormAttack({a, b}, enemy, 'Line', 90)");
    for (int i = 0; i < 3; ++i) w.sim.tick();
    for (const Unit* u : {a, b}) {
        REQUIRE(u->command_queue().size() == 1);
        const auto& cmd = u->command_queue().front();
        CHECK(cmd.form_attack);
        REQUIRE(cmd.has_slot);
        const osc::sim::Formation* formation = w.sim.formation_of(cmd);
        REQUIRE(formation);
        const auto& offset = formation->offsets.at(u->entity_id());
        CHECK(u->navigator().goal().x == cell_middle(enemy->position().x + offset[0]));
        CHECK(u->navigator().goal().z == cell_middle(enemy->position().z + offset[1]));
    }
}

namespace {

osc::sim::UnitCommand formation_attack(const Unit& target) {
    osc::sim::UnitCommand attack;
    attack.type = CommandType::Attack;
    attack.target_id = target.entity_id();
    attack.target_pos = target.position();
    attack.formation = "Line";
    attack.has_facing = true;
    attack.facing = 3.14159265358979f / 2.0f;
    return attack;
}

} // namespace

TEST_CASE("A plain attack given a formation makes each unit for its gun's square about its slot",
          "[attack][formation]") {
    // CAttackTargetTask::CreateRespectFormation
    FormAttackWorld w;
    Unit* a = w.tank(10.0f, 10.0f, 5.0f);
    Unit* b = w.tank(10.0f, 14.0f, 5.0f);
    const Unit* enemy = still(w.sim, 1, 60.0f, 12.0f);
    w.sim.route_command({a->entity_id(), b->entity_id()}, formation_attack(*enemy), true);
    w.sim.tick();
    for (const Unit* u : {a, b}) {
        REQUIRE(u->command_queue().size() == 1);
        const auto& cmd = u->command_queue().front();
        CHECK_FALSE(cmd.form_attack);
        REQUIRE(cmd.has_slot);
        const osc::sim::Formation* formation = w.sim.formation_of(cmd);
        REQUIRE(formation);
        const auto& offset = formation->offsets.at(u->entity_id());
        const auto z0 = static_cast<osc::f32>(std::lrint(12.0f + offset[1] - 2.5f));
        CHECK(u->navigator().goal().x == static_cast<osc::f32>(std::lrint(60.0f - 2.5f)));
        CHECK(u->navigator().goal().z == std::clamp(u == a ? 10.0f : 14.0f, z0, z0 + 5.0f));
    }
}

TEST_CASE("A formation attack's unit that reaches its square out of range makes for the target",
          "[attack][formation]") {
    // Update after the first look: SetPosGoalFromWorldPosition
    FormAttackWorld w;
    w.run("function import(path) return { Line = function(units) return "
          "{ { -3, 0, {}, 0, true }, { 3, 0, {}, 0, true } } end } end");
    Unit* a = w.tank(10.0f, 10.0f, 3.0f);
    Unit* b = w.tank(10.0f, 14.0f, 3.0f);
    const Unit* enemy = still(w.sim, 1, 60.0f, 12.0f);
    w.sim.route_command({a->entity_id(), b->entity_id()}, formation_attack(*enemy), true);
    w.sim.tick();
    REQUIRE(a->command_queue().front().has_slot);
    tick_until(
        [&] { w.sim.tick(); }, "it makes for the target", 400,
        [&] { return a->navigator().goal().x == 60.0f && a->navigator().goal().z == 12.0f; });
}

TEST_CASE("A formation attack's unit whose still target dies short of it keeps on for its gun's "
          "square, and stops once its gun reaches its slot",
          "[attack][formation]") {
    // TaskTick's Processing with no target: VectorIsWithinAttackRange(mTargetPosition), which
    // Update's formation branch set to the slot about a target that can't move
    FormAttackWorld w;
    Unit* a = w.tank(10.0f, 10.0f, 5.0f);
    Unit* b = w.tank(10.0f, 14.0f, 5.0f);
    Unit* enemy = still(w.sim, 1, 60.0f, 12.0f);
    w.sim.route_command({a->entity_id(), b->entity_id()}, formation_attack(*enemy), true);
    w.sim.tick();
    const std::array<Unit*, 2> units{a, b};
    std::array<osc::sim::Vector3, 2> going{};
    std::array<osc::sim::Vector3, 2> slot{};
    for (size_t i = 0; i < units.size(); ++i) {
        const osc::sim::Formation* formation =
            w.sim.formation_of(units[i]->command_queue().front());
        REQUIRE(formation);
        const auto& offset = formation->offsets.at(units[i]->entity_id());
        going[i] = units[i]->navigator().goal();
        slot[i] = {cell_middle(60.0f + offset[0]), 0.0f, cell_middle(12.0f + offset[1])};
    }
    enemy->begin_dying();
    w.sim.tick();
    for (size_t i = 0; i < units.size(); ++i) {
        REQUIRE(units[i]->command_queue().size() == 1);
        CHECK(units[i]->navigator().goal().x == going[i].x);
        CHECK(units[i]->navigator().goal().z == going[i].z);
    }
    tick_until([&] { w.sim.tick(); }, "both attacks end", 400,
               [&] { return a->command_queue().empty() && b->command_queue().empty(); });
    for (size_t i = 0; i < units.size(); ++i) {
        const osc::f32 off =
            std::hypot(units[i]->position().x - slot[i].x, units[i]->position().z - slot[i].z);
        CHECK(off < 5.0f);
        CHECK(off > 4.0f);
    }
}

TEST_CASE("A FormAttack's unit that doesn't lead its formation waits for its leader's target",
          "[attack][lua][formation]") {
    // HasFormationLeadDesiredTarget
    FormAttackWorld w;
    Unit* a = w.tank(10.0f, 10.0f, 5.0f);
    Unit* b = w.tank(10.0f, 14.0f, 5.0f);
    const Unit* enemy = still(w.sim, 1, 60.0f, 12.0f);
    w.global("a", a);
    w.global("b", b);
    w.global("enemy", enemy);
    w.run("IssueFormAttack({a, b}, enemy, 'Line', 90)");
    w.sim.tick();
    for (Unit* u : {a, b}) {
        u->weapons().front()->max_range = 80.0f;
    }
    w.sim.tick();
    const auto engaged = [](const Unit* u) { return u->command_queue().front().engaged; };
    CHECK(engaged(a) != engaged(b));
    for (int i = 0; i < 2; ++i) w.sim.tick();
    CHECK(engaged(a));
    CHECK(engaged(b));
}

TEST_CASE("A FormAttack's unit that has taken its target gives it up with no weapon for it",
          "[attack][lua][formation]") {
    // Processing in reach clears mIgnoreFormationUpdates
    FormAttackWorld w;
    Unit* a = w.tank(10.0f, 10.0f, 30.0f);
    const Unit* enemy = still(w.sim, 1, 30.0f, 10.0f);
    w.global("a", a);
    w.global("enemy", enemy);
    w.run("IssueFormAttack({a}, enemy, 'Line', 90)");
    w.sim.tick();
    REQUIRE(a->command_queue().size() == 1);
    REQUIRE(a->command_queue().front().engaged);
    a->weapons().front()->fire_target_layer_caps = osc::sim::parse_layer_caps("Air");
    w.sim.tick();
    CHECK(a->command_queue().empty());
}

TEST_CASE("A FormAttack on the ground makes each unit for its gun's square about its slot",
          "[attack][lua][formation][ground-attack]") {
    FormAttackWorld w;
    Unit* a = w.tank(10.0f, 10.0f, 5.0f);
    Unit* b = w.tank(10.0f, 14.0f, 5.0f);
    w.global("a", a);
    w.global("b", b);
    w.run("IssueFormAttack({a, b}, {60, 0, 12}, 'Line', 90)");
    w.sim.tick();
    for (const Unit* u : {a, b}) {
        REQUIRE(u->command_queue().size() == 1);
        const auto& cmd = u->command_queue().front();
        REQUIRE(cmd.has_slot);
        const osc::sim::Formation* formation = w.sim.formation_of(cmd);
        REQUIRE(formation);
        const auto& offset = formation->offsets.at(u->entity_id());
        const auto z0 = static_cast<osc::f32>(std::lrint(12.0f + offset[1] - 2.5f));
        CHECK(u->navigator().goal().x == static_cast<osc::f32>(std::lrint(60.0f - 2.5f)));
        CHECK(u->navigator().goal().z == std::clamp(u == a ? 10.0f : 14.0f, z0, z0 + 5.0f));
    }
}

TEST_CASE("Each Issue order goes only to units with its command", "[lua]") {
    struct Row {
        const char* issue;
        const char* cap;
    };
    const std::vector<Row> rows = {
        {"function(u) return IssueMove(u, {20, 0, 20}) end", "RULEUCC_Move"},
        {"function(u) return IssueMoveOffFactory(u, {20, 0, 20}) end", "RULEUCC_Move"},
        {"function(u) return IssueAggressiveMove(u, {20, 0, 20}) end", "RULEUCC_Move"},
        {"function(u) return IssueFormMove(u, {20, 0, 20}, 'NoFormation', 0) end", "RULEUCC_Move"},
        {"function(u) return IssueFormAggressiveMove(u, {20, 0, 20}, 'NoFormation', 0) end",
         "RULEUCC_Move"},
        {"function(u) return IssuePatrol(u, {20, 0, 20}) end", "RULEUCC_Patrol"},
        {"function(u) return IssueFormPatrol(u, {20, 0, 20}, 'NoFormation', 0) end",
         "RULEUCC_Patrol"},
        {"function(u) return IssueGuard(u, friend) end", "RULEUCC_Guard"},
        {"function(u) return IssueAttack(u, enemy) end", "RULEUCC_Attack"},
        {"function(u) return IssueFormAttack(u, enemy, 'NoFormation', 0) end", "RULEUCC_Attack"},
        {"function(u) return IssueRepair(u, friend) end", "RULEUCC_Repair"},
        {"function(u) return IssueCapture(u, enemy) end", "RULEUCC_Capture"},
        {"function(u) return IssueReclaim(u, rock) end", "RULEUCC_Reclaim"},
        {"function(u) return IssueSacrifice(u, friend) end", "RULEUCC_Sacrifice"},
        {"function(u) return IssueOverCharge(u, enemy) end", "RULEUCC_Overcharge"},
        {"function(u) return IssueNuke(u, {20, 0, 20}) end", "RULEUCC_Nuke"},
        {"function(u) return IssueTactical(u, {20, 0, 20}) end", "RULEUCC_Tactical"},
        {"function(u) return IssueTeleport(u, {20, 0, 20}) end", "RULEUCC_Teleport"},
        {"function(u) return IssueFerry(u, {20, 0, 20}) end", "RULEUCC_Ferry"},
        {"function(u) return IssueTransportUnload(u, {20, 0, 20}) end", "RULEUCC_Transport"},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.issue) {
            osc::lua::LuaState lua;
            SimState sim(lua.raw(), nullptr);
            osc::lua::register_moho_bindings(lua, sim);
            osc::lua::register_sim_bindings(lua, sim);
            two_armies(sim);
            Unit* without = still(sim, 0, 10.0f, 10.0f);
            without->set_motion_type("RULEUMT_Land");
            Unit* with = still(sim, 0, 12.0f, 10.0f);
            with->set_motion_type("RULEUMT_Land");
            with->add_command_cap(row.cap);
            for (Unit* u : {without, with}) {
                for (const char* category : {"REPAIR", "CAPTURE", "RECLAIM"}) {
                    u->add_category(category);
                }
                if (std::string(row.issue).find("IssueFerry") != std::string::npos) {
                    u->add_category("TRANSPORTATION");
                    u->add_command_cap("RULEUCC_Transport");
                }
            }
            lua_State* L = lua.raw();
            const auto global = [&](const char* name, osc::sim::Entity* e) {
                lua_newtable(L);
                lua_pushstring(L, "_c_object");
                lua_pushlightuserdata(L, e);
                lua_rawset(L, -3);
                lua_setglobal(L, name);
            };
            global("without", without);
            global("with", with);
            global("friend", still(sim, 0, 14.0f, 10.0f));
            global("enemy", still(sim, 1, 40.0f, 10.0f));
            global("rock", rock(sim, 20.0f, 20.0f, 10.0f, 0.0f));
            const auto r = lua.do_string(std::string("local issue = ") + row.issue + R"(
                if issue({without}) ~= nil then error('a unit without the command took it') end
                issue({with})
            )");
            if (!r) {
                FAIL(r.error().message);
            }
            CHECK(without->command_queue().empty());
            CHECK_FALSE(with->command_queue().empty());
        }
    }
}

TEST_CASE(
    "A factory that can't move takes no Move, Patrol or Guard, and alone takes IssueFactoryAssist",
    "[lua][factory]") {
    osc::lua::LuaState lua;
    SimState sim(lua.raw(), nullptr);
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_sim_bindings(lua, sim);
    two_armies(sim);
    Unit* factory = still(sim, 0, 10.0f, 10.0f);
    Unit* other = still(sim, 0, 20.0f, 10.0f);
    for (Unit* u : {factory, other}) {
        u->add_category("FACTORY");
        u->add_command_cap("RULEUCC_Move");
        u->add_command_cap("RULEUCC_Patrol");
        u->add_command_cap("RULEUCC_Guard");
    }
    Unit* eng = still(sim, 0, 14.0f, 10.0f);
    eng->set_motion_type("RULEUMT_Land");
    eng->add_command_cap("RULEUCC_Guard");
    lua_State* L = lua.raw();
    const auto global = [&](const char* name, const Unit* u) {
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, static_cast<osc::sim::Entity*>(const_cast<Unit*>(u)));
        lua_rawset(L, -3);
        lua_setglobal(L, name);
    };
    global("factory", factory);
    global("other", other);
    global("eng", eng);
    const auto r = lua.do_string(R"(
        if IssueMove({factory}, {30, 0, 30}) ~= nil then error('move') end
        if IssuePatrol({factory}, {30, 0, 30}) ~= nil then error('patrol') end
        if IssueGuard({factory}, other) ~= nil then error('guard') end
        if IssueFactoryAssist({eng}, other) ~= nil then error('engineer assist') end
        IssueFactoryAssist({factory, eng}, other)
    )");
    if (!r) {
        FAIL(r.error().message);
    }
    REQUIRE(factory->command_queue().size() == 1);
    CHECK(factory->command_queue().front().type == CommandType::Guard);
    CHECK(eng->command_queue().empty());
}

TEST_CASE("Only Move, Attack, the form moves, Dive and a rally point return their command",
          "[lua]") {
    struct Row {
        const char* issue;
        const char* cap;
        bool returns_command;
    };
    const std::vector<Row> rows = {
        {"IssueMove({with}, {20, 0, 20})", "RULEUCC_Move", true},
        {"IssueMoveOffFactory({with}, {20, 0, 20})", "RULEUCC_Move", true},
        {"IssueAggressiveMove({with}, {20, 0, 20})", "RULEUCC_Move", true},
        {"IssueFormMove({with}, {20, 0, 20}, 'NoFormation', 0)", "RULEUCC_Move", true},
        {"IssueFormAggressiveMove({with}, {20, 0, 20}, 'NoFormation', 0)", "RULEUCC_Move", true},
        {"IssueAttack({with}, enemy)", "RULEUCC_Attack", true},
        {"IssueDive({with})", "RULEUCC_Dive", true},
        {"IssueFactoryRallyPoint({factory}, {20, 0, 20})", "RULEUCC_Move", true},
        {"IssueFormAttack({with}, enemy, 'NoFormation', 0)", "RULEUCC_Attack", false},
        {"IssuePatrol({with}, {20, 0, 20})", "RULEUCC_Patrol", false},
        {"IssueFormPatrol({with}, {20, 0, 20}, 'NoFormation', 0)", "RULEUCC_Patrol", false},
        {"IssueGuard({with}, friend)", "RULEUCC_Guard", false},
        {"IssueFactoryAssist({factory}, other)", "RULEUCC_Guard", false},
        {"IssueRepair({with}, friend)", "RULEUCC_Repair", false},
        {"IssueCapture({with}, enemy)", "RULEUCC_Capture", false},
        {"IssueReclaim({with}, rock)", "RULEUCC_Reclaim", false},
        {"IssueSacrifice({with}, friend)", "RULEUCC_Sacrifice", false},
        {"IssueOverCharge({with}, enemy)", "RULEUCC_Overcharge", false},
        {"IssueNuke({with}, {20, 0, 20})", "RULEUCC_Nuke", false},
        {"IssueTactical({with}, {20, 0, 20})", "RULEUCC_Tactical", false},
        {"IssueTeleport({with}, {20, 0, 20})", "RULEUCC_Teleport", false},
        {"IssueFerry({with}, {20, 0, 20})", "RULEUCC_Ferry", false},
        {"IssueTransportUnload({with}, {20, 0, 20})", "RULEUCC_Transport", false},
        {"IssuePause({with})", "RULEUCC_Pause", false},
        {"IssueUpgrade({with}, 'uel0001')", "RULEUCC_Move", false},
        {"IssueScript({with}, {TaskName = 'EnhanceTask'})", "RULEUCC_Move", false},
        {"IssueBuildMobile({with}, {20, 0, 20}, 'uel0001', {})", "RULEUCC_Move", false},
        {"IssueBuildFactory({with}, 'uel0001', 1)", "RULEUCC_Move", false},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.issue) {
            osc::lua::LuaState lua;
            const bool upgrade = std::string(row.issue).rfind("IssueUpgrade", 0) == 0;
            osc::blueprints::BlueprintStore store{lua.raw()};
            SimState sim(lua.raw(), upgrade ? &store : nullptr);
            osc::lua::register_moho_bindings(lua, sim);
            osc::lua::register_sim_bindings(lua, sim);
            two_armies(sim);
            Unit* with = still(sim, 0, 12.0f, 10.0f);
            with->set_motion_type(std::string(row.issue).rfind("IssueDive", 0) == 0
                                      ? "RULEUMT_SurfacingSub"
                                      : "RULEUMT_Land");
            with->add_command_cap(row.cap);
            for (const char* category : {"ENGINEER", "REPAIR", "CAPTURE", "RECLAIM"}) {
                with->add_category(category);
            }
            if (std::string(row.issue).rfind("IssueFerry", 0) == 0) {
                with->add_category("TRANSPORTATION");
                with->add_command_cap("RULEUCC_Transport");
            }
            Unit* factory = still(sim, 0, 30.0f, 10.0f);
            Unit* other = still(sim, 0, 40.0f, 10.0f);
            for (Unit* u : {factory, other}) {
                u->add_category("FACTORY");
                u->add_command_cap(row.cap);
            }
            lua_State* L = lua.raw();
            const auto global = [&](const char* name, osc::sim::Entity* e) {
                lua_newtable(L);
                lua_pushstring(L, "_c_object");
                lua_pushlightuserdata(L, e);
                lua_rawset(L, -3);
                lua_setglobal(L, name);
            };
            global("with", with);
            global("factory", factory);
            global("other", other);
            global("friend", still(sim, 0, 14.0f, 10.0f));
            global("enemy", still(sim, 1, 60.0f, 10.0f));
            global("rock", rock(sim, 20.0f, 20.0f, 10.0f, 0.0f));
            if (upgrade) {
                with->set_blueprint_id("from");
                for (const char* bp : {"return {BlueprintId = 'from', General = {UpgradesTo = "
                                       "'uel0001'}}",
                                       "return {BlueprintId = 'uel0001'}"}) {
                    REQUIRE(lua.do_string(bp));
                    store.register_blueprint(L, osc::blueprints::BlueprintType::Unit,
                                             lua_gettop(L));
                    lua_pop(L, 1);
                }
                store.expose_to_lua(L);
            }
            // A mobile build goes only to a unit that can build it
            if (std::string(row.issue).rfind("IssueBuildMobile", 0) == 0) {
                with->set_blueprint_id("builder");
                REQUIRE(lua.do_string("__blueprints = { builder = { Economy = "
                                      "{ BuildableCategory = { 'uel0001' } } } }"));
            }
            const auto r = lua.do_string(std::string(R"(
                local function results(...) return arg.n, arg[1] end
                n, command = results()") +
                                         row.issue + ")");
            if (!r) {
                FAIL(r.error().message);
            }
            const bool taken = !with->command_queue().empty() ||
                               !factory->command_queue().empty() ||
                               !factory->rally_orders().empty();
            CHECK(taken);
            lua_getglobal(L, "n");
            CHECK(lua_tonumber(L, -1) == (row.returns_command ? 1 : 0));
            lua_pop(L, 1);
            if (row.returns_command) {
                const auto done = lua.do_string("assert(not IsCommandDone(command))");
                if (!done) {
                    FAIL(done.error().message);
                }
            }
        }
    }
}

TEST_CASE("IssueBuildMobile gives the build to the nearest unit that can build it, or with FAF's "
          "fifth argument to all",
          "[lua]") {
    // faf-re cfunc_IssueBuildMobileL; FA-Binary-Patches IssueBuildMobile.cpp
    osc::lua::LuaState lua;
    SimState sim(lua.raw(), nullptr);
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_sim_bindings(lua, sim);
    two_armies(sim);
    Unit* cannot = still(sim, 0, 21.0f, 20.0f); // nearest the site, but can't build it
    Unit* near = still(sim, 0, 25.0f, 20.0f);
    Unit* far = still(sim, 0, 40.0f, 20.0f);
    for (Unit* u : {cannot, near, far}) {
        u->set_motion_type("RULEUMT_Land");
        u->add_category("ENGINEER");
    }
    cannot->set_blueprint_id("other");
    near->set_blueprint_id("builder");
    far->set_blueprint_id("builder");
    lua_State* L = lua.raw();
    const auto global = [&](const char* name, osc::sim::Entity* e) {
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, e);
        lua_rawset(L, -3);
        lua_setglobal(L, name);
    };
    global("cannot", cannot);
    global("near", near);
    global("far", far);
    REQUIRE(lua.do_string(R"(
        __blueprints = {
            builder = { Economy = { BuildableCategory = { 'uel0001' } } },
            other = { Economy = { BuildableCategory = { 'uel0002' } } },
        }
    )"));
    const auto issue = [&](const char* call) {
        const auto r = lua.do_string(call);
        if (!r) {
            FAIL(r.error().message);
        }
    };

    issue("IssueBuildMobile({cannot}, {20, 0, 20}, 'uel0001', {})");
    CHECK(cannot->command_queue().empty());

    issue("IssueBuildMobile({far, cannot, near}, {20, 0, 20}, 'uel0001', {})");
    CHECK(cannot->command_queue().empty());
    REQUIRE(near->command_queue().size() == 1);
    CHECK(near->command_queue().front().type == CommandType::BuildMobile);
    CHECK(far->command_queue().empty());

    issue("IssueBuildMobile({far, cannot, near}, {20, 0, 20}, 'uel0001', {}, true)");
    CHECK(near->command_queue().size() == 2);
    CHECK(far->command_queue().size() == 1);
}

TEST_CASE("Repair, Sacrifice, Reclaim and Capture leave their target out of the units ordered",
          "[lua]") {
    const std::vector<std::pair<const char*, const char*>> rows = {
        {"IssueRepair", "RULEUCC_Repair"},
        {"IssueSacrifice", "RULEUCC_Sacrifice"},
        {"IssueReclaim", "RULEUCC_Reclaim"},
        {"IssueCapture", "RULEUCC_Capture"},
    };
    for (const auto& [issue, cap] : rows) {
        DYNAMIC_SECTION(issue) {
            osc::lua::LuaState lua;
            SimState sim(lua.raw(), nullptr);
            osc::lua::register_moho_bindings(lua, sim);
            osc::lua::register_sim_bindings(lua, sim);
            two_armies(sim);
            Unit* a = still(sim, 0, 10.0f, 10.0f);
            Unit* b = still(sim, 0, 12.0f, 10.0f);
            for (Unit* u : {a, b}) {
                u->set_motion_type("RULEUMT_Land");
                u->add_command_cap(cap);
                for (const char* category : {"RECLAIMABLE", "REPAIR", "CAPTURE", "RECLAIM"}) {
                    u->add_category(category);
                }
            }
            lua_State* L = lua.raw();
            const auto global = [&](const char* name, osc::sim::Entity* e) {
                lua_newtable(L);
                lua_pushstring(L, "_c_object");
                lua_pushlightuserdata(L, e);
                lua_rawset(L, -3);
                lua_setglobal(L, name);
            };
            if (std::string(issue) == "IssueCapture") {
                a->set_army(1);
            }
            global("a", a);
            global("b", b);
            const auto r = lua.do_string(std::string(issue) + "({a}, a) " + issue + "({a, b}, a)");
            if (!r) {
                FAIL(r.error().message);
            }
            CHECK(a->command_queue().empty());
            REQUIRE(b->command_queue().size() == 1);
            CHECK(b->command_queue().front().target_id == a->entity_id());
        }
    }
}

TEST_CASE("The cursor passes through an UNTARGETABLE unit unless SELECTABLE or FERRYBEACON",
          "[selection]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* tank = walker(sim, 10.0f, 10.0f);
    tank->set_motion_type("RULEUMT_Land");
    tank->add_command_cap("RULEUCC_Attack");
    tank->add_command_cap("RULEUCC_Move");
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->fire_target_layer_caps = osc::sim::parse_layer_caps("Land|Water");
    tank->add_weapon(std::move(gun));
    Unit* drone = still(sim, 1, 40.0f, 10.0f);
    drone->add_category("UNTARGETABLE");
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({tank->entity_id()});
    CHECK(input.right_button_order(sim, 40.0f, 10.0f) == CommandType::Move);
    drone->add_category("FERRYBEACON");
    CHECK(input.right_button_order(sim, 40.0f, 10.0f) == CommandType::Attack);
    Unit* shown = still(sim, 1, 40.0f, 40.0f);
    shown->add_category("UNTARGETABLE");
    shown->add_category("SELECTABLE");
    CHECK(input.right_button_order(sim, 40.0f, 40.0f) == CommandType::Attack);
}

TEST_CASE("An attack on a dying unit gives way to the next order at once; on a living one it "
          "goes on",
          "[attack]") {
    for (const bool dying : {true, false}) {
        INFO("dying " << dying);
        LuaGuard g;
        SimState sim(g.L, nullptr);
        flat(sim);
        two_armies(sim);
        Unit* tank = walker(sim, 10.0f, 10.0f);
        auto gun = std::make_unique<osc::sim::Weapon>();
        gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
        gun->max_range = 5.0f;
        tank->add_weapon(std::move(gun));
        Unit* first = still(sim, 1, 60.0f, 10.0f);
        Unit* second = still(sim, 1, 60.0f, 60.0f);
        for (Unit* target : {first, second}) {
            osc::sim::UnitCommand attack;
            attack.type = CommandType::Attack;
            attack.target_id = target->entity_id();
            attack.target_pos = target->position();
            tank->push_command(attack, false);
        }
        sim.tick();
        REQUIRE(tank->command_queue().front().target_id == first->entity_id());
        if (dying) {
            first->begin_dying();
        }
        sim.tick();
        CHECK(tank->command_queue().front().target_id ==
              (dying ? second->entity_id() : first->entity_id()));
    }
}

TEST_CASE("A lone attack on a dying unit ends within its reach of it; on a living one it goes on",
          "[attack]") {
    for (const bool dying : {true, false}) {
        INFO("dying " << dying);
        LuaGuard g;
        SimState sim(g.L, nullptr);
        flat(sim);
        two_armies(sim);
        Unit* tank = walker(sim, 10.0f, 10.0f);
        auto gun = std::make_unique<osc::sim::Weapon>();
        gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
        gun->max_range = 5.0f;
        tank->add_weapon(std::move(gun));
        Unit* enemy = still(sim, 1, 40.0f, 10.0f);
        osc::sim::UnitCommand attack;
        attack.type = CommandType::Attack;
        attack.target_id = enemy->entity_id();
        attack.target_pos = enemy->position();
        tank->push_command(attack, true);
        sim.tick();
        if (dying) {
            enemy->begin_dying();
        }
        sim.tick();
        CHECK_FALSE(tank->command_queue().empty());
        int ticks = 0;
        for (; ticks < 300 && !tank->command_queue().empty(); ++ticks) {
            sim.tick();
        }
        if (dying) {
            CHECK(ticks < 300);
            CHECK(std::abs(tank->position().x - 40.0f) <= 5.0f + 0.5f);
        } else {
            CHECK(ticks == 300);
        }
    }
}

TEST_CASE("target_exempt tracks engineer captors across start, dying, stop, and StateIO load",
          "[patrol][capture][save]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    sim.add_army("ARMY_3", "ARMY_3");

    Unit* gun0 = still(sim, 0, 20.0f, 20.0f);
    Unit* gun2 = still(sim, 2, 20.0f, 25.0f);
    Unit* enemy = still(sim, 1, 30.0f, 20.0f);
    Unit* eng = still(sim, 0, 28.0f, 20.0f);
    eng->add_category("ENGINEER");
    eng->set_build_rate(5.0f);
    eng->set_max_build_distance(10.0f);
    enemy->set_build_rate(1.0f);

    // Start capture via command (sets captor_count_ and capture_target_id_).
    osc::sim::UnitCommand cap;
    cap.type = CommandType::Capture;
    cap.target_id = enemy->entity_id();
    cap.target_pos = enemy->position();
    REQUIRE(eng->start_capture(cap, sim.entity_registry(), g.L));
    REQUIRE(enemy->is_being_captured());

    // Army 0 passes over the enemy; army 2 (different army) does not.
    CHECK(gun0->passes_over(*enemy, &sim, sim.entity_registry()));
    CHECK_FALSE(gun2->passes_over(*enemy, &sim, sim.entity_registry()));

    // StateIO save/load rebuilds captors_by_target_ lazily and keeps the exemption.
    const auto bytes = osc::sim::save_sim_state(sim);
    LuaGuard g2;
    SimState loaded(g2.L, nullptr);
    flat(loaded);
    two_armies(loaded);
    loaded.add_army("ARMY_3", "ARMY_3");
    REQUIRE(osc::sim::load_sim_state(loaded, bytes).empty());
    auto* l_gun0 = static_cast<Unit*>(loaded.entity_registry().find(gun0->entity_id()));
    auto* l_gun2 = static_cast<Unit*>(loaded.entity_registry().find(gun2->entity_id()));
    auto* l_enemy = static_cast<Unit*>(loaded.entity_registry().find(enemy->entity_id()));
    auto* l_eng = static_cast<Unit*>(loaded.entity_registry().find(eng->entity_id()));
    REQUIRE(l_gun0 != nullptr);
    REQUIRE(l_gun2 != nullptr);
    REQUIRE(l_enemy != nullptr);
    REQUIRE(l_eng != nullptr);
    CHECK(l_gun0->passes_over(*l_enemy, &loaded, loaded.entity_registry()));
    CHECK_FALSE(l_gun2->passes_over(*l_enemy, &loaded, loaded.entity_registry()));

    // Dying engineer immediately stops exempting its target.
    l_eng->begin_dying();
    CHECK_FALSE(l_gun0->passes_over(*l_enemy, &loaded, loaded.entity_registry()));

    // Stopping capture removes the captor from the index and clears exemption.
    eng->stop_capturing(g.L, sim.entity_registry());
    CHECK_FALSE(gun0->passes_over(*enemy, &sim, sim.entity_registry()));
}

TEST_CASE("Patrol and guard target scans use per-army grid and skip friendly/filtered units",
          "[patrol][guard]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    sim.add_army("ARMY_3", "ARMY_3");
    sim.set_alliance(0, 2, osc::sim::Alliance::Ally);

    const auto arm = [](Unit* u) {
        auto w = std::make_unique<osc::sim::Weapon>();
        w->weapon_index = 0;
        w->max_range = 25.0f;
        w->damage = 10.0f;
        w->fire_clock = 100000;
        w->target_check_period = 1; // a patrol goes by its weapons' looks
        w->fire_target_layer_caps = osc::sim::parse_layer_caps("Land");
        w->target_priorities = {osc::sim::parse_category_list("COMMAND"),
                                osc::sim::parse_category_list("ALLUNITS")};
        u->add_weapon(std::move(w));
        u->set_guard_scan_radius(25.0f);
    };

    // Patrolling unit surrounded by 30 friendly/allied units and filtered enemy units.
    Unit* patroller = walker(sim, 40.0f, 40.0f);
    arm(patroller);
    Unit* guardian = walker(sim, 40.0f, 80.0f);
    arm(guardian);

    for (int i = 0; i < 30; ++i) {
        const int row = i / 6;
        still(sim, i % 2 == 0 ? 0 : 2, 42.0f + static_cast<osc::f32>(i % 6),
              38.0f + static_cast<osc::f32>(row));
    }
    // Filtered-out enemies near patroller: BENIGN, do_not_target, wrong layer (Air).
    Unit* benign = still(sim, 1, 43.0f, 40.0f);
    benign->add_category("BENIGN");
    Unit* dnt = still(sim, 1, 44.0f, 40.0f);
    dnt->set_do_not_target(true);
    Unit* air_enemy = still(sim, 1, 45.0f, 40.0f);
    air_enemy->set_layer("Air");
    // Valid land enemy and higher-priority COMMAND enemy slightly farther away.
    Unit* near_enemy = still(sim, 1, 48.0f, 40.0f);
    Unit* prio_enemy = still(sim, 1, 52.0f, 40.0f);
    prio_enemy->add_category("COMMAND");

    // Near guardian: filtered do_not_target and one valid land enemy.
    Unit* g_dnt = still(sim, 1, 43.0f, 80.0f);
    g_dnt->set_do_not_target(true);
    Unit* g_enemy = still(sim, 1, 50.0f, 80.0f);

    patroller->push_command(patrol(90.0f, 40.0f, 1), true);
    osc::sim::UnitCommand guard_cmd;
    guard_cmd.type = CommandType::Guard;
    guard_cmd.target_pos = {40.0f, 0.0f, 80.0f};
    guard_cmd.command_id = 2;
    guard_cmd.serial = 2;
    guardian->push_command(guard_cmd, true);

    sim.entity_registry().advance_coords();
    for (int t = 0; t < 10; ++t) sim.tick();

    REQUIRE_FALSE(patroller->command_queue().empty());
    CHECK(patroller->command_queue().front().type == CommandType::Attack);
    CHECK(patroller->command_queue().front().target_id == prio_enemy->entity_id());

    REQUIRE_FALSE(guardian->command_queue().empty());
    CHECK(guardian->command_queue().front().type == CommandType::Attack);
    CHECK(guardian->command_queue().front().target_id == g_enemy->entity_id());
    (void)near_enemy;
}

TEST_CASE("S3 speculative parallel patrol and guard scans match forced-serial bit-for-bit",
          "[patrol][guard][pool][wave6]") {
    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;
    osc::WorkerPool::instance().set_enabled(true);

    const auto run_sim = [](bool force_serial) {
        LuaGuard g;
        SimState sim(g.L, nullptr);
        sim.set_force_serial_orders(force_serial);
        std::vector<osc::u16> heights(257 * 257, 0);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.build_spatial_grid();
        two_armies(sim);
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");

        const auto arm = [](Unit* u) {
            auto w = std::make_unique<osc::sim::Weapon>();
            w->weapon_index = 0;
            w->max_range = 22.0f;
            w->damage = 10.0f;
            w->fire_clock = 100000;
            w->target_check_period = 1; // a patrol goes by its weapons' looks
            w->fire_target_layer_caps = osc::sim::parse_layer_caps("Land");
            w->target_priorities = {osc::sim::parse_category_list("COMMAND"),
                                    osc::sim::parse_category_list("ALLUNITS")};
            u->add_weapon(std::move(w));
            u->set_guard_scan_radius(22.0f);
        };

        // 48 patrolling & guarding units (> kParallelThreshold = 32) across 256x256 map.
        std::vector<Unit*> agents;
        std::vector<Unit*> enemies;
        for (int i = 0; i < 48; ++i) {
            const int row = i / 8;
            const osc::f32 x = 24.0f + static_cast<osc::f32>(i % 8) * 28.0f;
            const osc::f32 z = 24.0f + static_cast<osc::f32>(row) * 34.0f;
            Unit* u = walker(sim, x, z);
            arm(u);
            if (i % 2 == 0) {
                u->push_command(patrol(x + 12.0f, z, static_cast<osc::u32>(i + 1)), true);
            } else {
                osc::sim::UnitCommand gc;
                gc.type = CommandType::Guard;
                gc.target_pos = {x, 0.0f, z};
                gc.command_id = static_cast<osc::u32>(i + 1);
                gc.serial = static_cast<osc::u32>(i + 1);
                u->push_command(gc, true);
            }
            agents.push_back(u);

            Unit* e1 = still(sim, 1, x + 10.0f, z);
            if (i % 5 == 0) e1->set_do_not_target(true);
            Unit* e2 = still(sim, 1, x + 14.0f, z);
            if (i % 3 == 0) e2->add_category("COMMAND");
            enemies.push_back(e2);
        }

        sim.entity_registry().advance_coords();
        std::vector<osc::u32> checksums;
        for (int t = 0; t < 12; ++t) {
            if (t == 5) {
                enemies[20]->begin_dying();
                enemies[21]->set_do_not_target(true);
            }
            sim.tick();
            checksums.push_back(sim.beat_checksum().total());
        }

        std::vector<std::pair<int, EntityId>> heads;
        heads.reserve(agents.size());
        for (const Unit* u : agents) {
            if (u->command_queue().empty()) {
                heads.emplace_back(-1, EntityId{});
            } else {
                heads.emplace_back(static_cast<int>(u->command_queue().front().type),
                                   u->command_queue().front().target_id);
            }
        }
        return std::tuple{std::move(checksums), std::move(heads)};
    };

    const auto [s_csums, s_heads] = run_sim(true);
    const auto [p_csums, p_heads] = run_sim(false);
    CHECK(p_csums == s_csums);
    CHECK(p_heads == s_heads);
    int attacks = 0;
    for (const auto& [type, target] : p_heads) {
        if (type == static_cast<int>(CommandType::Attack) && target) ++attacks;
    }
    CHECK(attacks >= 40);
}

TEST_CASE("A patrol or a guard looks from the target its weapon has at its turn, with the worker "
          "pool and without it",
          "[patrol][guard][pool]") {
    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;
    osc::WorkerPool::instance().set_enabled(true);

    // Of two enemies alike a weapon keeps the one it has, else takes the nearer.
    const bool given = GENERATE(false, true);
    INFO("a script " << (given ? "gives the weapon the far enemy" : "takes the far enemy away"));

    struct Look {
        osc::sim::Weapon* gun;
        EntityId target;
    };

    const auto picks = [given](bool serial) {
        LuaGuard g;
        SimState sim(g.L, nullptr);
        sim.set_force_serial_orders(serial);
        std::vector<osc::u16> heights(257 * 257, 0);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.build_spatial_grid();
        two_armies(sim);
        const auto arm = [](Unit* u) {
            auto w = std::make_unique<osc::sim::Weapon>();
            w->weapon_index = 0;
            w->max_range = 14.0f;
            w->fire_clock = 100000;
            w->target_check_period = 1;
            w->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
            u->add_weapon(std::move(w));
            u->set_guard_scan_radius(14.0f);
            return u->weapons()[0].get();
        };

        Unit* first = walker(sim, 240.0f, 240.0f);
        osc::sim::Weapon* gun = arm(first);
        osc::sim::UnitCommand attack;
        attack.type = CommandType::Attack;
        attack.target_id = still(sim, 1, 246.0f, 240.0f)->entity_id();
        attack.command_id = 1000;
        attack.serial = 1000;
        first->push_command(attack, true);

        std::vector<Unit*> units;
        for (int i = 0; i < 40; ++i) {
            const int row = i / 8;
            const osc::f32 x = 16.0f + static_cast<osc::f32>(i % 8) * 28.0f;
            const osc::f32 z = 16.0f + static_cast<osc::f32>(row) * 40.0f;
            Unit* u = walker(sim, x, z);
            u->set_max_speed(0.1f);
            arm(u);
            osc::sim::UnitCommand order = patrol(x + 12.0f, z, static_cast<osc::u32>(i + 1));
            if (i % 2 == 1) {
                order.type = CommandType::Guard;
                order.target_pos = u->position();
            }
            u->push_command(order, true);
            units.push_back(u);
        }
        sim.entity_registry().advance_coords();
        tick_until([&] { sim.tick(); }, "every unit looks at its next tick", 20,
                   [&] {
                       return std::all_of(units.begin(), units.end(), [](const Unit* u) {
                           const auto& head = u->command_queue().front();
                           return head.begun && head.patrol_scan == 0;
                       });
                   });

        std::vector<Look> looks;
        std::vector<EntityId> far;
        for (Unit* u : units) {
            const auto& at = u->position();
            still(sim, 1, at.x + 5.0f, at.z);
            far.push_back(still(sim, 1, at.x + 10.0f, at.z)->entity_id());
            osc::sim::Weapon* w = u->weapons()[0].get();
            if (!given) {
                w->set_target_entity(far.back());
            }
            looks.push_back({w, given ? far.back() : EntityId()});
        }
        lua_newtable(g.L);
        lua_pushstring(g.L, "OnLostTarget");
        lua_pushlightuserdata(g.L, &looks);
        lua_pushcclosure(
            g.L,
            [](lua_State* L) -> int {
                for (const Look& look :
                     *static_cast<std::vector<Look>*>(lua_touserdata(L, lua_upvalueindex(1)))) {
                    look.gun->set_target_entity(look.target);
                }
                return 0;
            },
            1);
        lua_rawset(g.L, -3);
        gun->lua_table_ref = luaL_ref(g.L, LUA_REGISTRYINDEX);
        gun->script_class = true;
        REQUIRE(gun->has_target());
        first->clear_commands();
        sim.tick();

        std::vector<int> took_far;
        for (size_t i = 0; i < units.size(); ++i) {
            const auto& head = units[i]->command_queue().front();
            REQUIRE(head.type == CommandType::Attack);
            took_far.push_back(head.target_id == far[i] ? 1 : 0);
        }
        return took_far;
    };

    const std::vector<int> serial = picks(true);
    CHECK(serial == std::vector<int>(40, given ? 1 : 0));
    CHECK(picks(false) == serial);
}

TEST_CASE("A patrol repairs what is under nine tenths of its health when it looks, with the worker "
          "pool and without it",
          "[patrol][pool]") {
    const bool serial = GENERATE(true, false);
    CAPTURE(serial);
    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;
    osc::WorkerPool::instance().set_enabled(true);

    LuaGuard g;
    lua_State* L = g.L;
    const char* code = "__blueprints = {site = {Economy = {BuildTime = 100, BuildCostMass = 1,"
                       " BuildCostEnergy = 1}}}";
    REQUIRE(luaL_loadbuffer(L, code, std::strlen(code), "site") == 0);
    REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
    SimState sim(L, nullptr);
    sim.set_force_serial_orders(serial);
    std::vector<osc::u16> heights(257 * 257, 0);
    osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    sim.build_pathfinding_grid();
    sim.build_spatial_grid();
    two_armies(sim);
    store(sim, 900.0, 900.0);

    osc::blueprints::UnitFootprints footprints;
    footprints.main.size_x = 1;
    footprints.main.size_z = 1;
    footprints.main.caps = osc::blueprints::occupancy::kLand;
    constexpr int kPatrols = 40;
    std::vector<Unit*> sites;
    std::vector<Unit*> patrols;
    for (int i = 0; i < kPatrols; ++i) {
        const int row = i / 8;
        const osc::f32 x = 20.0f + static_cast<osc::f32>(i % 8) * 28.0f;
        const osc::f32 z = 20.0f + static_cast<osc::f32>(row) * 40.0f;
        Unit* builder = walker(sim, x, z);
        builder->set_build_rate(10.0f);
        builder->set_max_build_distance(10.0f);
        builder->set_footprints(footprints);
        Unit* site = still(sim, 0, x + 4.0f, z);
        site->set_unit_id("site");
        site->set_is_being_built(true);
        sites.push_back(site);
        osc::sim::UnitCommand repair;
        repair.type = CommandType::Repair;
        repair.target_id = site->entity_id();
        repair.target_pos = site->position();
        repair.command_id = static_cast<osc::u32>(i + 1);
        repair.serial = repair.command_id;
        builder->push_command(repair, true);

        Unit* eng = engineer(sim, x, z + 6.0f);
        eng->set_guard_scan_radius(14.0f);
        eng->push_command(patrol(x, z + 14.0f, static_cast<osc::u32>(i + 101)), true);
        patrols.push_back(eng);
    }
    sim.entity_registry().advance_coords();
    // A patrol looks every 6 ticks. At its second look its builder has the site in hand, and adds
    // one point of health ahead of it.
    for (int t = 0; t < 8; ++t) {
        for (int i = 0; i < kPatrols; ++i) {
            sites[i]->set_health(t < 4 ? 95.0f : i % 2 == 0 ? 89.5f : 80.0f);
            sites[i]->set_fraction_complete(0.5f);
        }
        sim.tick();
    }

    std::vector<int> took;
    std::vector<int> wanted;
    for (int i = 0; i < kPatrols; ++i) {
        if (patrols[i]->command_queue().front().from_patrol) {
            took.push_back(i);
        }
        if (i % 2 == 1) {
            wanted.push_back(i);
        }
    }
    CHECK(took == wanted);
}

namespace {

/// A player's drag of order `id` of `u` to (x, z).
void move_order_to(SimState& sim, const Unit& u, osc::u32 id, osc::f32 x, osc::f32 z) {
    osc::sim::SimCallbackEntry cb;
    cb.func_name = osc::sim::kSetCommandTargetCallback;
    cb.args["Command"] = static_cast<double>(id);
    cb.args["X"] = static_cast<double>(x);
    cb.args["Z"] = static_cast<double>(z);
    cb.unit_ids = {u.entity_id()};
    sim.run_sim_callback(cb);
}

} // namespace

TEST_CASE("A patrol's reclaim, its patrol point moved, ends with the point in sight, and walks "
          "there first out of it; the patrol keeps the props it took up",
          "[patrol][order_edit]") {
    const bool in_sight = GENERATE(true, false);
    CAPTURE(in_sight);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");
    sim.set_fog_of_war(in_sight ? "none" : "explored");
    sim.set_victory_condition("sandbox");
    sim.build_intel_grids();
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    eng->push_command(patrol(60.0f, 10.0f, 1), true);
    eng->push_command(patrol(60.0f, 60.0f, 2), false);
    tick_until([&] { sim.tick(); }, "the patrol reaches its first point", 400,
               [&] { return eng->command_queue().front().command_id == 2; });
    rock(sim, 62.0f, 40.0f, 1.0f, 0.0f);
    tick_until([&] { sim.tick(); }, "the patrol breaks off for the rock", 24,
               [&] { return eng->command_queue().front().from_patrol; });
    REQUIRE(eng->command_queue().front().type == CommandType::Reclaim);
    move_order_to(sim, *eng, 2, 20.0f, 100.0f);
    const auto reclaims = [&] {
        const auto& head = eng->command_queue().front();
        return head.from_patrol && head.type == CommandType::Reclaim && !head.target_id;
    };
    REQUIRE(reclaims());
    CHECK(eng->command_queue().front().target_pos.z == 100.0f);
    if (in_sight) {
        tick_until([&] { sim.tick(); }, "the reclaim ends", 10, [&] { return !reclaims(); });
        CHECK(eng->position().z < 50.0f);
        CHECK(break_offs(sim, *eng, CommandType::Reclaim, 20).empty());
    } else {
        tick_until([&] { sim.tick(); }, "the reclaim walks to the point", 10,
                   [&] {
                       const osc::sim::Vector3 goal = eng->navigator().goal();
                       return reclaims() && eng->navigator().busy() &&
                              std::hypot(goal.x - 20.0f, goal.z - 100.0f) < 3.0f;
                   });
        tick_until([&] { sim.tick(); }, "the reclaim ends there", 400, [&] { return !reclaims(); });
        CHECK(std::hypot(eng->position().x - 20.0f, eng->position().z - 100.0f) < 4.0f);
    }
}

TEST_CASE("A patrol's repair, its patrol point moved, ends", "[patrol][order_edit]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    eng->push_command(patrol(90.0f, 10.0f, 1), true);
    store(sim, 900.0, 900.0);
    Unit* ally = still(sim, 0, 30.0f, 14.0f);
    ally->set_health(50.0f);
    tick_until([&] { sim.tick(); }, "the patrol breaks off to repair", 40,
               [&] { return eng->command_queue().front().from_patrol; });
    REQUIRE(eng->command_queue().front().type == CommandType::Repair);
    move_order_to(sim, *eng, 1, 90.0f, 40.0f);
    const auto repairs = [&] {
        const auto& head = eng->command_queue().front();
        return head.from_patrol && head.type == CommandType::Repair && !head.target_id;
    };
    REQUIRE(repairs());
    tick_until([&] { sim.tick(); }, "the repair ends", 10, [&] { return !repairs(); });
    CHECK_FALSE(eng->repair_target_id() == ally->entity_id());
}

TEST_CASE("A patrol's fight ends as its patrol point is moved, and the patrol goes on",
          "[patrol][order_edit]") {
    const bool moved = GENERATE(true, false);
    CAPTURE(moved);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* tank = walker(sim, 10.0f, 10.0f);
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 5.0f;
    tank->add_weapon(std::move(gun));
    tank->set_guard_scan_radius(20.0f);
    still(sim, 1, 40.0f, 25.0f);
    tank->push_command(patrol(100.0f, 10.0f, 1), true);
    tick_until([&] { sim.tick(); }, "the patrol breaks off", 80,
               [&] { return tank->command_queue().front().from_patrol; });
    REQUIRE(tank->command_queue().front().type == CommandType::Attack);
    if (moved) {
        move_order_to(sim, *tank, 1, 10.0f, 100.0f);
    }
    for (int t = 0; t < 10; ++t) {
        sim.tick();
    }
    const auto& head = tank->command_queue().front();
    CHECK((head.from_patrol && head.type == CommandType::Attack) == !moved);
    if (moved) {
        CHECK(head.type == CommandType::Patrol);
        CHECK(head.target_pos.z == 100.0f);
    }
}

TEST_CASE("The cursor skips a unit in a carrier and another army's held or off the playable area",
          "[selection]") {
    const int army = GENERATE(0, 1);
    const std::string held =
        GENERATE(as<std::string>{}, "", "TRANSPORTATION", "CARRIER", "parent", "off");
    CAPTURE(army, held);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* unit = still(sim, army, 40.0f, 40.0f);
    Unit* holder = still(sim, army, 100.0f, 100.0f);
    if (held == "TRANSPORTATION" || held == "CARRIER") {
        holder->add_category(held);
        unit->set_transport_id(holder->entity_id());
    } else if (held == "parent") {
        unit->set_parent(holder->entity_id(), 0);
    } else if (held == "off") {
        sim.set_playable_rect(0.0f, 0.0f, 30.0f, 30.0f);
    }
    osc::renderer::InputHandler input;
    input.set_player_army(0);

    const bool picked = input.unit_under(sim, 40.0f, 40.0f) == unit->entity_id();
    CHECK(picked == (held != "CARRIER" && (army == 0 || held.empty())));
}

TEST_CASE("A right click reclaims no unit aboard a transport or attached to an entity",
          "[reclaim]") {
    const std::string held = GENERATE(as<std::string>{}, "", "transport", "parent");
    CAPTURE(held);
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    two_armies(sim);
    Unit* eng = engineer(sim, 10.0f, 10.0f);
    eng->add_command_cap("RULEUCC_Move");
    eng->add_command_cap("RULEUCC_Reclaim");
    Unit* target = still(sim, 0, 40.0f, 10.0f);
    target->add_category("RECLAIMFRIENDLY");
    target->add_category("RECLAIMABLE");
    Unit* holder = still(sim, 0, 100.0f, 100.0f);
    if (held == "transport") {
        target->set_transport_id(holder->entity_id());
    } else if (held == "parent") {
        target->set_parent(holder->entity_id(), 0);
    }
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({eng->entity_id()});

    const auto orders = input.right_click_orders(sim, 40.0f, 10.0f);
    REQUIRE(orders.size() == 1);
    CHECK((orders.front().first.type == CommandType::Reclaim) == held.empty());
}
