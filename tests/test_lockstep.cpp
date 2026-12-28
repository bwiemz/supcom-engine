// Loopback lockstep tests: two in-process sims driven over an INetTransport
// stay bit-for-bit in sync, stall when a peer's frame is missing, and detect a
// desync via exchanged checksums. This is the multiplayer sync engine, verified
// headlessly (no sockets, no game data).

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include "lua/gpgnet_session.hpp"
#include "lua/lua_state.hpp"
#include "sim/army_brain.hpp"
#include "sim/command_codec.hpp"
#include "sim/lockstep_session.hpp"
#include "sim/manipulator.hpp"
#include "sim/net_transport.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/shield.hpp"
#include "sim/sim_state.hpp"
#include "sim/state_io.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lua.h>
}

#include <algorithm>
#include <deque>
#include <memory>
#include <random>
#include <string>
#include <vector>

using osc::sim::CommandType;
using osc::sim::EntityId;
using osc::sim::LockstepSession;
using osc::sim::LoopbackHub;
using osc::sim::LoopbackTransport;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::test::tick_until;

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

EntityId spawn_mover(SimState& sim, osc::f32 speed) {
    auto u = std::make_unique<Unit>();
    u->set_army(0);
    u->set_max_speed(speed);
    u->set_position({0.0f, 0.0f, 0.0f});
    return sim.entity_registry().register_entity(std::move(u));
}

UnitCommand move_to(osc::f32 x, osc::f32 z) {
    UnitCommand c;
    c.type = CommandType::Move;
    c.target_pos = {x, 0.0f, z};
    return c;
}

} // namespace

TEST_CASE("Two lockstep peers stay in sync over a transport", "[lockstep]") {
    LuaGuard ga, gb;
    SimState a(ga.L, nullptr);
    SimState b(gb.L, nullptr);
    EntityId ida = spawn_mover(a, 5.0f);
    EntityId idb = spawn_mover(b, 5.0f);
    REQUIRE(ida == idb);

    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport tb(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1});
    LockstepSession sb(b, tb, 1, {0, 1});

    for (int round = 0; round < 30; ++round) {
        if (round == 0) sa.submit_local({ida}, move_to(500.0f, 0.0f), true);
        sa.send_frame();
        sb.send_frame();
        sa.receive_and_advance();
        sb.receive_and_advance();

        CHECK(a.tick_count() == b.tick_count());
        CHECK(a.compute_sync_checksum() == b.compute_sync_checksum());
    }

    CHECK(a.tick_count() == 30);
    CHECK_FALSE(sa.desynced());
    CHECK_FALSE(sb.desynced());
    // The order issued on peer A took effect on peer B too.
    auto* ub = static_cast<Unit*>(b.entity_registry().find(idb));
    CHECK(ub->position().x > 0.0f);
}

TEST_CASE("A FormAttack reaches the other peer as a FormAttack", "[lockstep]") {
    LuaGuard ga, gb;
    SimState a(ga.L, nullptr);
    SimState b(gb.L, nullptr);
    const EntityId id = spawn_mover(a, 5.0f);
    REQUIRE(spawn_mover(b, 5.0f) == id);
    a.set_recording(true);
    b.set_recording(true);

    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport tb(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1});
    LockstepSession sb(b, tb, 1, {0, 1});

    UnitCommand attack;
    attack.type = CommandType::Attack;
    attack.target_pos = {60.0f, 0.0f, 0.0f};
    attack.form_attack = true;
    for (int round = 0; round < 5; ++round) {
        if (round == 0) {
            sa.submit_local({id}, attack, true);
        }
        sa.send_frame();
        sb.send_frame();
        sa.receive_and_advance();
        sb.receive_and_advance();
    }

    for (const SimState* sim : {&a, &b}) {
        const auto& applied = sim->recorded_replay().commands;
        REQUIRE(applied.size() == 1);
        CHECK(applied[0].command.type == CommandType::Attack);
        CHECK(applied[0].command.form_attack);
    }
    CHECK(a.compute_sync_checksum() == b.compute_sync_checksum());
}

TEST_CASE("Lockstep peers hold on the tick that ended the game", "[lockstep]") {
    LuaGuard ga, gb;
    SimState a(ga.L, nullptr);
    SimState b(gb.L, nullptr);
    for (SimState* sim : {&a, &b}) {
        sim->set_beat_observer([sim](const SimState&) {
            if (sim->tick_count() == 5) {
                sim->set_game_ended(true);
            }
        });
    }

    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport tb(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1});
    LockstepSession sb(b, tb, 1, {0, 1});
    for (int round = 0; round < 30; ++round) {
        sa.send_frame();
        sb.send_frame();
        sa.receive_and_advance();
        sb.receive_and_advance();
    }

    CHECK(a.tick_count() == 5);
    CHECK(b.tick_count() == 5);
    CHECK_FALSE(sa.has_dropped(1));
    CHECK_FALSE(sb.has_dropped(0));
}

TEST_CASE("A peer stalls until every participant confirms the frame", "[lockstep]") {
    LuaGuard ga, gb;
    SimState a(ga.L, nullptr);
    SimState b(gb.L, nullptr);
    spawn_mover(a, 5.0f);
    spawn_mover(b, 5.0f);

    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport tb(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1});
    LockstepSession sb(b, tb, 1, {0, 1});

    // A sends and tries to advance, but B has not sent its frame yet.
    sa.send_frame();
    sa.receive_and_advance();
    CHECK(a.tick_count() == 0); // stalled — waiting for peer 1

    // B sends; now A can advance.
    sb.send_frame();
    sa.receive_and_advance();
    CHECK(a.tick_count() == 1);
}

TEST_CASE("Exchanged checksums flag a desync", "[lockstep]") {
    LuaGuard ga, gb;
    SimState a(ga.L, nullptr);
    SimState b(gb.L, nullptr);
    spawn_mover(a, 5.0f);
    spawn_mover(b, 5.0f);
    // Divergent initial state: A has an extra unit B never gets.
    spawn_mover(a, 5.0f);

    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport tb(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1});
    LockstepSession sb(b, tb, 1, {0, 1});

    for (int round = 0; round < 4; ++round) {
        sa.send_frame();
        sb.send_frame();
        sa.receive_and_advance();
        sb.receive_and_advance();
    }

    CHECK(a.compute_sync_checksum() != b.compute_sync_checksum());
    CHECK((sa.desynced() || sb.desynced())); // divergence detected in-protocol
    // ...and named: an extra entity.
    const auto& domains = sa.desynced() ? sa.desync_domains() : sb.desync_domains();
    CHECK(std::find(domains.begin(), domains.end(), "entities") != domains.end());

    // What a matchmaking client is told of it (GPGNet, M220b): the tick, the
    // army, and the two sides' checksums, which differ
    const LockstepSession& seen = sa.desynced() ? sa : sb;
    const auto report = osc::lua::gpgnet_desync_report(seen, 1);
    CHECK(report.name == "Desync");
    REQUIRE(report.args.size() == 4);
    CHECK(report.args[0].num == static_cast<osc::i32>(seen.desync_beat()));
    CHECK(report.args[0].num > 0);
    CHECK(report.args[1].num == 1);
    CHECK(report.args[2].str.size() == 16);
    CHECK(report.args[2].str != report.args[3].str);
}

TEST_CASE("A desync names the domain that diverged", "[lockstep]") {
    // Only a unit's fire state differs: a player setting, before it moves
    // or fires anything. The report says `units`, and nothing else.
    LuaGuard ga, gb;
    SimState a(ga.L, nullptr);
    SimState b(gb.L, nullptr);
    const auto ida = spawn_mover(a, 5.0f);
    spawn_mover(b, 5.0f);
    static_cast<Unit*>(a.entity_registry().find(ida))->set_fire_state(1);

    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport tb(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1});
    LockstepSession sb(b, tb, 1, {0, 1});
    for (int round = 0; round < 4; ++round) {
        sa.send_frame();
        sb.send_frame();
        sa.receive_and_advance();
        sb.receive_and_advance();
    }
    REQUIRE(sa.desynced());
    CHECK(sa.desync_domains() == std::vector<std::string>{"units"});
    CHECK(sa.desync_beat() >= 1);
}

TEST_CASE("Each differing checksum is a desync naming its peer", "[lockstep]") {
    LuaGuard ga, gb, gc;
    SimState a(ga.L, nullptr);
    SimState b(gb.L, nullptr);
    SimState c(gc.L, nullptr);
    spawn_mover(a, 5.0f);
    spawn_mover(b, 5.0f);
    const auto idc = spawn_mover(c, 5.0f);
    static_cast<Unit*>(c.entity_registry().find(idc))->set_fire_state(1);

    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport tb(hub, hub.add_endpoint());
    LoopbackTransport tc(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1, 2});
    LockstepSession sb(b, tb, 1, {0, 1, 2});
    LockstepSession sc(c, tc, 2, {0, 1, 2});
    for (int round = 0; round < 4; ++round) {
        sa.send_frame();
        sb.send_frame();
        sc.send_frame();
        sa.receive_and_advance();
        sb.receive_and_advance();
        sc.receive_and_advance();
    }
    const auto desyncs = sa.take_desyncs();
    REQUIRE(desyncs.size() >= 2);
    for (const auto& desync : desyncs) {
        CHECK(desync.source == 2);
    }
    CHECK(desyncs[1].beat > desyncs[0].beat);
    CHECK(sa.take_desyncs().empty());
}

