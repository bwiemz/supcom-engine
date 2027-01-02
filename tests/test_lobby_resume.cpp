#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "lua/mp_net_state.hpp"
#include "lua/net_lobby.hpp"
#include "lua/session_clients.hpp"
#include "sim/lobby_net.hpp"
#include "sim/lockstep_session.hpp"
#include "sim/manipulator.hpp"
#include "sim/net_transport.hpp"
#include "sim/replay.hpp"
#include "sim/shield.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "support/lobby_world.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <memory>
#include <string>
#include <vector>

using osc::test::lobby_world::MpGuard;
using osc::test::lobby_world::World;

namespace {

struct HubPlayer {
    World w;
    std::unique_ptr<osc::sim::INetTransport> transport;
    std::unique_ptr<osc::sim::LockstepSession> session;

    HubPlayer() {
        REQUIRE(w.run(R"(
            abandoned = ''
            ScenarioInfo = {Options = {Timeouts = 3}, ArmySetup = {
                ARMY_1 = {Human = true}, ARMY_2 = {Human = true}, ARMY_3 = {Human = true}}}
        )"));
        w.sim.set_seed(1);
        w.sim.set_victory_condition("sandbox");
        for (const char* army : {"ARMY_1", "ARMY_2", "ARMY_3"}) {
            w.sim.add_army(army, army);
        }
        w.sim.begin_command_sources();
        for (osc::u32 source = 0; source < 3; ++source) {
            const auto army = static_cast<osc::i32>(source);
            w.sim.set_command_source(army, source, true);
            REQUIRE(w.run("brain = {AbandonedByPlayer = function(self)"
                          " abandoned = abandoned .. self.name end, name = '" +
                          std::to_string(source) + "'}"));
            lua_getglobal(w.state.raw(), "brain");
            w.sim.get_army(army)->set_lua_table_ref(luaL_ref(w.state.raw(), LUA_REGISTRYINDEX));
            auto unit = std::make_unique<osc::sim::Unit>();
            unit->set_army(army);
            unit->set_max_speed(6.0f);
            w.sim.entity_registry().register_entity(std::move(unit));
        }
    }

    bool attach(osc::sim::LoopbackHub& hub, int endpoint, osc::u32 local,
                const std::vector<osc::i32>& armies,
                const std::vector<osc::lua::SessionClient>& clients) {
        osc::lua::mp_begin_lobby_game(
            std::make_unique<osc::sim::LobbyGameTransport>(
                std::make_unique<osc::sim::LobbyNet>("Host", 8), osc::lua::net_lobby_clock_ms),
            local, armies, clients, 1);
        auto& mp = osc::lua::mp_net_state();
        mp.lobby_game = nullptr;
        mp.lobby_transport = std::make_unique<osc::sim::LoopbackTransport>(hub, endpoint);
        return osc::lua::mp_attach_session(w.sim);
    }
    void take_session() {
        auto& mp = osc::lua::mp_net_state();
        transport = std::move(mp.lobby_transport);
        session = std::move(mp.session);
    }
    std::string abandoned() {
        lua_getglobal(w.state.raw(), "abandoned");
        std::string armies = lua_tostring(w.state.raw(), -1);
        lua_pop(w.state.raw(), 1);
        return armies;
    }
};

void play_rounds(const std::vector<HubPlayer*>& players, int rounds) {
    for (int round = 0; round < rounds; ++round) {
        for (HubPlayer* p : players) {
            p->session->send_frame();
        }
        for (HubPlayer* p : players) {
            p->session->receive_and_advance();
        }
    }
}

} // namespace

TEST_CASE("A resumed lobby retains saved source ids for continued whole-game replays",
          "[lobby][lua][replay][resume]") {
    MpGuard guard;
    const auto setup = [](World& w) {
        w.sim.set_seed(1);
        w.sim.add_army("ARMY_1", "ARMY_1");
        w.sim.add_army("ARMY_2", "ARMY_2");
        REQUIRE(w.run(R"(
            ScenarioInfo = {Options = {Timeouts = 3}, ArmySetup = {
                ARMY_1 = {Human = true}, ARMY_2 = {Human = true}}}
        )"));
        w.sim.set_source_army(0, 0);
        w.sim.set_source_army(1, 1);
        w.sim.set_source_army(2, -1);   // the original observer
        w.sim.set_pause_timeouts(0, 1); // some timeouts were already used
        w.sim.set_pause_timeouts(1, 2);
        w.sim.set_pause_timeouts(2, 0);
        w.sim.begin_command_sources();
        w.sim.set_command_source(0, 0, true);
        w.sim.set_command_source(1, 1, true);
        w.sim.set_pause_holds(true);
        std::vector<osc::sim::EntityId> ids;
        for (osc::i32 army = 0; army < 2; ++army) {
            auto unit = std::make_unique<osc::sim::Unit>();
            unit->set_army(army);
            unit->set_max_speed(6.0f);
            ids.push_back(w.sim.entity_registry().register_entity(std::move(unit)));
        }
        return ids;
    };
    World original;
    const auto ids = setup(original);
    osc::lua::mp_begin_lobby_game(
        std::make_unique<osc::sim::LobbyGameTransport>(
            std::make_unique<osc::sim::LobbyNet>("Host", 1), osc::lua::net_lobby_clock_ms),
        1, {0, 1, -1}, {{42, "Alice"}, {10, "Host"}, {30, "Observer"}}, 1);
    REQUIRE(osc::lua::mp_attach_session(original.sim));
    original.sim.command_scheduler().set_lockstep(false);
    original.sim.set_pause_timeouts(0, 1);
    original.sim.set_pause_timeouts(1, 2);
    original.sim.set_recording(true);
    osc::sim::UnitCommand move;
    move.type = osc::sim::CommandType::Move;
    move.target_pos = {40, 0, 20};
    original.sim.schedule_command(0, {ids[0]}, move, true);
    for (int i = 0; i < 4; ++i) original.sim.tick();
    std::vector<osc::u8> snapshot;
    lua_settop(original.state.raw(), 0);
    const std::string saved_error = osc::sim::save_snapshot(original.sim, snapshot);
    INFO(saved_error);
    REQUIRE(saved_error.empty());
    World w;
    setup(w);
    lua_settop(w.state.raw(), 0);
    REQUIRE(osc::sim::load_snapshot(w.sim, snapshot).empty());
    w.sim.adopt_history(original.sim.recorded_replay());
    // The new lobby numbers the host first, the observer next, Alice last.
    std::vector<osc::lua::SessionClient> clients{{10, "Host"}, {30, "Observer"}, {42, "Alice"}};
    std::vector<osc::i32> armies{0, -1, 1};
    bool refused = false;
    SECTION("reordered lobby") {}
    SECTION("a new observer would change the recorded source layout") {
        clients.push_back({55, "NewObserver"});
        armies.push_back(-1);
        refused = true;
    }
    SECTION("all original players must return") {
        clients[2].name = "SomeoneElse";
        refused = true;
    }
    SECTION("duplicate player names are ambiguous") {
        clients[1].name = "Alice";
        refused = true;
    }
    osc::lua::mp_begin_lobby_game(
        std::make_unique<osc::sim::LobbyGameTransport>(
            std::make_unique<osc::sim::LobbyNet>("Host", 1), osc::lua::net_lobby_clock_ms),
        0, armies, clients, 1);
    const bool attached = osc::lua::mp_attach_session(w.sim);
    const auto& mp = osc::lua::mp_net_state();
    if (refused) {
        CHECK_FALSE(attached);
        CHECK_FALSE(mp.active());
        CHECK_FALSE(mp.resume_error.empty());
        return;
    }
    REQUIRE(attached);
    CHECK(mp.local_source == 1);
    CHECK(w.run("assert(SessionGetLocalCommandSource() == 2)"));
    CHECK(mp.all_sources == std::vector<osc::u32>{0, 1, 2});
    REQUIRE(mp.clients.size() == 3);
    CHECK(mp.clients[0].uid == 42);
    CHECK(mp.clients[1].uid == 10);
    CHECK(mp.clients[2].uid == 30);
    CHECK(mp.army_of(0) == 0);
    CHECK(mp.army_of(1) == 1);
    CHECK(mp.army_of(2) == -1);
    CHECK(mp.source_of_army(0) == 0);
    CHECK(mp.source_of_army(1) == 1);
    CHECK(w.sim.army_command_sources(0) == std::vector<osc::u32>{0});
    CHECK(w.sim.army_command_sources(1) == std::vector<osc::u32>{1});
    CHECK(w.sim.pause_timeouts(0) == 1);
    CHECK(w.sim.pause_timeouts(1) == 2);
    CHECK(w.sim.pause_timeouts(2) == 0);
    // Exercise command authority after attach, then play the entire history
    // from its original source mapping. Lockstep transport gating is tested
    // separately; here the scheduler runs without waiting on remote peers.
    w.sim.command_scheduler().set_lockstep(false);
    move.target_pos = {-20, 0, 40};
    w.sim.schedule_command(mp.local_source, {ids[1]}, move, true);
    for (int i = 0; i < 8; ++i) w.sim.tick();
    const auto& history = w.sim.recorded_replay();
    REQUIRE(history.commands.size() == 2);
    CHECK(history.commands.back().source == 1);
    World replayed;
    setup(replayed);
    osc::sim::ReplayPlayback playback(history);
    playback.start(replayed.sim);
    while (!playback.finished(replayed.sim)) {
        replayed.sim.tick();
        REQUIRE(playback.check(replayed.sim));
    }
    CHECK(replayed.sim.compute_sync_checksum() == w.sim.compute_sync_checksum());
}

TEST_CASE("A network save made after a drop is resumed by the players left",
          "[lobby][lua][resume][drop]") {
    MpGuard guard;
    enum Saved { kAgreed, kEnded, kOneAgreed };
    const Saved saved = GENERATE(kAgreed, kEnded, kOneAgreed);
    CAPTURE(saved);
    HubPlayer alice, host, bob;
    osc::sim::LoopbackHub hub;
    const std::vector<osc::lua::SessionClient> all{{42, "Alice"}, {10, "Host"}, {30, "Bob"}};
    osc::u32 source = 0;
    for (HubPlayer* p : {&alice, &host, &bob}) {
        REQUIRE(p->attach(hub, hub.add_endpoint(), source++, {0, 1, 2}, all));
        p->take_session();
    }
    play_rounds({&alice, &host, &bob}, 5);
    const auto copy = [](HubPlayer& p, std::vector<osc::u8>& into) {
        lua_settop(p.w.state.raw(), 0);
        REQUIRE(osc::sim::save_snapshot(p.w.sim, into).empty());
    };
    std::vector<osc::u8> host_copy;
    std::vector<osc::u8> bob_copy;
    const osc::u32 before_drop = host.w.sim.beat_count();
    if (saved == kOneAgreed) {
        copy(host, host_copy);
    }
    REQUIRE(host.session->eject(0));
    REQUIRE(bob.session->eject(0));
    host.session->receive_and_advance();
    bob.session->receive_and_advance();
    REQUIRE(host.session->has_dropped(0));
    REQUIRE(bob.session->has_dropped(0));
    if (saved == kEnded) {
        play_rounds({&host, &bob}, 3);
    }
    REQUIRE(host.w.sim.beat_count() == bob.w.sim.beat_count());
    REQUIRE(host.abandoned() == (saved == kEnded ? "0" : ""));
    const osc::u32 saved_at = host.w.sim.beat_count();
    if (saved == kOneAgreed) {
        REQUIRE(saved_at == before_drop);
    } else {
        copy(host, host_copy);
    }
    copy(bob, bob_copy);

    HubPlayer host_again, bob_again;
    const auto restore = [](const std::vector<osc::u8>& from, HubPlayer& to) {
        lua_settop(to.w.state.raw(), 0);
        REQUIRE(osc::sim::load_snapshot(to.w.sim, from).empty());
        // As App::restored does
        to.w.sim.command_scheduler().forget_network_state();
        to.w.sim.schedule_post_load();
    };
    restore(host_copy, host_again);
    restore(bob_copy, bob_again);

    osc::sim::LoopbackHub hub2;
    for (int i = 0; i < 3; ++i) {
        hub2.add_endpoint();
    }
    if (saved == kEnded) {
        CHECK_FALSE(
            host_again.attach(hub2, 1, 0, {0, 1, 2}, {{10, "Host"}, {30, "Bob"}, {42, "Alice"}}));
    }
    const std::vector<osc::lua::SessionClient> left{{30, "Bob"}, {10, "Host"}};
    const auto& mp = osc::lua::mp_net_state();
    const bool attached = host_again.attach(hub2, 1, 1, {0, 1}, left);
    INFO(mp.resume_error);
    REQUIRE(attached);
    CHECK(mp.local_source == 1);
    CHECK(mp.all_sources == std::vector<osc::u32>{1, 2});
    CHECK(mp.army_of(0) == -1);
    CHECK(mp.army_of(1) == 1);
    CHECK(mp.army_of(2) == 2);
    CHECK(mp.source_of_army(0) == -1);
    CHECK(host_again.w.run(R"(
        local clients = GetSessionClients()
        assert(table.getn(clients) == 3)
        assert(clients[1].name == 'Alice' and not clients[1].connected, 'Alice left')
        assert(table.getn(clients[1].authorizedCommandSources) == 0, 'she commands nothing')
        assert(clients[2].name == 'Host' and clients[2]['local'])
        assert(clients[3].name == 'Bob' and clients[3].authorizedCommandSources[1] == 3)
    )"));
    host_again.take_session();
    REQUIRE(bob_again.attach(hub2, 2, 0, {0, 1}, left));
    CHECK(mp.local_source == 2);
    bob_again.take_session();

    play_rounds({&host_again, &bob_again}, 20);
    for (HubPlayer* p : {&host_again, &bob_again}) {
        CHECK(p->w.sim.beat_count() == saved_at + 20);
        CHECK(p->abandoned() == "0");
        CHECK(p->w.sim.army_command_sources(0).empty());
        CHECK_FALSE(p->session->desynced());
    }
    CHECK(host_again.w.sim.compute_sync_checksum() == bob_again.w.sim.compute_sync_checksum());
}
