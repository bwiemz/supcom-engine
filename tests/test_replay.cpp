// Replay tests: record the command stream, serialize it, and re-feed it into a
// fresh sim to reproduce the match bit-for-bit (via the sync checksum).

#include <catch2/catch_test_macros.hpp>

#include "app/app_internal.hpp"
#include "core/profiler.hpp"
#include "sim/army_brain.hpp"
#include "sim/command_codec.hpp"
#include "sim/command_scheduler.hpp"
#include "sim/lockstep_session.hpp"
#include "sim/net_transport.hpp"
#include "sim/manipulator.hpp"
#include "sim/replay.hpp"
#include "sim/shield.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lua.h>
}

#include <limits>
#include <memory>
#include <string>
#include <vector>

using osc::sim::CommandType;
using osc::sim::EntityId;
using osc::sim::Replay;
using osc::sim::ScheduledCommand;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::test::tick_until;

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

// Identical initial world in both the recorded and replayed sims (a real replay
// gets this from the deterministic map/scenario setup).
std::vector<EntityId> setup(SimState& sim) {
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");
    std::vector<EntityId> ids;
    for (int i = 0; i < 3; ++i) {
        auto u = std::make_unique<Unit>();
        u->set_army(i % 2);
        u->set_max_speed(6.0f);
        u->set_position({static_cast<osc::f32>(i * 20), 0.0f, 0.0f});
        ids.push_back(sim.entity_registry().register_entity(std::move(u)));
    }
    return ids;
}

UnitCommand move_to(osc::f32 x, osc::f32 z) {
    UnitCommand c;
    c.type = CommandType::Move;
    c.target_pos = {x, 0.0f, z};
    return c;
}

} // namespace

TEST_CASE("Replay serialize/deserialize round-trips", "[replay]") {
    Replay r;
    r.final_beat = 42;
    r.command_delay = 2;
    r.victory_condition = "domination";

    ScheduledCommand a;
    a.exec_beat = 5;
    a.source = 1;
    a.clear_existing = true;
    a.command.type = CommandType::Move;
    a.command.target_pos = {12.5f, 0.0f, -7.25f};
    a.command.target_id = EntityId::of(99, 1);
    a.command.blueprint_id = "uel0001";
    a.unit_ids = {EntityId::of(3, 1), EntityId::of(4, 1), EntityId::of(5, 1)};
    r.commands.push_back(a);

    ScheduledCommand b;
    b.exec_beat = 9;
    b.source = 0;
    b.clear_existing = false;
    b.command.type = CommandType::Attack;
    b.command.target_id = EntityId::of(7, 1);
    b.unit_ids = {EntityId::of(8, 1)};
    r.commands.push_back(b);

    std::vector<osc::u8> bytes = r.serialize();
    Replay out;
    REQUIRE(Replay::deserialize(bytes, out));

    CHECK(out.version == Replay::kVersion);
    CHECK(out.final_beat == 42);
    CHECK(out.command_delay == 2);
    CHECK(out.victory_condition == "domination");
    REQUIRE(out.commands.size() == 2);

    CHECK(out.commands[0].exec_beat == 5);
    CHECK(out.commands[0].source == 1);
    CHECK(out.commands[0].clear_existing);
    CHECK(out.commands[0].command.type == CommandType::Move);
    CHECK(out.commands[0].command.target_pos.x == 12.5f);
    CHECK(out.commands[0].command.target_pos.z == -7.25f);
    CHECK(out.commands[0].command.target_id == a.command.target_id);
    CHECK(out.commands[0].command.blueprint_id == "uel0001");
    CHECK(out.commands[0].unit_ids == a.unit_ids);

    CHECK(out.commands[1].command.type == CommandType::Attack);
    CHECK_FALSE(out.commands[1].clear_existing);
    CHECK(out.commands[1].unit_ids == b.unit_ids);
}