TEST_CASE("LockstepSession waits for a silent peer, however long", "[lockstep][drop]") {
    LoopbackHub hub;
    LuaGuard ga, gb;
    SimState a(ga.L, nullptr), b(gb.L, nullptr);
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport tb(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1});
    LockstepSession sb(b, tb, 1, {0, 1});
    const auto round = [&] {
        sa.send_frame();
        sb.send_frame();
        sa.receive_and_advance();
        sb.receive_and_advance();
    };
    for (int r = 0; r < 3; ++r) {
        round();
    }

    // B goes silent for 300 rounds (30 seconds of the game): A holds
    sa.send_frame();
    sa.receive_and_advance();
    const osc::u32 held = a.tick_count();
    for (int r = 0; r < 300; ++r) {
        sa.send_frame();
        sa.receive_and_advance();
    }
    CHECK(a.tick_count() == held);
    CHECK(sa.take_dropped().empty());
    CHECK_FALSE(sa.has_dropped(1));

    for (int r = 0; r < 60; ++r) {
        round();
    }
    CHECK(a.tick_count() >= held + 50);
    CHECK(a.tick_count() == b.tick_count());
    CHECK_FALSE(sb.has_dropped(0));
    CHECK_FALSE(sa.desynced());
    CHECK_FALSE(sb.desynced());
}

TEST_CASE("An ejected peer's late frames don't hold the survivor", "[lockstep][drop]") {
    LoopbackHub hub;
    LuaGuard ga, gb;
    SimState a(ga.L, nullptr), b(gb.L, nullptr);
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport tb(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1});
    LockstepSession sb(b, tb, 1, {0, 1});
    for (int r = 0; r < 3; ++r) {
        sa.send_frame();
        sb.send_frame();
        sa.receive_and_advance();
        sb.receive_and_advance();
    }
    for (int r = 0; r < 5; ++r) {
        sa.send_frame();
        sa.receive_and_advance();
    }
    REQUIRE(sa.eject(1));
    REQUIRE(sa.take_dropped() == std::vector<osc::u32>{1});

    osc::u32 before = a.tick_count();
    sa.send_frame();
    sa.receive_and_advance();
    REQUIRE(a.tick_count() > before);

    // A frame B sends late must not re-register it and stall A again
    sb.send_frame();
    osc::u32 t2 = a.tick_count();
    sa.send_frame();
    sa.receive_and_advance();
    REQUIRE(a.tick_count() > t2);
    REQUIRE(sa.has_dropped(1));
}

TEST_CASE("A peer's frame carries only its own commands", "[lockstep]") {
    LuaGuard g;
    SimState a(g.L, nullptr);
    const EntityId id = spawn_mover(a, 6.0f);
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport raw(hub, hub.add_endpoint()); // writes frames by hand
    LockstepSession sa(a, ta, 0, {0, 1});

    // Frame 1 as `from` would send it, holding one move in `claimed`'s name.
    auto send = [&](osc::u32 from, osc::u32 claimed) {
        std::vector<osc::u8> msg;
        osc::sim::ByteWriter w(msg);
        w.u8v(0); // a frame message
        w.u32v(from);
        w.u32v(1); // frame
        w.u8v(0);  // no checksum: its tick, and each domain's
        w.u32v(0);
        for (size_t i = 0; i < SimState::ChecksumParts::kCount; ++i) w.u64v(0);
        w.u32v(1); // one command
        osc::sim::ScheduledCommand c;
        c.exec_beat = 1;
        c.source = claimed;
        c.command = move_to(100.0f, 0.0f);
        c.unit_ids = {id};
        osc::sim::write_command(w, c);
        raw.broadcast(msg);
    };
    auto* unit = static_cast<Unit*>(a.entity_registry().find(id));

    sa.send_frame();
    send(1, 0); // peer 1 ordering in peer 0's name
    sa.receive_and_advance();
    send(0, 0); // a frame claiming to be this peer's own
    sa.receive_and_advance();
    CHECK(a.tick_count() == 0); // neither confirmed peer 1's frame
    CHECK(unit->command_queue().empty());

    send(1, 1); // peer 1, honestly
    sa.receive_and_advance();
    CHECK(a.tick_count() == 1);
    CHECK(unit->command_queue().size() == 1);
}

namespace {

/// A frame message as `source` would send it: `commands` as they are, whoever
/// and whenever they say they are for.
std::vector<osc::u8> frame_message(osc::u32 source, osc::u32 frame,
                                   const std::vector<osc::sim::ScheduledCommand>& commands = {}) {
    std::vector<osc::u8> msg;
    osc::sim::ByteWriter w(msg);
    w.u8v(0); // a frame message
    w.u32v(source);
    w.u32v(frame);
    w.u8v(0); // no checksum: its tick, and each domain's
    w.u32v(0);
    for (size_t i = 0; i < SimState::ChecksumParts::kCount; ++i) w.u64v(0);
    w.u32v(static_cast<osc::u32>(commands.size()));
    for (const auto& c : commands) osc::sim::write_command(w, c);
    return msg;
}

} // namespace

TEST_CASE("A peer speaks only for itself: a message counts only from the peer it names",
          "[lockstep]") {
    LuaGuard g;
    SimState a(g.L, nullptr);
    a.set_victory_condition("sandbox");
    for (const char* army : {"ARMY_1", "ARMY_2", "ARMY_3"}) a.add_army(army, army);
    const EntityId id = spawn_mover(a, 6.0f);
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport one(hub, hub.add_endpoint()); // write messages by hand
    LoopbackTransport two(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1, 2});
    sa.set_speed_option(0, true);
    auto* unit = static_cast<Unit*>(a.entity_registry().find(id));

    // Player 1 sends player 2's frame, with an order in player 2's name
    sa.send_frame();
    one.broadcast(frame_message(1, 1));
    osc::sim::ScheduledCommand order;
    order.exec_beat = 1;
    order.source = 2;
    order.command = move_to(100.0f, 0.0f);
    order.unit_ids = {id};
    one.broadcast(frame_message(2, 1, {order}));
    // and asks for a speed in its name
    std::vector<osc::u8> speed;
    osc::sim::ByteWriter w(speed);
    w.u8v(4);
    for (const osc::u32 field : {2u, 1u, 9u}) w.u32v(field); // from, clock, speed
    one.broadcast(speed);
    sa.receive_and_advance();
    CHECK(a.tick_count() == 0); // player 2 is still waited for
    CHECK(sa.speed() == 0);
    two.broadcast(frame_message(2, 1));
    sa.receive_and_advance();
    CHECK(a.tick_count() == 1);
    CHECK(unit->command_queue().empty());

    // Player 1 says that player 2 ejected this one; then player 2 says so
    std::vector<osc::u8> report;
    osc::sim::ByteWriter r(report);
    r.u8v(1);
    for (const osc::u32 field : {2u, 0u, 1u, 0u}) r.u32v(field); // from, about, frame, relayed
    one.broadcast(report);
    sa.receive_and_advance();
    CHECK_FALSE(sa.ejected());
    CHECK(sa.ejectors(0).empty());
    two.broadcast(report);
    sa.receive_and_advance();
    CHECK(sa.ejected());
}

TEST_CASE("A peer's frames count once each, in order, and carry only that beat's commands",
          "[lockstep]") {
    LuaGuard g;
    SimState a(g.L, nullptr);
    const EntityId id = spawn_mover(a, 6.0f);
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport peer(hub, hub.add_endpoint()); // writes frames by hand
    LockstepSession sa(a, ta, 0, {0, 1});
    auto* unit = static_cast<Unit*>(a.entity_registry().find(id));
    const auto order_at = [&](osc::u32 beat) {
        osc::sim::ScheduledCommand c;
        c.exec_beat = beat;
        c.source = 1;
        c.command = move_to(100.0f, 0.0f);
        c.unit_ids = {id};
        return c;
    };
    for (int i = 0; i < 5; ++i) sa.send_frame();

    peer.broadcast(frame_message(1, 3)); // before its first two
    sa.receive_and_advance();
    CHECK(a.tick_count() == 0);
    peer.broadcast(frame_message(1, 1, {order_at(4)})); // an order for a later beat
    sa.receive_and_advance();
    CHECK(a.tick_count() == 0);
    peer.broadcast(frame_message(1, 1));
    peer.broadcast(frame_message(1, 2));
    sa.receive_and_advance();
    CHECK(a.tick_count() == 2);
    peer.broadcast(frame_message(1, 2, {order_at(2)})); // again, with an order more
    peer.broadcast(frame_message(1, 3, {order_at(1)})); // an order for a beat gone by
    sa.receive_and_advance();
    CHECK(a.tick_count() == 2);
    CHECK(a.command_scheduler().pending().empty());
    peer.broadcast(frame_message(1, 3, {order_at(3)}));
    sa.receive_and_advance();
    CHECK(a.tick_count() == 3);
    CHECK(unit->command_queue().size() == 1);
}

TEST_CASE("A game whose speed is fixed stays at it, whatever a peer asks (M218i)",
          "[lockstep][speed]") {
    LuaGuard g;
    SimState a(g.L, nullptr);
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport peer(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1});
    sa.set_speed_option(4, false);
    std::vector<osc::u8> speed;
    osc::sim::ByteWriter w(speed);
    w.u8v(4);
    for (const osc::u32 field : {1u, 1u, 50u}) w.u32v(field); // from, clock, speed
    peer.broadcast(speed);
    sa.receive_and_advance();
    CHECK(sa.speed() == 4);
    CHECK(sa.take_speed_changes().empty());
}

