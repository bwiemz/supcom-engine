// Tests for SimState::route_command — the seam that schedules a player's
// orders (single-player) or sends them to the lockstep sink (multiplayer),
// while AI and script orders, issued inside a tick, apply directly. This is
// the decision the Issue* bindings and player-input path rely on.

#include <catch2/catch_test_macros.hpp>

#include "sim/manipulator.hpp"
#include "sim/shield.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"

extern "C" {
#include <lua.h>
}

#include <vector>

using osc::sim::CommandType;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

osc::sim::EntityId spawn_unit(SimState& sim) {
    auto u = std::make_unique<Unit>();
    u->set_army(0);
    u->set_max_speed(6.0f); // so a Move lasts past the tick it starts in
    return sim.entity_registry().register_entity(std::move(u));
}

UnitCommand move_to(osc::f32 x, osc::f32 z) {
    UnitCommand c;
    c.type = CommandType::Move;
    c.target_pos = {x, 0.0f, z};
    return c;
}

Unit* unit_of(SimState& sim, osc::sim::EntityId id) {
    return static_cast<Unit*>(sim.entity_registry().find(id));
}

UnitCommand build_of(const char* blueprint, osc::u32 command_id) {
    UnitCommand c;
    c.type = CommandType::BuildFactory;
    c.blueprint_id = blueprint;
    c.command_id = command_id;
    return c;
}

std::vector<osc::u32> order_ids(const Unit& u) {
    std::vector<osc::u32> ids;
    ids.reserve(u.command_queue().size());
    for (const UnitCommand& c : u.command_queue()) {
        ids.push_back(c.command_id);
    }
    return ids;
}

} // namespace

TEST_CASE("A single-player player's order applies in the next beat, and is recorded",
          "[routing][replay]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    auto id = spawn_unit(sim);
    sim.set_recording(true);

    sim.set_human_input_active(true);
    sim.route_command({id}, move_to(100.0f, 0.0f), true);
    sim.set_human_input_active(false);

    // Not at once: Moho applies orders in the sim, as commands.
    CHECK(unit_of(sim, id)->command_queue().empty());
    sim.tick();
    REQUIRE(unit_of(sim, id)->command_queue().size() == 1);
    CHECK(unit_of(sim, id)->command_queue().front().type == CommandType::Move);
    CHECK(unit_of(sim, id)->command_queue().front().command_id != 0); // numbered in its beat
    REQUIRE(sim.recorded_replay().commands.size() == 1);
    CHECK(sim.recorded_replay().commands[0].exec_beat == 1);
}

TEST_CASE("route_command sends local human orders to the sink in multiplayer",
          "[routing]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    auto id = spawn_unit(sim);

    std::vector<osc::sim::EntityId> captured_ids;
    UnitCommand captured_cmd;
    bool captured_clear = false;
    int sink_calls = 0;
    sim.set_local_command_sink(
        [&](const std::vector<osc::sim::EntityId>& ids, const UnitCommand& cmd, bool clear) {
            captured_ids = ids;
            captured_cmd = cmd;
            captured_clear = clear;
            ++sink_calls;
        });

    REQUIRE(sim.multiplayer());

    // With human input active, the order is handed to the network sink and NOT
    // applied to the local unit directly (the session schedules it instead).
    sim.set_human_input_active(true);
    sim.route_command({id}, move_to(250.0f, 0.0f), true);

    CHECK(sink_calls == 1);
    CHECK(captured_ids == std::vector<osc::sim::EntityId>{id});
    CHECK(captured_cmd.type == CommandType::Move);
    CHECK(captured_clear == true);
    CHECK(unit_of(sim, id)->command_queue().empty()); // not applied locally
}

TEST_CASE("route_command keeps AI/sim orders direct even in multiplayer",
          "[routing]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    auto id = spawn_unit(sim);

    int sink_calls = 0;
    sim.set_local_command_sink(
        [&](const std::vector<osc::sim::EntityId>&, const UnitCommand&, bool) { ++sink_calls; });
    REQUIRE(sim.multiplayer());

    // Human input NOT active → this is a deterministic AI/sim order. It must
    // apply directly on every client and never be broadcast.
    sim.set_human_input_active(false);
    sim.route_command({id}, move_to(300.0f, 0.0f), true);

    CHECK(sink_calls == 0);
    CHECK(unit_of(sim, id)->command_queue().size() == 1);
}

TEST_CASE("route_command Stop clears the queue directly in single-player",
          "[routing]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    auto id = spawn_unit(sim);

    // Give the unit an order, then Stop it.
    sim.route_command({id}, move_to(100.0f, 0.0f), true);
    REQUIRE(unit_of(sim, id)->command_queue().size() == 1);

    UnitCommand stop;
    stop.type = CommandType::Stop;
    sim.route_command({id}, stop, true);

    // Stop clears the queue outright (not a queued Stop order).
    CHECK(unit_of(sim, id)->command_queue().empty());
}