TEST_CASE("Replay deserialize rejects bad data", "[replay]") {
    Replay out;
    CHECK_FALSE(Replay::deserialize({}, out));                 // empty
    CHECK_FALSE(Replay::deserialize({'X', 'X', 'X', 'X'}, out)); // bad magic
    std::vector<osc::u8> truncated = {'O', 'S', 'C', 'R', 1};    // header cut off
    CHECK_FALSE(Replay::deserialize(truncated, out));
    CHECK(out.commands.empty());
}

TEST_CASE("Recording keeps what the sim applies, and a checksum each tick", "[replay]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    auto ids = setup(sim);
    sim.set_recording(true);

    sim.schedule_command(0, {ids[0]}, move_to(50.0f, 0.0f), true); // exec 1
    sim.tick();
    sim.tick();
    sim.schedule_command(1, {ids[1]}, move_to(0.0f, 50.0f), true); // exec 3, not run

    const Replay& r = sim.recorded_replay();
    REQUIRE(r.commands.size() == 1); // only what ran
    CHECK(r.commands[0].exec_beat == 1);
    CHECK(r.final_beat == 2);
    CHECK(r.checksum_from == 1);
    REQUIRE(r.checksums.size() == 2);
    CHECK(r.checksums[1] == sim.compute_sync_checksum());
    CHECK_FALSE(r.build.empty());

    sim.tick();
    CHECK(sim.recorded_replay().commands.size() == 2);
    CHECK(sim.recorded_replay().commands[1].exec_beat == 3);
}

TEST_CASE("A player's order to a place that isn't a number is dropped, and not recorded",
          "[replay][commands]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    auto ids = setup(sim);
    sim.set_recording(true);
    const osc::f32 nan = std::numeric_limits<osc::f32>::quiet_NaN();
    const osc::f32 inf = std::numeric_limits<osc::f32>::infinity();
    const auto queued = [&](EntityId id) {
        return static_cast<const osc::sim::Unit*>(sim.entity_registry().find(id))
            ->command_queue()
            .size();
    };

    sim.schedule_command(0, {ids[0]}, move_to(nan, 0.0f), true);
    UnitCommand facing = move_to(10.0f, 10.0f);
    facing.has_facing = true;
    facing.facing = inf;
    sim.schedule_command(0, {ids[2]}, facing, true);
    sim.tick();
    CHECK(queued(ids[0]) == 0);
    CHECK(queued(ids[2]) == 0);
    CHECK(sim.recorded_replay().commands.empty());

    // A finite one still goes through
    sim.schedule_command(0, {ids[0]}, move_to(10.0f, 10.0f), true);
    sim.tick();
    CHECK(queued(ids[0]) == 1);
    CHECK(sim.recorded_replay().commands.size() == 1);
}

TEST_CASE("A replay's game ends on the tick that ended it, and its beats go on to the end",
          "[replay]") {
    const auto end_at_tick_5 = [](SimState& sim) {
        sim.set_beat_observer([&sim](const SimState&) {
            if (sim.tick_count() == 5) {
                sim.set_game_ended(true);
            }
        });
    };
    LuaGuard ga;
    SimState a(ga.L, nullptr);
    setup(a);
    end_at_tick_5(a);
    a.set_recording(true);
    for (int i = 0; i < 10; ++i) {
        a.tick();
    }
    CHECK(a.tick_count() == 5);
    CHECK(a.recorded_replay().final_beat == 10);

    LuaGuard gb;
    SimState b(gb.L, nullptr);
    setup(b);
    end_at_tick_5(b);
    osc::sim::ReplayPlayback playback(a.recorded_replay());
    playback.start(b);
    tick_until(
        [&] {
            b.tick();
            CHECK(playback.check(b));
        },
        "the playback plays every recorded beat", 20, [&] { return playback.finished(b); });
    CHECK(b.beat_count() == 10);
    CHECK(b.tick_count() == 5);
}