TEST_CASE("Only the game's sources are heard: not the engine's, nor one not playing",
          "[lockstep]") {
    LuaGuard g;
    SimState a(g.L, nullptr);
    a.set_victory_condition("sandbox");
    for (const char* army : {"ARMY_1", "ARMY_2"}) a.add_army(army, army);
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport raw(hub, hub.add_endpoint()); // writes messages by hand
    LockstepSession sa(a, ta, 0, {0, 1});

    // A frame from `from`, its commands in the same name: a move, or the
    // engine's callback that defeats army 1
    auto send = [&](osc::u32 from, osc::u32 frame, bool defeat) {
        std::vector<osc::u8> msg;
        osc::sim::ByteWriter w(msg);
        w.u8v(0); // a frame message
        w.u32v(from);
        w.u32v(frame);
        w.u8v(0); // no checksum: its tick, and each domain's
        w.u32v(0);
        for (size_t i = 0; i < SimState::ChecksumParts::kCount; ++i) w.u64v(0);
        w.u32v(defeat ? 1 : 0);
        if (defeat) {
            osc::sim::ScheduledCommand c;
            c.exec_beat = frame;
            c.source = from;
            c.callback = osc::sim::SimCallbackEntry{};
            c.callback->func_name = osc::sim::kDefeatArmyCallback;
            c.callback->args["Army"] = 1.0;
            osc::sim::write_command(w, c);
        }
        raw.broadcast(msg);
    };
    auto report = [&](osc::u32 reporter, osc::u32 about) {
        std::vector<osc::u8> msg;
        osc::sim::ByteWriter w(msg);
        w.u8v(1); // a drop report
        w.u32v(reporter);
        w.u32v(about);
        w.u32v(1); // its last frame
        w.u32v(0); // no frames relayed
        raw.broadcast(msg);
    };

    // Peer 1 claims the engine's source, and a source no one plays
    sa.send_frame();
    send(osc::sim::kEngineSource, 1, true);
    send(7, 1, false);
    report(osc::sim::kEngineSource, 1);
    report(7, 1);
    report(1, 7);
    send(1, 1, false); // and its own frame, honestly
    sa.receive_and_advance();
    CHECK(a.tick_count() == 1);
    CHECK_FALSE(a.army_at(1)->is_defeated());
    CHECK_FALSE(sa.has_dropped(1));
    CHECK_FALSE(sa.has_dropped(7));
    // Nor is the game held for the source that never plays
    sa.send_frame();
    send(1, 2, false);
    sa.receive_and_advance();
    CHECK(a.tick_count() == 2);
    CHECK_FALSE(a.army_at(1)->is_defeated());
}

TEST_CASE("Survivors agree on a dropped peer's last frame", "[lockstep][drop]") {
    // Three peers. C's last frame -- carrying an order -- reaches A but not B
    // before C dies, and A's player ejects it, then B's. Deciding the drop
    // alone, A would play C's order and B would not: a desync. By agreement,
    // B gets the frame relayed, and both defeat C's army on the same tick.
    LuaGuard ga, gb, gc;
    SimState a(ga.L, nullptr), b(gb.L, nullptr), c(gc.L, nullptr);
    std::vector<EntityId> movers;
    for (SimState* s : {&a, &b, &c}) {
        s->set_victory_condition("sandbox");
        for (const char* army : {"ARMY_1", "ARMY_2", "ARMY_3"}) s->add_army(army, army);
        movers.clear();
        for (int army = 0; army < 3; ++army) {
            auto u = std::make_unique<Unit>();
            u->set_army(army);
            u->set_max_speed(6.0f);
            u->set_position({static_cast<osc::f32>(army) * 50.0f, 0.0f, 0.0f});
            movers.push_back(s->entity_registry().register_entity(std::move(u)));
        }
    }
    b.set_recording(true);
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint()), tb(hub, hub.add_endpoint()),
        tc(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1, 2});
    LockstepSession sb(b, tb, 1, {0, 1, 2});
    LockstepSession sc(c, tc, 2, {0, 1, 2});

    for (int round = 0; round < 5; ++round) {
        sa.send_frame();
        sb.send_frame();
        sc.send_frame();
        sa.receive_and_advance();
        sb.receive_and_advance();
        sc.receive_and_advance();
    }
    // C orders its unit, and dies mid-broadcast: the frame reaches A only.
    sc.submit_local({movers[2]}, move_to(300.0f, 0.0f), true);
    hub.set_link(2, 1, false);
    sa.send_frame();
    sb.send_frame();
    sc.send_frame();
    for (int round = 0; round < 30; ++round) {
        if (round == 5) {
            REQUIRE(sa.eject(2));
        }
        if (round == 10) {
            REQUIRE(sb.eject(2));
        }
        sa.receive_and_advance();
        sb.receive_and_advance();
        sa.send_frame();
        sb.send_frame();
    }
    sa.receive_and_advance();
    sb.receive_and_advance();

    REQUIRE(sa.has_dropped(2));
    REQUIRE(sb.has_dropped(2));
    CHECK(a.tick_count() > 10); // both play on past the drop
    CHECK(a.tick_count() == b.tick_count());
    CHECK(a.compute_sync_checksum() == b.compute_sync_checksum());
    CHECK_FALSE(sa.desynced());
    CHECK_FALSE(sb.desynced());
    CHECK(a.army_at(2)->is_defeated());
    CHECK(b.army_at(2)->is_defeated());
    // B played C's last order, relayed by A.
    bool relayed = false;
    for (const auto& cmd : b.recorded_replay().commands)
        relayed |= cmd.source == 2 && cmd.command.type == CommandType::Move;
    CHECK(relayed);
}

TEST_CASE("A dropped player's own army is defeated, not the one numbered as its source",
          "[lockstep][drop]") {
    // A lobby's game: player A (source 0) plays army 0, an AI army 1, player
    // B (source 1) army 2, and C (source 2) watches. B goes silent, then C,
    // and the players still in eject each.
    LuaGuard ga, gb, gc;
    SimState a(ga.L, nullptr), b(gb.L, nullptr), c(gc.L, nullptr);
    for (SimState* s : {&a, &b, &c}) {
        s->set_victory_condition("sandbox");
        for (const char* army : {"ARMY_1", "ARMY_2", "ARMY_3"}) s->add_army(army, army);
        s->set_source_army(0, 0);
        s->set_source_army(1, 2);
        s->set_source_army(2, -1);
    }
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint()), tb(hub, hub.add_endpoint()),
        tc(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1, 2});
    LockstepSession sb(b, tb, 1, {0, 1, 2});
    LockstepSession sc(c, tc, 2, {0, 1, 2});
    for (int round = 0; round < 5; ++round) {
        for (LockstepSession* s : {&sa, &sb, &sc}) s->send_frame();
        for (LockstepSession* s : {&sa, &sb, &sc}) s->receive_and_advance();
    }
    // B goes silent: A and C drop it, and its army 2 goes, not army 1
    REQUIRE(sa.eject(1));
    REQUIRE(sc.eject(1));
    for (int round = 0; round < 30; ++round) {
        sa.send_frame();
        sc.send_frame();
        sa.receive_and_advance();
        sc.receive_and_advance();
    }
    REQUIRE(sa.has_dropped(1));
    REQUIRE(sc.has_dropped(1));
    CHECK(a.army_at(2)->is_defeated());
    CHECK_FALSE(a.army_at(1)->is_defeated());
    CHECK(c.army_at(2)->is_defeated());
    // The watcher goes silent too: A drops it, and no army goes with it
    REQUIRE(sa.eject(2));
    for (int round = 0; round < 30; ++round) {
        sa.send_frame();
        sa.receive_and_advance();
    }
    REQUIRE(sa.has_dropped(2));
    CHECK_FALSE(a.army_at(0)->is_defeated());
    CHECK_FALSE(a.army_at(1)->is_defeated());
    CHECK(a.tick_count() > 30); // A plays on alone
}

TEST_CASE("A survivor waits for a silent peer another ejected, until it ejects it too",
          "[lockstep][drop]") {
    LuaGuard ga, gb, gc;
    SimState a(ga.L, nullptr), b(gb.L, nullptr), c(gc.L, nullptr);
    for (SimState* s : {&a, &b, &c}) {
        s->set_victory_condition("sandbox");
        for (const char* army : {"ARMY_1", "ARMY_2", "ARMY_3"}) {
            s->add_army(army, army);
        }
    }
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint()), tb(hub, hub.add_endpoint()),
        tc(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1, 2});
    LockstepSession sb(b, tb, 1, {0, 1, 2});
    LockstepSession sc(c, tc, 2, {0, 1, 2});
    for (int i = 0; i < 5; ++i) {
        for (LockstepSession* s : {&sa, &sb, &sc}) {
            s->send_frame();
        }
        for (LockstepSession* s : {&sa, &sb, &sc}) {
            s->receive_and_advance();
        }
    }
    const auto round = [&] {
        sa.send_frame();
        sb.send_frame();
        sa.receive_and_advance();
        sb.receive_and_advance();
    };

    // C goes silent, and A's player ejects it: B only hears of it
    REQUIRE(sa.eject(2));
    for (int i = 0; i < 100; ++i) {
        round();
    }
    CHECK(sb.ejectors(2) == std::vector<osc::u32>{0});
    CHECK(sa.ejectors(2) == std::vector<osc::u32>{0});
    CHECK_FALSE(sa.has_dropped(2));
    CHECK_FALSE(sb.has_dropped(2));
    const osc::u32 held = b.tick_count();
    CHECK(a.tick_count() == held);

    REQUIRE(sb.eject(2));
    CHECK_FALSE(sb.eject(2));
    for (int i = 0; i < 10; ++i) {
        round();
    }
    REQUIRE(sa.has_dropped(2));
    REQUIRE(sb.has_dropped(2));
    CHECK(sa.ejectors(2) == std::vector<osc::u32>{0, 1});
    CHECK(sb.ejectors(2) == std::vector<osc::u32>{0, 1});
    CHECK(a.tick_count() > held);
    CHECK(a.tick_count() == b.tick_count());
    CHECK(a.compute_sync_checksum() == b.compute_sync_checksum());
    CHECK(a.army_at(2)->is_defeated());
    CHECK(b.army_at(2)->is_defeated());
}