TEST_CASE("A factory's next unit of an order waits while its queue is blocked", "[routing]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    auto id = spawn_unit(sim);
    Unit& u = *unit_of(sim, id);
    UnitCommand build;
    build.type = CommandType::BuildFactory;
    build.blueprint_id = "x";
    build.count = 2;
    build.max_count = 2;
    build.begun = true;
    build.rolloff_wait = 1;
    u.push_command(build, false);
    u.set_block_command_queue(true);
    sim.tick();
    REQUIRE(u.command_queue().size() == 1);
    CHECK(u.command_queue().front().count == 1);
    CHECK_FALSE(u.command_queue().front().begun);
}

TEST_CASE("route_command Stop goes to the sink for a networked human", "[routing]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    auto id = spawn_unit(sim);
    sim.route_command({id}, move_to(100.0f, 0.0f), true);

    CommandType captured_type = CommandType::Move;
    int sink_calls = 0;
    sim.set_local_command_sink(
        [&](const std::vector<osc::sim::EntityId>&, const UnitCommand& cmd, bool) {
            captured_type = cmd.type;
            ++sink_calls;
        });
    sim.set_human_input_active(true);

    UnitCommand stop;
    stop.type = CommandType::Stop;
    sim.route_command({id}, stop, true);

    // Broadcast to peers; not cleared locally (the session schedules it).
    CHECK(sink_calls == 1);
    CHECK(captured_type == CommandType::Stop);
    CHECK(unit_of(sim, id)->command_queue().size() == 1);
}

TEST_CASE("clear_local_command_sink returns to single-player behavior",
          "[routing]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    auto id = spawn_unit(sim);

    sim.set_local_command_sink(
        [&](const std::vector<osc::sim::EntityId>&, const UnitCommand&, bool) {});
    sim.set_human_input_active(true);
    REQUIRE(sim.multiplayer());

    sim.clear_local_command_sink();
    CHECK_FALSE(sim.multiplayer());
    sim.route_command({id}, move_to(400.0f, 0.0f), true);
    CHECK(unit_of(sim, id)->command_queue().empty()); // scheduled, not sent
    sim.tick();
    CHECK(unit_of(sim, id)->command_queue().size() == 1);
}

TEST_CASE("An enhancing unit takes no order that clears its queue but Stop", "[routing]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    const auto id = spawn_unit(sim);
    Unit* acu = unit_of(sim, id);
    UnitCommand enhance;
    enhance.type = CommandType::Script;
    enhance.command_id = 7;
    acu->push_command(enhance, true);
    acu->set_unit_state("Enhancing", true);

    enhance.command_id = 0;
    CHECK(sim.route_command({id}, move_to(100.0f, 0.0f), true) == 0);
    CHECK(sim.route_command({id}, enhance, true) == 0);
    REQUIRE(acu->command_queue().size() == 1);
    CHECK(acu->command_queue().front().command_id == 7);
    CHECK(sim.route_command({id}, move_to(100.0f, 0.0f), false) != 0);
    CHECK(acu->command_queue().size() == 2);

    UnitCommand stop;
    stop.type = CommandType::Stop;
    sim.route_command({id}, stop, true);
    CHECK(acu->command_queue().empty());
}

TEST_CASE("An order given an insert index goes in before that order, and nowhere once it is gone",
          "[routing]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    auto id = spawn_unit(sim);
    Unit& u = *unit_of(sim, id);
    u.add_category("FACTORY");
    u.set_block_command_queue(true);
    u.push_command(build_of("a", 101), false);
    u.push_command(build_of("b", 102), false);
    UnitCommand more = build_of("b", 103);
    more.insert_before = 102;
    sim.schedule_command(0, {id}, more, false);
    more.command_id = 104;
    more.insert_before = 101;
    sim.schedule_command(0, {id}, more, false);
    more.command_id = 105;
    more.insert_before = 99;
    sim.schedule_command(0, {id}, more, false);

    const auto view = sim.queues_with_pending().at(id);
    std::vector<osc::u32> shown;
    shown.reserve(view.orders.size());
    for (const UnitCommand& c : view.orders) {
        shown.push_back(c.command_id);
    }
    CHECK(shown == std::vector<osc::u32>{104, 101, 103, 102});
    CHECK(view.pending == std::vector<bool>{true, false, true, false});

    sim.tick();
    CHECK(order_ids(u) == std::vector<osc::u32>{104, 101, 103, 102});

    more.command_id = 106;
    more.insert_before = 101;
    sim.schedule_command(0, {id}, more, true);
    sim.tick();
    CHECK(u.command_queue().empty());
}

TEST_CASE("An order put in ahead of a factory's build under way ends when that build does, and "
          "the build's own order starts over",
          "[routing]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    auto id = spawn_unit(sim);
    Unit& u = *unit_of(sim, id);
    u.add_category("FACTORY");
    UnitCommand build = build_of("a", 201);
    build.count = 2;
    build.max_count = 2;
    build.begun = true;
    build.rolloff_wait = 1;
    build.serial = 7;
    u.push_command(build, false);
    u.set_block_command_queue(true);
    UnitCommand more = build_of("a", 202);
    more.insert_before = 201;
    sim.schedule_command(0, {id}, more, false);
    sim.tick();
    REQUIRE(order_ids(u) == std::vector<osc::u32>{201});
    CHECK(u.command_queue().front().count == 2);
    CHECK(u.command_queue().front().max_count == 2);
    CHECK(u.command_queue().front().serial == 7);
    CHECK_FALSE(u.command_queue().front().begun);
}