TEST_CASE("A replay holds the pauses it recorded and runs the commands given in them",
          "[replay][pause]") {
    const auto engine_callback = [](const char* name) {
        osc::sim::SimCallbackEntry cb;
        cb.func_name = name;
        return cb;
    };
    LuaGuard ga;
    SimState a(ga.L, nullptr);
    auto ids = setup(a);
    a.set_recording(true);
    a.tick();
    a.tick();
    a.schedule_callback(0, engine_callback(osc::sim::kRequestPauseCallback));
    a.tick();
    a.schedule_command(0, {ids[0]}, move_to(50.0f, 0.0f), true);
    a.tick();
    a.tick();
    a.schedule_callback(0, engine_callback(osc::sim::kResumeCallback));
    for (int i = 0; i < 4; ++i) {
        a.tick();
    }
    REQUIRE(a.tick_count() == 6);
    Replay recorded;
    REQUIRE(Replay::deserialize(a.recorded_replay().serialize(), recorded));

    LuaGuard gb;
    SimState b(gb.L, nullptr);
    auto bids = setup(b);
    osc::sim::ReplayPlayback playback(recorded);
    playback.start(b);
    std::vector<osc::u32> ticks;
    tick_until(
        [&] {
            b.tick();
            CHECK(playback.check(b));
            ticks.push_back(b.tick_count());
            if (b.beat_count() == 4) {
                CHECK(b.paused());
                const auto* mover = static_cast<const Unit*>(b.entity_registry().find(bids[0]));
                CHECK(mover->command_queue().size() == 1);
            }
        },
        "the playback plays every recorded beat", 20, [&] { return playback.finished(b); });
    CHECK(ticks == std::vector<osc::u32>{1, 2, 2, 2, 2, 3, 4, 5, 6});
    CHECK(b.compute_sync_checksum() == a.compute_sync_checksum());
}

TEST_CASE("A lockstep peer's recording holds the other peers' commands", "[replay][lockstep]") {
    LuaGuard ga, gb;
    SimState a(ga.L, nullptr), b(gb.L, nullptr);
    auto ids = setup(a);
    setup(b);
    b.set_recording(true);
    osc::sim::LoopbackHub hub;
    osc::sim::LoopbackTransport ta(hub, hub.add_endpoint());
    osc::sim::LoopbackTransport tb(hub, hub.add_endpoint());
    osc::sim::LockstepSession sa(a, ta, 0, {0, 1});
    osc::sim::LockstepSession sb(b, tb, 1, {0, 1});
    a.set_local_command_sink([&](const std::vector<EntityId>& u, const UnitCommand& c, bool clear) {
        sa.submit_local(u, c, clear);
    });
    const auto exchange = [&] {
        sa.send_frame();
        sb.send_frame();
        sa.receive_and_advance();
        sb.receive_and_advance();
    };
    exchange();
    a.set_human_input_active(true); // A's player orders a move
    a.route_command({ids[0]}, move_to(80.0f, 0.0f), true);
    a.set_human_input_active(false);
    tick_until(exchange, "B's recording holds A's move", 10,
               [&] { return !b.recorded_replay().commands.empty(); });
    REQUIRE(b.recorded_replay().commands.size() == 1);
    CHECK(b.recorded_replay().commands[0].source == 0);
}

TEST_CASE("Playback checks every tick against the recording", "[replay][sync]") {
    Replay recorded;
    std::vector<EntityId> ids;
    {
        LuaGuard g;
        SimState a(g.L, nullptr);
        a.set_seed(99);
        ids = setup(a);
        a.set_recording(true);
        a.schedule_command(0, {ids[0]}, move_to(300.0f, 0.0f), true);
        for (int i = 0; i < 10; ++i) a.tick();
        a.set_human_input_active(true);
        a.route_command({ids[1]}, move_to(0.0f, 300.0f), true);
        a.set_human_input_active(false);
        for (int i = 0; i < 20; ++i) a.tick();
        REQUIRE(Replay::deserialize(a.recorded_replay().serialize(), recorded));
    }
    auto play = [&](const Replay& replay) {
        LuaGuard g;
        SimState b(g.L, nullptr);
        b.set_seed(replay.seed);
        setup(b);
        osc::sim::ReplayPlayback playback(replay);
        playback.start(b);
        // A player's order during playback is not part of the game.
        b.set_human_input_active(true);
        b.route_command({ids[2]}, move_to(-300.0f, 0.0f), true);
        b.set_human_input_active(false);
        tick_until(
            [&] {
                b.tick();
                playback.check(b);
            },
            "the playback ends or diverges", 60,
            [&] { return playback.finished(b) || playback.diverged_at() != 0; });
        return playback.diverged_at();
    };
    CHECK(play(recorded) == 0);

    // A replay whose order differs diverges when the order runs.
    Replay tampered = recorded;
    REQUIRE(tampered.commands.size() == 2);
    tampered.commands[1].command.target_pos.x = 50.0f;
    CHECK(play(tampered) == tampered.commands[1].exec_beat);
}