TEST_CASE("A player ejects another still playing; the survivors agree (M218e)",
          "[lockstep][drop]") {
    LuaGuard ga, gb, gc;
    SimState a(ga.L, nullptr), b(gb.L, nullptr), c(gc.L, nullptr);
    for (SimState* s : {&a, &b, &c}) {
        s->set_victory_condition("sandbox");
        for (const char* army : {"ARMY_1", "ARMY_2", "ARMY_3"}) s->add_army(army, army);
    }
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint()), tb(hub, hub.add_endpoint()),
        tc(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1, 2});
    LockstepSession sb(b, tb, 1, {0, 1, 2});
    LockstepSession sc(c, tc, 2, {0, 1, 2});
    const auto round = [&] {
        for (LockstepSession* s : {&sa, &sb, &sc}) s->send_frame();
        for (LockstepSession* s : {&sa, &sb, &sc}) s->receive_and_advance();
    };
    for (int i = 0; i < 5; ++i) round();

    // A ejects C, who still plays: A's vote first
    CHECK_FALSE(sa.eject(0)); // not itself
    CHECK_FALSE(sa.eject(7)); // no such player
    REQUIRE(sa.eject(2));
    CHECK_FALSE(sa.eject(2)); // once
    CHECK(sa.ejectors(2) == std::vector<osc::u32>{0});
    CHECK_FALSE(sa.has_dropped(2));
    // B waits for C until its own player ejects it
    for (int i = 0; i < 10; ++i) {
        round();
    }
    CHECK(sb.ejectors(2) == std::vector<osc::u32>{0});
    CHECK_FALSE(sb.has_dropped(2));
    REQUIRE(sb.eject(2));
    for (int i = 0; i < 10; ++i) {
        round();
    }
    REQUIRE(sa.has_dropped(2));
    REQUIRE(sb.has_dropped(2));
    CHECK(sa.ejectors(2) == std::vector<osc::u32>{0, 1});
    CHECK(sb.ejectors(2) == std::vector<osc::u32>{0, 1});
    CHECK(sc.ejected()); // C knows it is out
    CHECK_FALSE(sa.ejected());
    CHECK(a.tick_count() == b.tick_count());
    CHECK(a.compute_sync_checksum() == b.compute_sync_checksum());
    CHECK(a.army_at(2)->is_defeated());
    CHECK(b.army_at(2)->is_defeated());
    CHECK_FALSE(a.army_at(1)->is_defeated());
    // A and B play on without C; C's game is over: it ticks no further,
    // and cut off, never drops them to play on alone
    const osc::u32 at = a.tick_count();
    const osc::u32 c_at = c.tick_count();
    for (int i = 0; i < 5; ++i) round();
    CHECK(a.tick_count() > at);
    CHECK(a.tick_count() == b.tick_count());
    CHECK_FALSE(sc.eject(0));
    CHECK_FALSE(sc.eject(1));
    for (int i = 0; i < 40; ++i) {
        sc.send_frame();
        sc.receive_and_advance();
    }
    CHECK(c.tick_count() == c_at);
    CHECK_FALSE(sc.has_dropped(0));
    CHECK_FALSE(sc.has_dropped(1));
}

TEST_CASE("A player alone with the one it ejects drops it at once (M218e)", "[lockstep][drop]") {
    LuaGuard ga, gb;
    SimState a(ga.L, nullptr), b(gb.L, nullptr);
    for (SimState* s : {&a, &b}) {
        s->set_victory_condition("sandbox");
        for (const char* army : {"ARMY_1", "ARMY_2"}) s->add_army(army, army);
    }
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint()), tb(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1});
    LockstepSession sb(b, tb, 1, {0, 1});
    for (int i = 0; i < 3; ++i) {
        sa.send_frame();
        sb.send_frame();
        sa.receive_and_advance();
        sb.receive_and_advance();
    }
    REQUIRE(sa.eject(1));
    CHECK(sa.has_dropped(1)); // no other survivor to wait for
    CHECK(sa.ejectors(1) == std::vector<osc::u32>{0});
    sb.receive_and_advance();
    CHECK(sb.ejected());
}

namespace {

/// Two sims with a mover each, over a hub: the pause tests' game.
struct PausePair {
    LuaGuard ga, gb;
    SimState a{ga.L, nullptr}, b{gb.L, nullptr};
    LoopbackHub hub;
    LoopbackTransport ta{hub, hub.add_endpoint()}, tb{hub, hub.add_endpoint()};
    LockstepSession sa{a, ta, 0, {0, 1}};
    LockstepSession sb{b, tb, 1, {0, 1}};
    EntityId mover{};
    PausePair() {
        for (SimState* s : {&a, &b}) {
            s->set_victory_condition("sandbox");
            for (const char* army : {"ARMY_1", "ARMY_2"}) s->add_army(army, army);
            mover = spawn_mover(*s, 5.0f);
        }
    }
    void round() {
        sa.send_frame();
        sb.send_frame();
        sa.receive_and_advance();
        sb.receive_and_advance();
    }
};

} // namespace

TEST_CASE("A pause holds every peer on one tick; a resume releases them together (M218f)",
          "[lockstep][pause]") {
    PausePair g;
    for (int i = 0; i < 5; ++i) g.round();
    g.sa.request_pause();
    for (int i = 0; i < 3; ++i) g.round();
    REQUIRE(g.a.paused());
    REQUIRE(g.b.paused());
    CHECK(g.a.paused_by() == 0);
    CHECK(g.b.paused_by() == 0);
    const osc::u32 held = g.a.tick_count();
    CHECK(g.b.tick_count() == held);
    // Held there, however long, its frames beating without ticks, and no one is dropped
    for (int i = 0; i < 40; ++i) g.round();
    CHECK(g.a.tick_count() == held);
    CHECK(g.b.tick_count() == held);
    CHECK(g.a.beat_count() == g.b.beat_count());
    CHECK(g.a.beat_count() > held + 40);
    CHECK_FALSE(g.sa.has_dropped(1));
    CHECK_FALSE(g.sb.has_dropped(0));
    // Asking again while paused does nothing
    g.sa.request_pause();
    // The other player resumes (any may): both go on from there together,
    // a tick a round -- no burst of the rounds spent paused
    REQUIRE(g.sb.request_resume());
    g.round();
    CHECK_FALSE(g.a.paused());
    CHECK_FALSE(g.b.paused());
    g.sb.request_resume();
    for (int i = 0; i < 5; ++i) g.round();
    CHECK_FALSE(g.a.paused());
    CHECK(g.a.tick_count() <= held + 7);
    CHECK(g.a.tick_count() > held);
    CHECK(g.a.tick_count() == g.b.tick_count());
    CHECK(g.a.compute_sync_checksum() == g.b.compute_sync_checksum());
    CHECK(g.a.pause_serial() == 1); // the second ask found it paused
}

TEST_CASE("A pause stops the tick of its own beat, though later frames are in (M218f)",
          "[lockstep][pause]") {
    PausePair g;
    for (int i = 0; i < 3; ++i) g.round();
    const osc::u32 pause_tick = g.sa.current_frame(); // the frame it goes in
    g.sa.request_pause();
    // Both send frames well past it before either runs a tick
    for (int i = 0; i < 4; ++i) {
        g.sa.send_frame();
        g.sb.send_frame();
    }
    tick_until(
        [&g] {
            g.sa.receive_and_advance();
            g.sb.receive_and_advance();
        },
        "both run every frame sent", 4,
        [&] { return g.a.beat_count() == pause_tick + 3 && g.b.beat_count() == pause_tick + 3; });
    REQUIRE(g.a.paused());
    REQUIRE(g.b.paused());
    CHECK(g.a.tick_count() == pause_tick - 1);
    CHECK(g.b.tick_count() == pause_tick - 1);
}

TEST_CASE("A source's pause timeouts run out; others may still pause (M218f)",
          "[lockstep][pause]") {
    PausePair g;
    for (SimState* s : {&g.a, &g.b}) s->set_pause_timeouts(0, 1);
    for (int i = 0; i < 3; ++i) g.round();
    g.sa.request_pause();
    for (int i = 0; i < 3; ++i) g.round();
    REQUIRE(g.a.paused());
    CHECK(g.a.pause_timeouts(0) == 0);
    CHECK(g.b.pause_timeouts(0) == 0); // spent on every peer
    g.sa.request_resume();
    for (int i = 0; i < 3; ++i) g.round();
    // A has none left: refused, and the game plays on
    const osc::u32 at = g.a.tick_count();
    g.sa.request_pause();
    for (int i = 0; i < 5; ++i) g.round();
    CHECK_FALSE(g.a.paused());
    CHECK(g.a.tick_count() > at);
    // B's are unlimited
    g.sb.request_pause();
    for (int i = 0; i < 3; ++i) g.round();
    CHECK(g.a.paused());
    CHECK(g.a.paused_by() == 1);
    CHECK(g.b.pause_timeouts(1) == -1);
}

TEST_CASE("A peer behind the others meets a pause and its resume in their beats (M218f)",
          "[lockstep][pause]") {
    PausePair g;
    for (int i = 0; i < 3; ++i) g.round();
    // B falls behind: it sends its frames but reads nothing, while A pauses
    // and resumes
    g.sa.request_pause();
    const auto a_alone = [&g] {
        g.sa.send_frame();
        g.sb.send_frame();
        g.sa.receive_and_advance();
    };
    for (int i = 0; i < 4; ++i) {
        a_alone();
    }
    REQUIRE(g.a.paused());
    REQUIRE(g.sa.request_resume());
    for (int i = 0; i < 3; ++i) {
        a_alone();
    }
    REQUIRE_FALSE(g.a.paused());
    CHECK(g.b.beat_count() < g.a.beat_count());
    // B reads it all at once: the pause, its paused beats and the resume
    tick_until([&g] { g.sb.receive_and_advance(); }, "B runs all it has read", 10,
               [&g] { return g.b.beat_count() == g.a.beat_count(); });
    CHECK_FALSE(g.b.paused());
    CHECK(g.b.pause_serial() == 1);
    CHECK(g.b.beat_count() == g.a.beat_count());
    CHECK(g.b.tick_count() == g.a.tick_count());
    for (int i = 0; i < 5; ++i) g.round();
    CHECK(g.a.tick_count() == g.b.tick_count());
    CHECK(g.a.compute_sync_checksum() == g.b.compute_sync_checksum());
}