TEST_CASE("Playing a replay with the profiler on profiles every beat", "[replay][profile]") {
    Replay recorded;
    {
        LuaGuard g;
        SimState a(g.L, nullptr);
        setup(a);
        a.set_recording(true);
        for (int i = 0; i < 12; ++i) {
            a.tick();
        }
        REQUIRE(Replay::deserialize(a.recorded_replay().serialize(), recorded));
    }
    REQUIRE(recorded.final_beat == 12);

    auto& profiler = osc::Profiler::instance();
    REQUIRE_FALSE(profiler.enabled());
    LuaGuard g;
    SimState b(g.L, nullptr);
    setup(b);
    const auto tick_zone = [&profiler] {
        for (osc::u32 i = 0; i < profiler.zone_count(); ++i) {
            if (std::string(profiler.zone_stats()[i].name) == "Sim::tick") {
                return profiler.zone_stats()[i];
            }
        }
        return osc::ProfileZoneStats{};
    };
    const osc::u32 frames_before = profiler.frame_count();
    const osc::ProfileZoneStats before = tick_zone();
    profiler.set_enabled(true);
    const int code = osc::app::play_replay(b, recorded);
    profiler.set_enabled(false);

    CHECK(code == 0);
    CHECK(profiler.frame_count() - frames_before == 12);
    const osc::ProfileZoneStats after = tick_zone();
    CHECK(after.total_calls - before.total_calls == 12);
    CHECK(after.total_us > before.total_us);
}

TEST_CASE("A replay carries the game's setup", "[replay]") {
    Replay r;
    r.has_setup = true;
    r.setup.scenario = "/maps/SCMP_009/SCMP_009_scenario.lua";
    r.setup.seed = 4242;
    r.setup.army_count = 2;
    osc::sim::ArmySlotConfig human;
    human.configured = true;
    human.faction = 3;
    human.team = 2;
    human.start_spot = 2;
    human.player_color = -1;
    human.slot = 2;
    osc::sim::ArmySlotConfig ai = human;
    ai.human = false;
    ai.ai_personality = "rush";
    ai.slot = 5;
    r.setup.slots = {human, ai};
    r.setup.options.configured = true;
    r.setup.options.set_string("Victory", "demoralization");
    r.setup.options.set_number("UnitCap", 500);
    r.setup.options.set_bool("CheatsEnabled", false);
    r.setup.options.restricted_categories = {"NUKE"};
    r.setup.ai_armies = {1};
    r.setup.cheat_mult = 2.0;
    r.setup.mods = std::string("\x05\x01\x00\x00\x00mods", 9); // any bytes
    r.setup.moho_random = true;
    r.setup.moho_pathing = true;
    r.setup.civilians = true;
    r.checksum_from = 1;
    r.checksums = {0xdeadbeef, 0x12345678};

    Replay out;
    REQUIRE(Replay::deserialize(r.serialize(), out));
    REQUIRE(out.has_setup);
    CHECK(out.setup.scenario == r.setup.scenario);
    CHECK(out.setup.seed == 4242);
    CHECK(out.setup.army_count == 2);
    REQUIRE(out.setup.slots.size() == 2);
    CHECK(out.setup.slots[0].faction == 3);
    CHECK(out.setup.slots[0].player_color == -1);
    CHECK_FALSE(out.setup.slots[1].human);
    CHECK(out.setup.slots[1].ai_personality == "rush");
    CHECK(out.setup.slots[0].slot == 2); // their lobby slots (version 9)
    CHECK(out.setup.slots[1].slot == 5);
    REQUIRE(out.setup.options.values.size() == 3);
    CHECK(out.setup.options.values[1].first == "UnitCap");
    CHECK(out.setup.options.values[1].second.number_value == 500);
    CHECK(out.setup.options.values[2].second.type == osc::sim::GameOptionValue::Type::Boolean);
    CHECK(out.setup.options.restricted_categories == std::vector<std::string>{"NUKE"});
    CHECK(out.setup.ai_armies == std::vector<int>{1});
    CHECK(out.setup.cheat_mult == 2.0);
    CHECK(out.setup.mods == r.setup.mods); // the game's mods (version 10)
    CHECK(out.setup.moho_random);
    CHECK(out.setup.moho_pathing); // the game's pathing (version 16)
    CHECK(out.setup.civilians);    // its civilians (version 19)
    CHECK(out.checksums == r.checksums);

    // Cut short anywhere, it is refused whole.
    auto bytes = r.serialize();
    for (size_t cut : {bytes.size() - 1, bytes.size() / 2, size_t{20}}) {
        std::vector<osc::u8> part(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(cut));
        CHECK_FALSE(Replay::deserialize(part, out));
    }
}