TEST_CASE("An order given while paused runs in a paused beat on every peer (M218f)",
          "[lockstep][pause]") {
    PausePair g;
    for (int i = 0; i < 3; ++i) {
        g.round();
    }
    g.sa.request_pause();
    for (int i = 0; i < 3; ++i) {
        g.round();
    }
    REQUIRE(g.a.paused());
    REQUIRE(g.b.paused());
    const osc::u32 held = g.a.tick_count();
    const EntityId mover = g.mover;
    REQUIRE(g.a.entity_registry().find(mover));
    g.sa.submit_local({mover}, move_to(90.0f, 90.0f), true);
    for (int i = 0; i < 3; ++i) {
        g.round();
    }
    for (SimState* s : {&g.a, &g.b}) {
        CHECK(s->paused());
        CHECK(s->tick_count() == held);
        const auto* u = static_cast<const Unit*>(s->entity_registry().find(mover));
        REQUIRE(u);
        REQUIRE(u->command_queue().size() == 1);
        CHECK(u->command_queue().front().target_pos.x == 90.0f);
    }
    CHECK(g.a.compute_sync_checksum() == g.b.compute_sync_checksum());
}

TEST_CASE("A replay recorded before resumes were commands doesn't hold its pauses (M218f)",
          "[lockstep][pause]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    sim.set_pause_timeouts(0, 3);
    osc::sim::Replay old;
    old.version = 16;
    osc::sim::ScheduledCommand pause;
    pause.exec_beat = 2;
    pause.callback = osc::sim::SimCallbackEntry{};
    pause.callback->func_name = osc::sim::kRequestPauseCallback;
    old.commands.push_back(pause);
    sim.queue_replay(old);
    for (int i = 0; i < 3; ++i) {
        sim.tick();
    }
    CHECK_FALSE(sim.paused());
    CHECK(sim.tick_count() == 3);
    CHECK(sim.pause_serial() == 1);
    CHECK(sim.pause_timeouts(0) == 2); // spent as in the game
}

TEST_CASE("A drop report fits one wire message, keeping the newest frames", "[lockstep][drop]") {
    // The dropped peer's last frames each name 300,000 units (2.4 MB): all
    // three would make a report over the wire limit, and a survivor that
    // sent it would be dropped as hostile. The report keeps the newest.
    LuaGuard ga, gc;
    SimState a(ga.L, nullptr), c(gc.L, nullptr);
    for (SimState* s : {&a, &c}) {
        s->set_victory_condition("sandbox");
        for (const char* army : {"ARMY_1", "ARMY_2"}) s->add_army(army, army);
    }
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint()), tc(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1});
    LockstepSession sc(c, tc, 1, {0, 1});

    std::vector<EntityId> crowd(300000);
    for (size_t i = 0; i < crowd.size(); ++i) {
        crowd[i] = EntityId::of(static_cast<osc::u32>(1000000 + i), 1);
    }
    for (int round = 0; round < 3; ++round) {
        sc.submit_local(crowd, move_to(10.0f * static_cast<osc::f32>(round), 0.0f), true);
        sa.send_frame();
        sc.send_frame();
        sa.receive_and_advance();
        sc.receive_and_advance();
    }
    hub.drain(1); // what C was sent so far
    REQUIRE(sa.eject(1));
    size_t largest = 0;
    for (const auto& msg : hub.drain(1)) {
        CHECK(msg.bytes.size() <= osc::sim::kMaxWireMessage);
        largest = std::max(largest, msg.bytes.size());
    }
    CHECK(largest > crowd.size() * sizeof(osc::u64)); // the newest frame went
}

TEST_CASE("A drop report's frame number can't make a survivor work forever", "[lockstep][drop]") {
    // B's report about C claims C's last frame is ~4 billion. A survivor takes
    // the frames a report carries, not its word for the frame numbers: it
    // agrees to no frame it hasn't been given.
    LuaGuard g;
    SimState a(g.L, nullptr);
    for (const char* army : {"ARMY_1", "ARMY_2", "ARMY_3"}) a.add_army(army, army);
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport raw_b(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1, 2});

    std::vector<osc::u8> msg;
    osc::sim::ByteWriter w(msg);
    w.u8v(1);           // a drop report
    w.u32v(1);          // from B
    w.u32v(2);          // about C
    w.u32v(0xFFFFFFF0); // its "last frame"
    w.u32v(0);          // no frames relayed
    raw_b.broadcast(msg);
    sa.send_frame();
    sa.receive_and_advance();
    REQUIRE(sa.eject(2)); // returns: that is the test
    CHECK_FALSE(sa.has_dropped(2));
    // B's word stands between them: without B, C's drop is A's to decide
    REQUIRE(sa.eject(1));
    CHECK(sa.has_dropped(1));
    CHECK(sa.has_dropped(2));
}

TEST_CASE("A peer this one has ejected has no say in its game", "[lockstep][drop]") {
    // A and B eject each other, their link lost. C, who hears both, decides:
    // B's report that A is gone doesn't end A's game.
    LuaGuard ga, gb, gc;
    SimState a(ga.L, nullptr), b(gb.L, nullptr), c(gc.L, nullptr);
    for (SimState* s : {&a, &b, &c}) {
        s->set_victory_condition("sandbox");
        for (const char* army : {"ARMY_1", "ARMY_2", "ARMY_3"}) s->add_army(army, army);
    }
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint()), tb(hub, hub.add_endpoint()),
        tc(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1, 2});
    LockstepSession sb(b, tb, 1, {0, 1, 2});
    LockstepSession sc(c, tc, 2, {0, 1, 2});
    const auto rounds = [&](int n) {
        for (int i = 0; i < n; ++i) {
            for (LockstepSession* s : {&sa, &sb, &sc}) s->send_frame();
            for (LockstepSession* s : {&sa, &sb, &sc}) s->receive_and_advance();
        }
    };
    rounds(5);
    REQUIRE(sa.eject(1));
    REQUIRE(sb.eject(0));
    rounds(5);
    CHECK_FALSE(sa.ejected());
    CHECK_FALSE(sb.ejected());
    REQUIRE(sc.eject(1));
    rounds(10);
    CHECK(sa.has_dropped(1));
    CHECK(sc.has_dropped(1));
    CHECK(sb.ejected());
    CHECK_FALSE(sa.ejected());
    CHECK(a.tick_count() > 10);
    CHECK(a.tick_count() == c.tick_count());
    CHECK(a.compute_sync_checksum() == c.compute_sync_checksum());
}

namespace {

/// Peers each linked to each other, as sockets link them: what one sends
/// reaches another in order, each message in its own time. A peer dies in the
/// middle of a broadcast: some links carry it and some don't, and each loses
/// some of what was still on its way.
struct CrashingNet {
    struct Link {
        std::deque<std::pair<osc::u32, std::vector<osc::u8>>> on_way; // due round, message
        osc::u32 last_due = 0;
    };
    explicit CrashingNet(size_t peers, osc::u32 seed)
        : rng(seed), links(peers, std::vector<Link>(peers)), fuse(peers, -1), dead(peers, false) {}

    osc::u32 roll(osc::u32 below) { return static_cast<osc::u32>(rng() % below); }

    void broadcast(size_t from, const std::vector<osc::u8>& msg) {
        if (dead[from]) return;
        const bool last = fuse[from] == 0;
        if (fuse[from] > 0) --fuse[from];
        for (size_t to = 0; to < links.size(); ++to) {
            if (to == from || (last && roll(2) == 0)) continue;
            Link& link = links[from][to];
            link.last_due = std::max(link.last_due, now + 1 + roll(4));
            link.on_way.emplace_back(link.last_due, msg);
        }
        if (!last) return;
        dead[from] = true;
        for (Link& link : links[from])
            for (osc::u32 lost = roll(4); lost > 0 && !link.on_way.empty(); --lost)
                link.on_way.pop_back();
    }

    std::mt19937 rng;
    std::vector<std::vector<Link>> links; // from, to
    std::vector<int> fuse;                // broadcasts before the one it dies in; -1: lives
    std::vector<bool> dead;
    osc::u32 now = 0;
};

class CrashingTransport : public osc::sim::INetTransport {
public:
    CrashingTransport(CrashingNet& net, size_t id) : net_(net), id_(id) {}
    void broadcast(const std::vector<osc::u8>& msg) override { net_.broadcast(id_, msg); }
    std::vector<osc::sim::NetMessage> receive() override {
        std::vector<osc::sim::NetMessage> out;
        for (size_t from = 0; from < net_.links.size(); ++from) {
            auto& on_way = net_.links[from][id_].on_way;
            while (!on_way.empty() && on_way.front().first <= net_.now) {
                out.push_back({static_cast<osc::u32>(from), std::move(on_way.front().second)});
                on_way.pop_front();
            }
        }
        return out;
    }

private:
    CrashingNet& net_;
    size_t id_;
};

} // namespace

TEST_CASE("Survivors agree when players drop together", "[lockstep][drop]") {
    // Five players; two or three die within moments of one another, each in
    // the middle of a broadcast: of its frame, or of its report of another's
    // drop, which then reaches some survivors only. Each survivor ejects a
    // dead peer once its link has closed. All must end each at the same beat,
    // having run the same orders, and play on.
    const osc::u32 seed = GENERATE(range(0u, 120u));
    CAPTURE(seed);
    constexpr size_t kPeers = 5;
    CrashingNet net(kPeers, seed);
    struct Peer {
        LuaGuard lua;
        SimState sim{lua.L, nullptr};
        std::unique_ptr<CrashingTransport> link;
        std::unique_ptr<LockstepSession> session;
        std::vector<EntityId> movers;
        std::vector<osc::u32> closes; // the round each dead peer's link closes here
    };
    std::vector<std::unique_ptr<Peer>> peers;
    for (size_t i = 0; i < kPeers; ++i) {
        auto& p = *peers.emplace_back(std::make_unique<Peer>());
        p.sim.set_victory_condition("sandbox");
        p.sim.set_recording(true);
        for (size_t army = 0; army < kPeers; ++army) {
            const std::string name = "ARMY_" + std::to_string(army + 1);
            p.sim.add_army(name, name);
        }
        for (size_t army = 0; army < kPeers; ++army) {
            auto u = std::make_unique<Unit>();
            u->set_army(static_cast<osc::i32>(army));
            u->set_max_speed(6.0f);
            u->set_position({static_cast<osc::f32>(army) * 50.0f, 0.0f, 0.0f});
            p.movers.push_back(p.sim.entity_registry().register_entity(std::move(u)));
        }
        p.link = std::make_unique<CrashingTransport>(net, i);
        p.session = std::make_unique<LockstepSession>(p.sim, *p.link, static_cast<osc::u32>(i),
                                                      std::vector<osc::u32>{0, 1, 2, 3, 4});
        p.closes.assign(kPeers, 0);
    }
    std::vector<size_t> doomed{0, 1, 2, 3, 4};
    for (size_t i = doomed.size(); i > 1; --i)
        std::swap(doomed[i - 1], doomed[net.roll(static_cast<osc::u32>(i))]);
    doomed.resize(2 + net.roll(2));
    const osc::u32 first_death = 10 + net.roll(10);

    for (net.now = 1; net.now <= 140; ++net.now) {
        if (net.now == first_death) net.fuse[doomed[0]] = 0;
        // The next go at about the same time, or as they report a drop
        for (size_t d = 1; d < doomed.size(); ++d)
            if (net.now == first_death + 6 + net.roll(6) && net.fuse[doomed[d]] < 0)
                net.fuse[doomed[d]] = static_cast<int>(net.roll(3));
        for (size_t i = 0; i < kPeers; ++i) {
            if (net.dead[i]) continue;
            Peer& p = *peers[i];
            if (net.roll(3) == 0)
                p.session->submit_local({p.movers[i]},
                                        move_to(static_cast<osc::f32>(net.roll(400)),
                                                static_cast<osc::f32>(net.roll(400))),
                                        true);
            p.session->send_frame();
            p.session->receive_and_advance();
            for (size_t gone = 0; gone < kPeers && !net.dead[i]; ++gone) {
                if (!net.dead[gone] || !net.links[gone][i].on_way.empty()) continue;
                if (p.closes[gone] == 0) p.closes[gone] = net.now + net.roll(5);
                if (net.now < p.closes[gone]) continue;
                const bool reports = p.session->eject(static_cast<osc::u32>(gone));
                // One doomed may die in this very report
                if (reports && net.fuse[i] < 0 && net.roll(2) == 0 &&
                    std::find(doomed.begin(), doomed.end(), i) != doomed.end())
                    net.fuse[i] = 0;
            }
        }
    }

    std::vector<Peer*> alive;
    for (size_t i = 0; i < kPeers; ++i)
        if (!net.dead[i]) alive.push_back(peers[i].get());
    REQUIRE(alive.size() >= 2);
    const auto history = [](const Peer& p, osc::u32 to) {
        std::vector<std::string> out;
        for (const auto& c : p.sim.recorded_replay().commands) {
            if (c.exec_beat > to) continue;
            std::string line = std::to_string(c.exec_beat) + " " + std::to_string(c.source) + " " +
                               std::to_string(c.command.target_pos.x);
            if (c.callback) {
                line += " " + c.callback->func_name;
                if (const auto s = c.callback->args.find("Source"); s != c.callback->args.end())
                    line += " " + std::to_string(std::get<osc::f64>(s->second));
            }
            out.push_back(std::move(line));
        }
        return out;
    };
    osc::u32 common = alive.front()->sim.beat_count();
    for (const Peer* p : alive) common = std::min(common, p->sim.beat_count());
    CHECK(common > first_death + 40); // they play on
    const Peer& one = *alive.front();
    for (const Peer* p : alive) {
        for (size_t i = 0; i < kPeers; ++i)
            CHECK(p->session->has_dropped(static_cast<osc::u32>(i)) == net.dead[i]);
        CHECK_FALSE(p->session->ejected());
        CHECK_FALSE(p->session->desynced());
        CHECK(history(*p, common) == history(one, common));
    }
}

// ── Pace (M218h) ──────────────────────────────────────────────────────────

namespace {

/// Peers on a line with latency: what one sends reaches the others `delay`
/// rounds later (a round: every peer's send_frame and receive_and_advance).
struct DelayedHub {
    osc::u32 now = 0;
    osc::u32 delay = 0;
    std::vector<std::vector<std::pair<osc::u32, osc::sim::NetMessage>>> inboxes; // due round
    int add_endpoint() {
        inboxes.emplace_back();
        return static_cast<int>(inboxes.size()) - 1;
    }
};

class DelayedTransport : public osc::sim::INetTransport {
public:
    DelayedTransport(DelayedHub& hub, int id) : hub_(hub), id_(id) {}
    void broadcast(const std::vector<osc::u8>& msg) override {
        for (size_t i = 0; i < hub_.inboxes.size(); ++i)
            if (static_cast<int>(i) != id_)
                hub_.inboxes[i].emplace_back(hub_.now + hub_.delay,
                                             osc::sim::NetMessage{static_cast<osc::u32>(id_), msg});
    }
    std::vector<osc::sim::NetMessage> receive() override {
        auto& inbox = hub_.inboxes[static_cast<size_t>(id_)];
        std::vector<osc::sim::NetMessage> out;
        auto due = std::stable_partition(inbox.begin(), inbox.end(),
                                         [&](const auto& m) { return m.first <= hub_.now; });
        for (auto it = inbox.begin(); it != due; ++it) out.push_back(std::move(it->second));
        inbox.erase(inbox.begin(), due);
        return out;
    }

private:
    DelayedHub& hub_;
    int id_;
};

/// Frames a peer has sent and not yet run.
osc::u32 lead(const LockstepSession& s, const SimState& sim) {
    return s.current_frame() - 1 - sim.tick_count();
}

} // namespace

TEST_CASE("A peer runs at most two seconds of frames ahead of its sim (M218h)",
          "[lockstep][pace]") {
    LoopbackHub hub;
    LuaGuard ga, gb;
    SimState a(ga.L, nullptr), b(gb.L, nullptr);
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport tb(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1});
    LockstepSession sb(b, tb, 1, {0, 1});
    for (int r = 0; r < 3; ++r) {
        sa.send_frame();
        sb.send_frame();
        sa.receive_and_advance();
        sb.receive_and_advance();
    }
    hub.drain(1);

    // B goes silent: A runs ahead to the cap, then sends nothing
    for (osc::u32 r = 0; r < LockstepSession::kMaxLead + 5; ++r) {
        sa.send_frame();
        sa.receive_and_advance();
        CHECK(lead(sa, a) <= LockstepSession::kMaxLead);
    }
    CHECK(lead(sa, a) == LockstepSession::kMaxLead);
    const auto sent = hub.drain(1);
    CHECK(sent.size() == LockstepSession::kMaxLead);
    for (const auto& msg : sent) {
        CHECK(msg.bytes[0] == 0);
    }
    CHECK_FALSE(sa.has_dropped(1));
}

TEST_CASE("Latency costs a local order's delay, not the game's pace (M218h)", "[lockstep][pace]") {
    for (const osc::u32 delay : {4u, 30u}) {
        DYNAMIC_SECTION("a delay of " << delay << " rounds") {
            DelayedHub hub;
            hub.delay = delay;
            LuaGuard ga, gb;
            SimState a(ga.L, nullptr), b(gb.L, nullptr);
            const EntityId ida = spawn_mover(a, 5.0f);
            spawn_mover(b, 5.0f);
            DelayedTransport ta(hub, hub.add_endpoint()), tb(hub, hub.add_endpoint());
            LockstepSession sa(a, ta, 0, {0, 1});
            LockstepSession sb(b, tb, 1, {0, 1});
            osc::u32 order_frame = 0, delay_seen = 0;
            for (osc::u32 r = 1; r <= 300; ++r) {
                hub.now = r;
                if (r == 150) {
                    order_frame = sa.current_frame();
                    delay_seen = order_frame - a.tick_count();
                    sa.submit_local({ida}, move_to(500.0f, 0.0f), true);
                }
                sa.send_frame();
                sb.send_frame();
                sa.receive_and_advance();
                sb.receive_and_advance();
                CHECK(lead(sa, a) <= LockstepSession::kMaxLead);
            }
            CHECK_FALSE(sa.has_dropped(1));
            CHECK_FALSE(sb.has_dropped(0));
            CHECK_FALSE(sa.desynced());
            CHECK_FALSE(sb.desynced());
            if (delay < LockstepSession::kMaxLead) {
                // Frames lead the sim by the latency: an order waits for it,
                // and the game still runs a tick a round
                CHECK(delay_seen == delay + 1);
                CHECK(a.tick_count() == 300 - delay);
            } else {
                // Past two seconds, the game slows rather than drops anyone
                CHECK(delay_seen <= LockstepSession::kMaxLead + 1);
                CHECK(a.tick_count() < 200);
                CHECK(a.tick_count() > 50);
            }
            // The order ran on both, on its frame's tick
            auto* ua = static_cast<Unit*>(a.entity_registry().find(ida));
            auto* ub = static_cast<Unit*>(b.entity_registry().find(ida));
            if (a.tick_count() > order_frame && b.tick_count() > order_frame) {
                CHECK(ua->position().x > 0.0f);
                CHECK(ub->position().x > 0.0f);
            }
        }
    }
}