TEST_CASE("A version 8 replay's armies keep their own places", "[replay]") {
    // Before version 9 a setup's slots carried no lobby slot
    std::vector<osc::u8> bytes;
    osc::sim::ByteWriter w(bytes);
    for (char c : {'O', 'S', 'C', 'R'}) w.u8v(static_cast<osc::u8>(c));
    w.u32v(8);  // version
    w.u32v(12); // final tick
    w.u32v(0);  // command delay
    w.u64v(77); // seed
    w.str("domination");
    w.str("build");
    w.u8v(1); // has a setup
    w.str("/maps/x/x_scenario.lua");
    w.u64v(77);
    w.u32v(1); // army count
    w.u32v(1); // one slot:
    w.u8v(1);  //   configured
    w.u8v(1);  //   human
    for (osc::u32 v : {1u, 1u, 1u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0u}) w.u32v(v);
    w.str(""); //   AI personality
    w.u8v(0);  // options
    w.u32v(0);
    w.u32v(0);
    w.u32v(0); // AI armies
    w.str("adaptive");
    w.f64v(1.0);
    w.f64v(1.0);
    w.u32v(0); // checksum trail
    w.u32v(0);
    w.u32v(0); // commands
    Replay out;
    REQUIRE(Replay::deserialize(bytes, out));
    REQUIRE(out.setup.slots.size() == 1);
    CHECK(out.setup.slots[0].slot == 0);
    CHECK(out.setup.mods.empty()); // before version 10: none
    CHECK_FALSE(out.setup.moho_pathing); // before version 16: none
    CHECK_FALSE(out.setup.civilians);    // before version 19: none
    CHECK_FALSE(osc::app::recorded_moho_pathing(out));
    CHECK(osc::sim::session_army_names(out.setup, {"ARMY_1", "ARMY_2"}) ==
          std::vector<std::string>{"ARMY_1"});
}

TEST_CASE("A version 3 replay still loads, without a setup", "[replay]") {
    std::vector<osc::u8> bytes;
    osc::sim::ByteWriter w(bytes);
    for (char c : {'O', 'S', 'C', 'R'}) w.u8v(static_cast<osc::u8>(c));
    w.u32v(3);  // version
    w.u32v(12); // final tick
    w.u32v(0);  // command delay
    w.u64v(77); // seed
    w.str("domination");
    w.u32v(0); // commands
    Replay out;
    REQUIRE(Replay::deserialize(bytes, out));
    CHECK(out.version == 3);
    CHECK(out.seed == 77);
    CHECK_FALSE(out.has_setup);
    CHECK(out.checksums.empty());
}