TEST_CASE("The slowest peer sets the game's pace, and isn't dropped (M218h)", "[lockstep][pace]") {
    LoopbackHub hub;
    LuaGuard ga, gb;
    SimState a(ga.L, nullptr), b(gb.L, nullptr);
    const EntityId ida = spawn_mover(a, 5.0f);
    spawn_mover(b, 5.0f);
    LoopbackTransport ta(hub, hub.add_endpoint()), tb(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1});
    LockstepSession sb(b, tb, 1, {0, 1});

    // B manages a round for every three of A's (a slow machine). Pacing by
    // the clock alone, A would run ever further ahead and time B out.
    osc::u32 most = 0;
    for (int r = 0; r < 300; ++r) {
        if (r == 100) sa.submit_local({ida}, move_to(500.0f, 0.0f), true);
        sa.send_frame();
        if (r % 3 == 0) sb.send_frame();
        sa.receive_and_advance();
        if (r % 3 == 0) sb.receive_and_advance();
        most = std::max(most, lead(sa, a));
    }
    CHECK(most == LockstepSession::kMaxLead);
    CHECK_FALSE(sa.has_dropped(1));
    CHECK_FALSE(sb.has_dropped(0));
    CHECK(a.tick_count() > 90); // B's pace: about a tick a round of its
    CHECK(a.tick_count() < 110);
    tick_until(
        [&] {
            sb.send_frame();
            sa.receive_and_advance();
            sb.receive_and_advance();
        },
        "both run what both have sent, in step", 60,
        [&] { return a.tick_count() == b.tick_count(); });
    CHECK(a.compute_sync_checksum() == b.compute_sync_checksum());
    CHECK_FALSE(sa.desynced());
    CHECK_FALSE(sb.desynced());
}

TEST_CASE("A burst of frames runs a few beats a call, and comes to the same game",
          "[lockstep][pace]") {
    constexpr osc::u32 kBeats = 60;
    const auto orders = [](PausePair& g) {
        const osc::u32 frame = g.sa.current_frame();
        if (frame == 1) {
            g.sa.submit_local({g.mover}, move_to(300.0f, 0.0f), true);
        }
        if (frame == 9) {
            g.sb.submit_local({g.mover}, move_to(-50.0f, 80.0f), true);
        }
    };
    PausePair steady;
    std::vector<osc::u32> checksums{0};
    for (osc::u32 beat = 1; beat <= kBeats; ++beat) {
        orders(steady);
        steady.round();
        REQUIRE(steady.a.beat_count() == beat);
        checksums.push_back(steady.a.compute_sync_checksum());
    }

    PausePair g;
    for (osc::u32 i = 0; i < LockstepSession::kMaxLead; ++i) {
        orders(g);
        g.sa.send_frame();
        g.sb.send_frame();
    }
    const auto beats_ahead = [&g] { return g.sa.current_frame() - 1 - g.a.beat_count(); };
    REQUIRE(beats_ahead() == LockstepSession::kMaxLead);
    g.sa.receive_and_advance();
    g.sb.receive_and_advance();
    CHECK(g.a.beat_count() == LockstepSession::kMaxBeatsPerCall);
    CHECK(g.b.beat_count() == LockstepSession::kMaxBeatsPerCall);
    tick_until(
        [&] {
            const osc::u32 before = g.a.beat_count();
            g.round();
            CHECK(g.a.beat_count() <= before + LockstepSession::kMaxBeatsPerCall);
            CHECK(g.a.compute_sync_checksum() == checksums.at(g.a.beat_count()));
            CHECK(g.b.compute_sync_checksum() == checksums.at(g.b.beat_count()));
        },
        "the ready beats have run", LockstepSession::kMaxLead, [&] { return beats_ahead() == 0; });
    CHECK(g.a.beat_count() > LockstepSession::kMaxLead);
    CHECK(g.b.beat_count() == g.a.beat_count());
    CHECK_FALSE(g.sa.desynced());
    CHECK_FALSE(g.sb.desynced());
}

TEST_CASE("The slowest peer sets the pace of two at the cap (M218h)", "[lockstep][pace]") {
    // C, slower still, sends a frame every 29 of A's rounds: both A and B
    // wait on it at the cap, and each sends a frame only as C's lets the
    // sim move. B, slow too (a round in seven of A's), then sends one only
    // on a round of its own after C's.
    LuaGuard ga, gb, gc;
    SimState a(ga.L, nullptr), b(gb.L, nullptr), c(gc.L, nullptr);
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint()), tb(hub, hub.add_endpoint()),
        tc(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1, 2});
    LockstepSession sb(b, tb, 1, {0, 1, 2});
    LockstepSession sc(c, tc, 2, {0, 1, 2});
    for (int r = 0; r < 600; ++r) {
        sa.send_frame();
        if (r % 7 == 0) sb.send_frame();
        if (r % 29 == 0) sc.send_frame();
        sa.receive_and_advance();
        if (r % 7 == 0) sb.receive_and_advance();
        if (r % 29 == 0) sc.receive_and_advance();
    }
    for (osc::u32 s : {0u, 1u, 2u}) {
        CHECK_FALSE(sa.has_dropped(s));
        CHECK_FALSE(sb.has_dropped(s));
        CHECK_FALSE(sc.has_dropped(s));
    }
    CHECK(a.tick_count() > 15); // a tick for each of C's frames
    CHECK_FALSE(sa.desynced());
    CHECK_FALSE(sb.desynced());
}

// ── Game speed (M218i) ────────────────────────────────────────────────────

TEST_CASE("A fixed game speed can't be changed (M218i)", "[lockstep][speed]") {
    PausePair g;
    g.sa.set_speed_option(4, false); // the lobby's 'fast'
    g.sb.set_speed_option(4, false);
    CHECK_FALSE(g.sa.request_speed(7));
    g.round();
    CHECK(g.sa.speed() == 4);
    CHECK(g.sb.speed() == 4);
    CHECK(g.sa.take_speed_changes().empty());
    CHECK(g.sb.take_speed_changes().empty());
}

TEST_CASE("A speed change reaches every peer; the newest wins, a tie the lower source (M218i)",
          "[lockstep][speed]") {
    PausePair g;
    g.sa.set_speed_option(0, true);
    g.sb.set_speed_option(0, true);
    for (int i = 0; i < 3; ++i) g.round();

    // A asks: it has it at once, B once the message comes
    REQUIRE(g.sa.request_speed(5));
    CHECK(g.sa.speed() == 5);
    g.round();
    CHECK(g.sb.speed() == 5);
    for (auto* s : {&g.sa, &g.sb}) {
        const auto changes = s->take_speed_changes();
        REQUIRE(changes.size() == 1);
        CHECK(changes[0].source == 0);
        CHECK(changes[0].rate == 5);
    }

    // Both ask at once (the same clock): source 0's stands on both
    REQUIRE(g.sb.request_speed(7));
    REQUIRE(g.sa.request_speed(3));
    g.round();
    CHECK(g.sa.speed() == 3);
    CHECK(g.sb.speed() == 3);

    // A newer request wins, whoever asks; out of range is held to -10..+50
    REQUIRE(g.sb.request_speed(99));
    g.round();
    CHECK(g.sa.speed() == 50);
    CHECK(g.sb.speed() == 50);
    REQUIRE(g.sb.request_speed(-2));
    g.round();
    CHECK(g.sa.speed() == -2);
    CHECK(g.sb.speed() == -2);
    g.sa.take_speed_changes();

    // A request older than the one applied (delayed on its way) changes nothing
    std::vector<osc::u8> stale;
    osc::sim::ByteWriter w(stale);
    w.u8v(4);  // a speed request
    w.u32v(1); // from B
    w.u32v(1); // its clock: the first
    w.u32v(9);
    g.tb.broadcast(stale);
    g.round();
    CHECK(g.sa.speed() == -2);
    CHECK(g.sa.take_speed_changes().empty());
    CHECK_FALSE(g.sa.desynced());
}

TEST_CASE("A game runs no faster than its slowest player can", "[lockstep][speed]") {
    PausePair g;
    g.sa.set_speed_option(10, true);
    g.sb.set_speed_option(10, true);
    constexpr osc::u32 kTicks = LockstepSession::kTimedTicks;
    CHECK(g.sa.max_speed(1) == LockstepSession::kMaxSpeed); // until told
    CHECK(g.sa.pace() == 10);

    // B's ticks take 50 ms each: twice normal speed, +3, is the most it can
    g.sb.note_ticks(50.0 * (kTicks - 1), kTicks - 1);
    CHECK(g.sb.pace() == 10); // too few to tell
    g.sb.note_ticks(50.0, 1);
    g.round();
    for (auto* s : {&g.sa, &g.sb}) {
        CHECK(s->max_speed(1) == 3);
        CHECK(s->pace() == 3);
        CHECK(s->speed() == 10); // what the players agreed stands
    }
    // A little faster is not told; a good deal faster is, and any slower
    const auto b_takes = [&](double ms) {
        g.sb.note_ticks(ms * kTicks, kTicks);
        g.round();
        return g.sa.max_speed(1);
    };
    CHECK(b_takes(39.0) == 3);
    CHECK(b_takes(30.0) == 5);
    CHECK(b_takes(35.0) == 4);
    CHECK(b_takes(5000.0) == LockstepSession::kMinSpeed);
    CHECK(b_takes(0.0) == LockstepSession::kMaxSpeed);
    CHECK(g.sa.pace() == 10);

    // One who is gone holds no one back
    CHECK(b_takes(200.0) == -4);
    CHECK(g.sa.pace() == -4);
    REQUIRE(g.sa.eject(1));
    CHECK(g.sa.pace() == 10);

    // A peer tells of itself alone, and within bounds
    PausePair h;
    std::vector<osc::u8> forged;
    osc::sim::ByteWriter w(forged);
    w.u8v(5);  // a greatest speed
    w.u32v(0); // A's, from B
    w.u32v(static_cast<osc::u32>(-10));
    h.tb.broadcast(forged);
    h.round();
    CHECK(h.sa.max_speed(0) == LockstepSession::kMaxSpeed);
    std::vector<osc::u8> wild;
    osc::sim::ByteWriter v(wild);
    v.u8v(5);
    v.u32v(1);
    v.u32v(static_cast<osc::u32>(-1000));
    h.tb.broadcast(wild);
    h.round();
    CHECK(h.sa.max_speed(1) == LockstepSession::kMinSpeed);
}