TEST_CASE("A formation order round-trips; a version 4 command loads without one", "[replay]") {
    Replay r;
    ScheduledCommand c;
    c.exec_beat = 5;
    c.command.type = CommandType::Move;
    c.command.target_pos = {10.0f, 0.0f, 20.0f};
    c.command.formation = "AttackFormation";
    c.command.has_facing = true;
    c.command.facing = 1.5f;
    c.command.form_move = false;
    c.unit_ids = {EntityId::of(3, 1), EntityId::of(4, 1)};
    r.commands.push_back(c);
    Replay out;
    REQUIRE(Replay::deserialize(r.serialize(), out));
    REQUIRE(out.commands.size() == 1);
    CHECK(out.commands[0].command.formation == "AttackFormation");
    CHECK(out.commands[0].command.has_facing);
    CHECK(out.commands[0].command.facing == 1.5f);
    CHECK_FALSE(out.commands[0].command.form_move);
    CHECK(out.commands[0].unit_ids == c.unit_ids);

    // Version 4 wrote no formation fields.
    std::vector<osc::u8> bytes;
    osc::sim::ByteWriter w(bytes);
    for (char ch : {'O', 'S', 'C', 'R'}) w.u8v(static_cast<osc::u8>(ch));
    w.u32v(4);  // version
    w.u32v(12); // final tick
    w.u32v(0);  // command delay
    w.u64v(77); // seed
    w.str("domination");
    w.str("build");
    w.u8v(0);  // no setup
    w.u32v(0); // checksums from
    w.u32v(0); // no checksums
    w.u32v(1); // one command
    w.u32v(5); // exec tick
    w.u32v(0); // source
    w.u8v(1);  // clear
    w.u8v(static_cast<osc::u8>(CommandType::Move));
    w.f32v(10.0f);
    w.f32v(0.0f);
    w.f32v(20.0f);
    w.u32v(0); // target id
    w.u32v(9); // command id
    w.str(""); // blueprint
    w.u32v(1); // one unit
    w.u32v(3);
    w.u8v(0); // no callback
    REQUIRE(Replay::deserialize(bytes, out));
    REQUIRE(out.commands.size() == 1);
    CHECK(out.commands[0].command.formation.empty());
    CHECK(out.commands[0].unit_ids == std::vector<EntityId>{EntityId::of(2, 1)});
}

TEST_CASE("A factory command round-trips; a version 6 command loads without the flag", "[replay]") {
    // A player's rally order to a factory (M206k) travels with its flag.
    Replay r;
    ScheduledCommand c;
    c.exec_beat = 5;
    c.command.type = CommandType::Move;
    c.command.target_pos = {10.0f, 0.0f, 20.0f};
    c.command.factory = true;
    c.unit_ids = {EntityId::of(3, 1)};
    r.commands.push_back(c);
    Replay out;
    REQUIRE(Replay::deserialize(r.serialize(), out));
    REQUIRE(out.commands.size() == 1);
    CHECK(out.commands[0].command.factory);
    CHECK(out.commands[0].unit_ids == c.unit_ids);

    // Version 6 wrote no flag after the unload list.
    std::vector<osc::u8> bytes;
    osc::sim::ByteWriter w(bytes);
    for (char ch : {'O', 'S', 'C', 'R'}) w.u8v(static_cast<osc::u8>(ch));
    w.u32v(6);  // version
    w.u32v(12); // final tick
    w.u32v(0);  // command delay
    w.u64v(77); // seed
    w.str("domination");
    w.str("build");
    w.u8v(0);  // no setup
    w.u32v(0); // checksums from
    w.u32v(0); // no checksums
    w.u32v(1); // one command
    w.u32v(5); // exec tick
    w.u32v(0); // source
    w.u8v(1);  // clear
    w.u8v(static_cast<osc::u8>(CommandType::Move));
    w.f32v(10.0f);
    w.f32v(0.0f);
    w.f32v(20.0f);
    w.u32v(0); // target id
    w.u32v(9); // command id
    w.str(""); // blueprint
    w.str(""); // formation
    w.u8v(0);  // no facing
    w.f32v(0); // facing
    w.u32v(0); // no unload list
    w.u32v(1); // one unit
    w.u32v(3);
    w.u8v(0); // no callback
    REQUIRE(Replay::deserialize(bytes, out));
    REQUIRE(out.commands.size() == 1);
    CHECK_FALSE(out.commands[0].command.factory);
    CHECK(out.commands[0].unit_ids == std::vector<EntityId>{EntityId::of(2, 1)});
}