TEST_CASE("No speed message's clock stops later requests", "[lockstep][speed][security]") {
    LuaGuard ga, gb;
    SimState a(ga.L, nullptr), b(gb.L, nullptr);
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint()), tb(hub, hub.add_endpoint()),
        tc(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1, 2});
    LockstepSession sb(b, tb, 1, {0, 1, 2});
    sa.set_speed_option(0, true);
    sb.set_speed_option(0, true);
    const auto round = [&] {
        sa.receive_and_advance();
        sb.receive_and_advance();
    };

    osc::u32 clock = 0;
    const auto forge = [&](osc::u32 forged) {
        std::vector<osc::u8> message;
        osc::sim::ByteWriter w(message);
        w.u8v(4); // a speed request
        w.u32v(2);
        w.u32v(forged);
        w.u32v(9);
        tc.broadcast(message);
        round();
    };
    const auto ask = [&](LockstepSession& from, osc::i32 rate) {
        REQUIRE(from.request_speed(rate));
        ++clock;
        round();
        CHECK(sa.speed() == rate);
        CHECK(sb.speed() == rate);
    };

    forge(0xFFFFFFFFu);
    ask(sa, 2);
    ask(sb, 3);

    for (int i = 0; i < 3; ++i) {
        clock += 0x7FFFFFFFu;
        forge(clock);
        CHECK(sa.speed() == 9);
        ask(sa, 4);
        ask(sb, 5);
    }
}

TEST_CASE("At speed, the lead cap keeps its time (M218i)", "[lockstep][speed]") {
    for (const osc::i32 speed : {10, -10}) {
        DYNAMIC_SECTION("at " << speed) {
            LoopbackHub hub;
            LuaGuard ga, gb;
            SimState a(ga.L, nullptr), b(gb.L, nullptr);
            LoopbackTransport ta(hub, hub.add_endpoint()), tb(hub, hub.add_endpoint());
            LockstepSession sa(a, ta, 0, {0, 1});
            LockstepSession sb(b, tb, 1, {0, 1});
            sa.set_speed_option(speed, false);
            for (int r = 0; r < 3; ++r) {
                sa.send_frame();
                sb.send_frame();
                sa.receive_and_advance();
                sb.receive_and_advance();
            }
            // B goes silent: A runs ahead two seconds' worth of rounds at
            // this speed
            const osc::u32 cap = speed > 0 ? 200 : 2;
            osc::u32 most = 0;
            for (int r = 0; r < 1000; ++r) {
                sa.send_frame();
                sa.receive_and_advance();
                most = std::max(most, lead(sa, a));
            }
            CHECK(most == cap);
            CHECK_FALSE(sa.has_dropped(1));
        }
    }
}

TEST_CASE("A network game every player saved resumes from each one's copy as if never stopped "
          "(OE-128)",
          "[lockstep][save]") {
    const bool held_beats = GENERATE(false, true);
    osc::lua::LuaState la, lb;
    SimState a(la.raw(), nullptr);
    SimState b(lb.raw(), nullptr);
    const EntityId ida = spawn_mover(a, 5.0f);
    spawn_mover(b, 5.0f);
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport tb(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1});
    LockstepSession sb(b, tb, 1, {0, 1});
    std::vector<osc::u8> copy_a, copy_b;
    osc::u32 saved_at = 0;
    sa.set_save_handler([&](const std::string& name) {
        CHECK(name == "evening");
        copy_a = osc::sim::save_sim_state(a);
        saved_at = a.tick_count();
    });
    sb.set_save_handler([&](const std::string&) {
        copy_b = osc::sim::save_sim_state(b);
        CHECK(b.tick_count() == saved_at); // the same tick on every peer
    });
    const auto round = [](LockstepSession& s1, LockstepSession& s2) {
        s1.send_frame();
        s2.send_frame();
        s1.receive_and_advance();
        s2.receive_and_advance();
    };
    // Each run gets the same orders at the same ticks
    const auto orders = [&](SimState& sim, LockstepSession& s) {
        if (sim.tick_count() == 0) s.submit_local({ida}, move_to(500.0f, 0.0f), true);
        if (sim.tick_count() == 25) s.submit_local({ida}, move_to(-200.0f, 40.0f), true);
    };
    tick_until(
        [&] {
            orders(a, sa);
            round(sa, sb);
        },
        "the game reaches tick 10", 20, [&] { return a.tick_count() >= 10; });
    if (held_beats) {
        sa.request_pause();
        for (int r = 0; r < 8; ++r) round(sa, sb);
        REQUIRE(a.paused());
        REQUIRE(a.beat_count() > a.tick_count());
        sb.request_resume();
        for (int r = 0; r < 8; ++r) round(sa, sb);
        REQUIRE_FALSE(a.paused());
    }
    osc::sim::SimCallbackEntry save;
    save.func_name = osc::sim::kSaveGameCallback;
    save.args["Name"] = std::string("evening");
    sb.submit_local_callback(std::move(save)); // either player may save
    // The game plays on, never stopped: what the resumed one must match
    tick_until(
        [&] {
            orders(a, sa);
            round(sa, sb);
        },
        "the game reaches tick 40", 60, [&] { return a.tick_count() >= 40; });
    REQUIRE(saved_at > 10);
    REQUIRE_FALSE(copy_a.empty());
    REQUIRE_FALSE(copy_b.empty());

    // Each player restores their own copy, as a resumed game's launch does,
    // and the two meet over a new connection
    osc::lua::LuaState la2, lb2;
    SimState a2(la2.raw(), nullptr);
    SimState b2(lb2.raw(), nullptr);
    REQUIRE(osc::sim::load_sim_state(a2, copy_a).empty());
    REQUIRE(osc::sim::load_sim_state(b2, copy_b).empty());
    a2.command_scheduler().forget_network_state();
    b2.command_scheduler().forget_network_state();
    REQUIRE(a2.tick_count() == saved_at);
    LoopbackHub hub2;
    LoopbackTransport ta2(hub2, hub2.add_endpoint());
    LoopbackTransport tb2(hub2, hub2.add_endpoint());
    LockstepSession sa2(a2, ta2, 0, {0, 1});
    LockstepSession sb2(b2, tb2, 1, {0, 1});
    CHECK(sa2.current_frame() == a2.beat_count() + 1);
    tick_until(
        [&] {
            orders(a2, sa2);
            round(sa2, sb2);
        },
        "the resumed game reaches tick 40", 100, [&] { return a2.tick_count() >= 40; });
    CHECK(b2.tick_count() == 40);
    CHECK(a2.compute_sync_checksum() == a.compute_sync_checksum());
    CHECK(b2.compute_sync_checksum() == a.compute_sync_checksum());
    CHECK_FALSE(sa2.desynced());
    CHECK_FALSE(sb2.desynced());
}

TEST_CASE("Fixed-speed lockstep session ignores remote speed change messages (2.8)", "[lockstep]") {
    LuaGuard ga, gb;
    SimState a(ga.L, nullptr);
    SimState b(gb.L, nullptr);
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport tb(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1});
    LockstepSession sb(b, tb, 1, {0, 1});
    sa.set_speed_option(0, /*adjustable=*/false);
    sb.set_speed_option(0, /*adjustable=*/true);

    // Local request on fixed-speed session is refused, and peer B's forged
    // kSpeedMessage must also be ignored.
    CHECK_FALSE(sa.request_speed(4));
    REQUIRE(sb.request_speed(4));
    sa.receive_and_advance();
    CHECK(sa.speed() == 0);
    CHECK(sa.take_speed_changes().empty());
}

TEST_CASE("Wave E: LockstepSession trims old checksum history to bounded window", "[lockstep]") {
    LuaGuard ga, gb;
    SimState a(ga.L, nullptr);
    SimState b(gb.L, nullptr);
    LoopbackHub hub;
    LoopbackTransport ta(hub, hub.add_endpoint());
    LoopbackTransport tb(hub, hub.add_endpoint());
    LockstepSession sa(a, ta, 0, {0, 1});
    LockstepSession sb(b, tb, 1, {0, 1});

    for (osc::u32 r = 0; r < 220; ++r) {
        sa.send_frame();
        sb.send_frame();
        sa.receive_and_advance();
        sb.receive_and_advance();
    }
    REQUIRE(a.beat_count() == 220);
    CHECK_FALSE(sa.desynced());
    CHECK_FALSE(sb.desynced());
    // History stays bounded near kKeepChecksumBeats instead of growing forever.
    CHECK(sa.checksum_history_size() <= 2 * (LockstepSession::kKeepChecksumBeats + 4));
    CHECK(sb.checksum_history_size() <= 2 * (LockstepSession::kKeepChecksumBeats + 4));
}