TEST_CASE("An order's insert index round-trips; a version 19 command loads to the back",
          "[replay]") {
    Replay r;
    ScheduledCommand c;
    c.exec_beat = 5;
    c.command.type = CommandType::BuildFactory;
    c.command.blueprint_id = "uel0105";
    c.command.command_id = 0x01000009u;
    c.command.insert_before = 0x01000004u;
    c.clear_existing = false;
    c.unit_ids = {EntityId::of(3, 1)};
    r.commands.push_back(c);
    Replay out;
    REQUIRE(Replay::deserialize(r.serialize(), out));
    REQUIRE(out.commands.size() == 1);
    CHECK(out.commands[0].command.insert_before == 0x01000004u);
    CHECK(out.commands[0].unit_ids == c.unit_ids);

    std::vector<osc::u8> bytes;
    osc::sim::ByteWriter w(bytes);
    for (char ch : {'O', 'S', 'C', 'R'}) {
        w.u8v(static_cast<osc::u8>(ch));
    }
    w.u32v(19);
    w.u32v(12);
    w.u32v(0);
    w.u64v(77);
    w.str("domination");
    w.str("build");
    w.u8v(0);
    w.u32v(0);
    w.u32v(0);
    w.u32v(1);
    w.u32v(5);
    w.u32v(0);
    w.u8v(0);
    w.u8v(static_cast<osc::u8>(CommandType::BuildFactory));
    w.f32v(0.0f);
    w.f32v(0.0f);
    w.f32v(0.0f);
    w.u64v(0);
    w.u32v(0x01000009u);
    w.str("uel0105");
    w.str("");
    w.u8v(0);
    w.f32v(0);
    w.u8v(1);
    w.u32v(0);
    w.u8v(0);
    w.str("");
    w.u32v(1);
    w.u64v(EntityId::of(3, 1).key());
    w.u8v(0);
    REQUIRE(Replay::deserialize(bytes, out));
    REQUIRE(out.commands.size() == 1);
    CHECK(out.commands[0].command.insert_before == 0xFFFFFFFFu);
    CHECK(out.commands[0].unit_ids == c.unit_ids);
}

TEST_CASE("A FormAttack, the order it goes with, its formation's orientation and the sources' "
          "pause timeouts round-trip; a version 20 replay loads without them",
          "[replay]") {
    Replay r;
    r.pause_timeouts = {{0, 3}, {1, -1}, {2, 0}};
    ScheduledCommand c;
    c.exec_beat = 5;
    c.command.type = CommandType::Attack;
    c.command.target_id = EntityId::of(9, 1);
    c.command.command_id = 0x01000007u;
    c.command.formation = "AttackFormation";
    c.command.has_facing = true;
    c.command.facing = 180.0f;
    c.command.orientation = {0.0f, 0.0f, 1.0f, 0.0f};
    c.command.form_attack = true;
    c.command.coordinate_with = 0x02000005u;
    c.unit_ids = {EntityId::of(3, 1), EntityId::of(4, 1)};
    r.commands.push_back(c);
    Replay out;
    REQUIRE(Replay::deserialize(r.serialize(), out));
    CHECK(out.pause_timeouts == r.pause_timeouts);
    REQUIRE(out.commands.size() == 1);
    const UnitCommand& back = out.commands[0].command;
    CHECK(back.form_attack);
    CHECK(back.coordinate_with == 0x02000005u);
    CHECK(back.orientation.x == 0.0f);
    CHECK(back.orientation.y == 0.0f);
    CHECK(back.orientation.z == 1.0f);
    CHECK(back.orientation.w == 0.0f);
    CHECK(back.facing == 180.0f);
    CHECK(out.commands[0].unit_ids == c.unit_ids);

    std::vector<osc::u8> bytes;
    osc::sim::ByteWriter w(bytes);
    for (char ch : {'O', 'S', 'C', 'R'}) {
        w.u8v(static_cast<osc::u8>(ch));
    }
    w.u32v(20);
    w.u32v(12);
    w.u32v(0);
    w.u64v(77);
    w.str("domination");
    w.str("build");
    w.u8v(0);
    w.u32v(0);
    w.u32v(0);
    w.u32v(1);
    w.u32v(5);
    w.u32v(0);
    w.u8v(0);
    w.u8v(static_cast<osc::u8>(CommandType::Attack));
    w.f32v(0.0f);
    w.f32v(0.0f);
    w.f32v(0.0f);
    w.u64v(EntityId::of(9, 1).key());
    w.u32v(0x01000007u);
    w.str("");
    w.str("AttackFormation");
    w.u8v(1);
    w.f32v(180.0f);
    w.u8v(1);
    w.u32v(0);
    w.u8v(0);
    w.str("");
    w.u32v(0xFFFFFFFFu);
    w.u32v(2);
    w.u64v(EntityId::of(3, 1).key());
    w.u64v(EntityId::of(4, 1).key());
    w.u8v(0);
    REQUIRE(Replay::deserialize(bytes, out));
    CHECK(out.pause_timeouts.empty());
    REQUIRE(out.commands.size() == 1);
    CHECK_FALSE(out.commands[0].command.form_attack);
    CHECK(out.commands[0].command.coordinate_with == 0);
    CHECK(out.commands[0].command.orientation.w == 1.0f);
    CHECK(out.commands[0].command.formation == "AttackFormation");
    CHECK(out.commands[0].unit_ids == c.unit_ids);
}

TEST_CASE("A recorded replay reproduces the match", "[replay][sync]") {
    // --- Record ---
    LuaGuard ga;
    SimState a(ga.L, nullptr);
    a.set_seed(777); // a game's own seed, not the default
    auto ids = setup(a);
    a.set_recording(true);
    a.schedule_command(0, {ids[0]}, move_to(300.0f, 0.0f), true);
    for (int i = 0; i < 5; ++i) a.tick();
    a.schedule_command(1, {ids[1]}, move_to(0.0f, 300.0f), true);
    a.schedule_command(0, {ids[2]}, move_to(-200.0f, 50.0f), false);
    for (int i = 0; i < 25; ++i) a.tick();
    osc::u32 checksum_a = a.compute_sync_checksum();

    // Persist and reload the replay (full pipeline).
    std::vector<osc::u8> bytes = a.recorded_replay().serialize();
    Replay loaded;
    REQUIRE(Replay::deserialize(bytes, loaded));
    CHECK(loaded.seed == 777);

    // --- Replay into a fresh sim seeded as the recording was, before any
    // of it runs (boot scripts roll numbers too) ---
    LuaGuard gb;
    SimState b(gb.L, nullptr);
    b.set_seed(loaded.seed);
    auto ids_b = setup(b);
    REQUIRE(ids_b == ids); // same id assignment
    b.queue_replay(loaded);
    for (int i = 0; i < 30; ++i) b.tick();

    CHECK(b.compute_sync_checksum() == checksum_a);
    // And the units actually moved (the replay did real work).
    auto* u = static_cast<Unit*>(b.entity_registry().find(ids[0]));
    CHECK(u->position().x > 0.0f);
}

TEST_CASE("A version 1 replay (no seed) still loads, with the default seed", "[replay]") {
    Replay r;
    r.final_beat = 9;
    r.command_delay = 2;
    r.victory_condition = "demoralization";
    std::vector<osc::u8> bytes = r.serialize();
    // Version 1 had no seed: drop the 8 bytes after command_delay and
    // rewrite the version.
    constexpr size_t kSeedAt = 4 + 4 + 4 + 4; // magic, version, final_beat, command_delay
    bytes.erase(bytes.begin() + kSeedAt, bytes.begin() + kSeedAt + 8);
    bytes[4] = 1;

    Replay loaded;
    REQUIRE(Replay::deserialize(bytes, loaded));
    CHECK(loaded.final_beat == 9);
    CHECK(loaded.command_delay == 2);
    CHECK(loaded.victory_condition == "demoralization");
    CHECK(loaded.seed == osc::sim::SimRandom::kDefaultSeed);
}
