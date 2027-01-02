// Saved games (M208a): a save is the game's recording, and a load replays it
// to the saved tick before the player takes over.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "core/game_state.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/selection_sets.hpp"
#include "lua/session_clients.hpp"
#include "lua/sim_bindings.hpp"
#include "lua/sim_sync.hpp"
#include "map/heightmap.hpp"
#include "map/intel_grid.hpp"
#include "map/terrain.hpp"
#include "sim/build_info.hpp"
#include "sim/lua_sim.hpp"
#include "sim/manipulator.hpp"
#include "sim/replay.hpp"
#include "sim/saved_game.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/state_io.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "support/tick_until.hpp"
#include "ui/ui_control.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using osc::sim::CommandType;
using osc::sim::Replay;
using osc::sim::SavedGame;
using osc::sim::SaveLoadError;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::test::tick_until;

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

/// The same world in every sim, as a scenario would build it.
std::vector<osc::sim::EntityId> setup(SimState& sim) {
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");
    std::vector<osc::sim::EntityId> ids;
    for (int i = 0; i < 3; ++i) {
        auto u = std::make_unique<Unit>();
        u->set_army(i % 2);
        u->set_max_speed(6.0f);
        u->set_position({static_cast<osc::f32>(i * 20), 0.0f, 0.0f});
        ids.push_back(sim.entity_registry().register_entity(std::move(u)));
    }
    osc::sim::GameSetup game;
    game.scenario = "/maps/test/test_scenario.lua";
    game.seed = 31;
    sim.set_game_setup(game);
    return ids;
}

/// What SessionIsBeingRecorded() answers in the UI's state of `sim`'s game.
bool ui_says_recorded(SimState& sim) {
    osc::lua::LuaState ui;
    osc::ui::UIControlRegistry registry;
    osc::lua::register_moho_bindings(ui, sim);
    osc::lua::register_ui_bindings(ui, registry);
    osc::GameStateManager game_state; // in a game, as the function asks
    game_state.transition_to(osc::GameState::GAME, nullptr);
    lua_pushstring(ui.raw(), "__osc_game_state_mgr");
    lua_pushlightuserdata(ui.raw(), &game_state);
    lua_rawset(ui.raw(), LUA_REGISTRYINDEX);
    auto r = ui.do_string("recorded = SessionIsBeingRecorded()");
    INFO((r.ok() ? std::string() : r.error().message));
    REQUIRE(r.ok());
    lua_pushstring(ui.raw(), "recorded");
    lua_rawget(ui.raw(), LUA_GLOBALSINDEX);
    REQUIRE(lua_type(ui.raw(), -1) == LUA_TBOOLEAN);
    const bool recorded = lua_toboolean(ui.raw(), -1) != 0;
    lua_pop(ui.raw(), 1);
    return recorded;
}

UnitCommand move_to(osc::f32 x, osc::f32 z) {
    UnitCommand c;
    c.type = CommandType::Move;
    c.target_pos = {x, 0.0f, z};
    return c;
}

/// A player's order, as the UI gives one between ticks.
void player_order(SimState& sim, osc::sim::EntityId unit, const UnitCommand& cmd) {
    sim.set_human_input_active(true);
    sim.route_command({unit}, cmd, true);
    sim.set_human_input_active(false);
}

SavedGame sample_save() {
    SavedGame save;
    save.build = osc::sim::build_id();
    save.name = "Before the push";
    save.beat = 12;
    save.game.has_setup = true;
    save.game.setup.scenario = "/maps/SCMP_009/SCMP_009_scenario.lua";
    save.game.final_beat = 12;
    save.game.checksum_from = 1;
    save.game.checksums.assign(12, 0xabcdef01u);
    osc::sim::ScheduledCommand c;
    c.exec_beat = 13; // given before the save, not run yet
    c.unit_ids = {osc::sim::EntityId::of(7, 1)};
    c.command = move_to(5.0f, 6.0f);
    save.game.commands.push_back(c);
    return save;
}

} // namespace

TEST_CASE("A saved game round-trips", "[savegame]") {
    const SavedGame save = sample_save();
    SavedGame out;
    REQUIRE(SavedGame::deserialize(save.serialize(), out) == SaveLoadError::None);
    CHECK(out.version == SavedGame::kVersion);
    CHECK(out.build == save.build);
    CHECK(out.name == "Before the push");
    CHECK(out.beat == 12);
    CHECK(out.game.setup.scenario == save.game.setup.scenario);
    CHECK(out.game.checksums == save.game.checksums);
    REQUIRE(out.game.commands.size() == 1);
    CHECK(out.game.commands[0].exec_beat == 13);
    CHECK(out.game.commands[0].command.target_pos.x == 5.0f);
}

TEST_CASE("A save that can't load says why, as retail's dialog words it", "[savegame]") {
    SavedGame out;
    const auto refused = [&](const std::vector<osc::u8>& bytes) {
        const SaveLoadError error = SavedGame::deserialize(bytes, out);
        CHECK(out.name.empty()); // nothing half-read
        return error;
    };
    CHECK(refused({}) == SaveLoadError::InvalidFormat);
    CHECK(refused({'O', 'S', 'C', 'R', 5, 0, 0, 0}) == SaveLoadError::InvalidFormat); // a replay

    SavedGame save = sample_save();
    auto bytes = save.serialize();
    // Cut short anywhere, it is refused whole.
    for (size_t cut : {size_t{3}, size_t{9}, size_t{20}, bytes.size() / 2, bytes.size() - 1}) {
        const std::vector<osc::u8> part(bytes.begin(),
                                        bytes.begin() + static_cast<std::ptrdiff_t>(cut));
        CHECK(refused(part) == SaveLoadError::InvalidFormat);
    }

    // Another save format, or another build: WrongVersion.
    auto newer = bytes;
    newer[7] = static_cast<osc::u8>(SavedGame::kVersion + 1);
    CHECK(refused(newer) == SaveLoadError::WrongVersion);
    save.build = "0.0.0-elsewhere";
    CHECK(refused(save.serialize()) == SaveLoadError::WrongVersion);

    // A recording that can't start a game, or doesn't reach the saved tick.
    save = sample_save();
    save.game.has_setup = false;
    CHECK(refused(save.serialize()) == SaveLoadError::InvalidFormat);
    save = sample_save();
    save.beat = 11;
    CHECK(refused(save.serialize()) == SaveLoadError::InvalidFormat);

    CHECK(std::string(osc::sim::save_load_error_name(SaveLoadError::WrongVersion)) ==
          "WrongVersion");
    CHECK(std::string(osc::sim::save_load_error_name(SaveLoadError::CantOpen)) == "CantOpen");
}

TEST_CASE("A loaded game plays on as the saved one did", "[savegame][sync]") {
    // --- The game, saved at tick 10 with a player's order still to run ---
    LuaGuard ga;
    SimState a(ga.L, nullptr);
    a.set_seed(31);
    const auto ids = setup(a);
    a.set_recording(true);
    a.schedule_command(0, {ids[0]}, move_to(300.0f, 0.0f), true);
    for (int i = 0; i < 10; ++i) a.tick();
    player_order(a, ids[1], move_to(0.0f, 300.0f)); // runs in beat 11
    SavedGame loaded;
    const SavedGame save = osc::sim::save_game(a, "mid-game");
    CHECK(save.beat == 10);
    REQUIRE(SavedGame::deserialize(save.serialize(), loaded) == SaveLoadError::None);

    // The saved game plays on, the player giving one more order.
    for (int i = 0; i < 20; ++i) {
        if (a.tick_count() == 15) player_order(a, ids[2], move_to(-200.0f, 40.0f));
        a.tick();
    }

    // --- Loaded into a fresh sim ---
    LuaGuard gb;
    SimState b(gb.L, nullptr);
    b.set_seed(loaded.game.seed);
    REQUIRE(setup(b) == ids);
    b.set_recording(true);
    osc::sim::ReplayPlayback playback(loaded.game);
    playback.resume(b);
    CHECK(b.resuming());
    CHECK(b.playback()); // the player's input waits for the saved tick
    player_order(b, ids[2], move_to(999.0f, 999.0f));
    while (b.resuming()) {
        b.tick();
        REQUIRE(playback.check(b));
        REQUIRE(b.tick_count() <= 10);
    }
    CHECK(b.tick_count() == 10);
    CHECK_FALSE(b.playback()); // the player's again
    for (int i = 0; i < 20; ++i) {
        if (b.tick_count() == 15) player_order(b, ids[2], move_to(-200.0f, 40.0f));
        b.tick();
    }
    CHECK(b.compute_sync_checksum() == a.compute_sync_checksum());
    // Its recording is the whole game again, so it saves and loads too.
    CHECK(b.recorded_replay().checksums == a.recorded_replay().checksums);
    CHECK(b.recorded_replay().commands.size() == a.recorded_replay().commands.size());
    const auto* u = static_cast<const Unit*>(b.entity_registry().find(ids[1]));
    CHECK(u->position().z > 0.0f); // the order pending at the save ran
}

TEST_CASE("A game saved before its first tick is the player's at once", "[savegame]") {
    LuaGuard ga;
    SimState a(ga.L, nullptr);
    const auto ids = setup(a);
    a.set_recording(true);
    player_order(a, ids[0], move_to(50.0f, 0.0f));
    const SavedGame save = osc::sim::save_game(a, "start");
    CHECK(save.beat == 0);
    REQUIRE(save.game.commands.size() == 1);

    LuaGuard gb;
    SimState b(gb.L, nullptr);
    setup(b);
    b.start_resume(save.game);
    CHECK_FALSE(b.resuming());
    CHECK_FALSE(b.playback());
    b.tick();
    a.tick();
    CHECK(b.compute_sync_checksum() == a.compute_sync_checksum());
    const auto* u = static_cast<const Unit*>(b.entity_registry().find(ids[0]));
    CHECK_FALSE(u->command_queue().empty());
}

TEST_CASE("A game restored from its snapshot plays on as the saved one did", "[savegame][sync]") {
    // --- The game, saved at tick 10 with a player's order still to run ---
    LuaGuard ga;
    SimState a(ga.L, nullptr);
    a.set_seed(31);
    const auto ids = setup(a);
    a.set_recording(true);
    a.schedule_command(0, {ids[0]}, move_to(300.0f, 0.0f), true);
    for (int i = 0; i < 10; ++i) a.tick();
    player_order(a, ids[1], move_to(0.0f, 300.0f)); // runs in beat 11
    const SavedGame save = osc::sim::save_game(a, "mid-game");
    REQUIRE_FALSE(save.snapshot.empty());
    SavedGame loaded;
    REQUIRE(SavedGame::deserialize(save.serialize(), loaded) == SaveLoadError::None);
    CHECK(loaded.snapshot == save.snapshot); // through the file's compression
    for (int i = 0; i < 20; ++i) {
        if (a.tick_count() == 15) player_order(a, ids[2], move_to(-200.0f, 40.0f));
        a.tick();
    }

    // --- Restored into a sim booted for the same game ---
    LuaGuard gb;
    SimState b(gb.L, nullptr);
    b.set_seed(loaded.game.seed);
    REQUIRE(setup(b) == ids);
    const std::string err = osc::sim::load_snapshot(b, loaded.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    b.set_recording(true);
    b.adopt_history(loaded.game);
    CHECK(b.tick_count() == 10);
    CHECK(b.compute_sync_checksum() == loaded.game.checksums.back());
    for (int i = 0; i < 20; ++i) {
        if (b.tick_count() == 15) player_order(b, ids[2], move_to(-200.0f, 40.0f));
        b.tick();
    }
    CHECK(b.compute_sync_checksum() == a.compute_sync_checksum());
    // Its recording is the whole game, so it saves and loads again.
    CHECK(b.recorded_replay().checksums == a.recorded_replay().checksums);
    CHECK(b.recorded_replay().commands.size() == a.recorded_replay().commands.size());
    const auto* u = static_cast<const Unit*>(b.entity_registry().find(ids[1]));
    CHECK(u->position().z > 0.0f);
}

TEST_CASE("A snapshot holds Moho's random stream where the game left it", "[savegame][sync]") {
    LuaGuard ga;
    SimState a(ga.L, nullptr);
    a.set_seed(31);
    a.set_moho_random(true);
    const auto ids = setup(a);
    a.set_recording(true);
    for (int i = 0; i < 700; ++i) {
        a.random().next_u32();
    }
    const SavedGame save = osc::sim::save_game(a, "mt");
    REQUIRE_FALSE(save.snapshot.empty());

    LuaGuard gb;
    SimState b(gb.L, nullptr);
    b.set_seed(31);
    REQUIRE(setup(b) == ids);
    const std::string err = osc::sim::load_snapshot(b, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    CHECK(b.moho_random());
    CHECK(b.compute_sync_checksum() == a.compute_sync_checksum());
    for (int i = 0; i < 1000; ++i) {
        REQUIRE(b.random().next_u32() == a.random().next_u32());
    }

    LuaGuard gc;
    SimState c(gc.L, nullptr);
    c.set_seed(31);
    setup(c);
    c.set_recording(true);
    const SavedGame plain = osc::sim::save_game(c, "splitmix");
    LuaGuard gd;
    SimState d(gd.L, nullptr);
    d.set_seed(31);
    d.set_moho_random(true);
    setup(d);
    REQUIRE(osc::sim::load_snapshot(d, plain.snapshot).empty());
    CHECK_FALSE(d.moho_random());
    CHECK(d.random().next_u64() == c.random().next_u64());
}

TEST_CASE("A snapshot holds the sim's math.random where the game left it", "[savegame][lua]") {
    struct Game {
        osc::lua::LuaState lua;
        SimState sim{lua.raw(), nullptr};
        Game() {
            osc::lua::register_moho_bindings(lua, sim);
            osc::lua::register_sim_bindings(lua, sim);
            sim.set_seed(31);
            setup(sim);
            lua_settop(lua.raw(), 0);
        }
        double draw(const char* code = "return math.random()") {
            REQUIRE(lua.do_string(code).ok());
            const double v = lua_tonumber(lua.raw(), -1);
            lua_pop(lua.raw(), 1);
            return v;
        }
    };
    const bool drawn = GENERATE(true, false);
    CAPTURE(drawn);
    Game a;
    osc::sim::SimRandom expect(drawn ? 77 : 1);
    if (drawn) {
        a.draw("math.randomseed(77) return math.random()");
        expect.range(0.0f, 1.0f);
    }
    std::vector<osc::u8> snap;
    std::string err = osc::sim::save_snapshot(a.sim, snap);
    INFO(err);
    REQUIRE(err.empty());

    Game b;
    b.draw("math.randomseed(5) return math.random()");
    err = osc::sim::load_snapshot(b.sim, snap);
    REQUIRE(err.empty());
    const double first = b.draw();
    CHECK(first == expect.range(0.0f, 1.0f));
    REQUIRE(first == a.draw());
    for (int i = 0; i < 20; ++i) {
        REQUIRE(b.draw() == a.draw());
    }
}

TEST_CASE("A snapshot keeps where an order not yet run goes in its queue", "[savegame]") {
    LuaGuard ga;
    SimState a(ga.L, nullptr);
    a.set_seed(31);
    const auto ids = setup(a);
    a.set_recording(true);
    UnitCommand order = move_to(50.0f, 0.0f);
    order.insert_before = 0x01000004u;
    a.schedule_command(0, {ids[0]}, order, false);
    const SavedGame save = osc::sim::save_game(a, "insert");
    REQUIRE_FALSE(save.snapshot.empty());

    LuaGuard gb;
    SimState b(gb.L, nullptr);
    b.set_seed(31);
    REQUIRE(setup(b) == ids);
    const std::string err = osc::sim::load_snapshot(b, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    const auto pending = b.command_scheduler().pending();
    REQUIRE(pending.size() == 1);
    CHECK(pending[0].command.insert_before == 0x01000004u);
}

TEST_CASE("A snapshot keeps the order a coordinated attack goes with, and its formation's "
          "orientation",
          "[savegame]") {
    LuaGuard ga;
    SimState a(ga.L, nullptr);
    a.set_seed(31);
    const auto ids = setup(a);
    a.set_recording(true);
    UnitCommand order;
    order.type = CommandType::Attack;
    order.target_id = ids[1];
    order.coordinate_with = 0x01000004u;
    order.orientation = {0.0f, 0.0f, 1.0f, 0.0f};
    a.schedule_command(0, {ids[0]}, order, false);
    const SavedGame save = osc::sim::save_game(a, "coordinated");
    REQUIRE_FALSE(save.snapshot.empty());

    LuaGuard gb;
    SimState b(gb.L, nullptr);
    b.set_seed(31);
    REQUIRE(setup(b) == ids);
    const std::string err = osc::sim::load_snapshot(b, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    const auto pending = b.command_scheduler().pending();
    REQUIRE(pending.size() == 1);
    CHECK(pending[0].command.coordinate_with == 0x01000004u);
    CHECK(pending[0].command.orientation.z == 1.0f);
    CHECK(pending[0].command.orientation.w == 0.0f);
}

TEST_CASE("A restored game's history records the pathing it plays with", "[savegame]") {
    // A save from before replay format 16 doesn't say; its snapshot does,
    // and a save of the restored game must carry it.
    Replay old;
    old.version = 15;
    old.has_setup = true;
    old.setup.scenario = "/maps/x/x_scenario.lua";
    old.setup.moho_pathing = false;

    LuaGuard g;
    SimState s(g.L, nullptr);
    s.set_moho_pathing(true); // as load_snapshot leaves it
    s.adopt_history(old);
    CHECK(s.recorded_replay().setup.moho_pathing);

    Replay again;
    REQUIRE(Replay::deserialize(s.recorded_replay().serialize(), again));
    CHECK(again.version == Replay::kVersion);
    CHECK(again.setup.moho_pathing);
}

TEST_CASE("A snapshot after another game loads in a fresh process", "[savegame]") {
    const auto register_unit = [](lua_State* L, osc::blueprints::BlueprintStore& store,
                                  const std::string& id) {
        const std::string chunk = "return { BlueprintId = '" + id + "' }";
        REQUIRE(luaL_loadbuffer(L, chunk.data(), chunk.size(), "bp") == 0);
        REQUIRE(lua_pcall(L, 0, 1, 0) == 0);
        store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
        lua_pop(L, 1);
    };

    LuaGuard last;
    LuaGuard ga;
    osc::blueprints::BlueprintStore played{last.L};
    register_unit(last.L, played, "modunit");
    played.rebind(ga.L);
    register_unit(ga.L, played, "tank");
    SimState a(ga.L, &played);
    setup(a);
    a.tick();
    std::vector<osc::u8> snap;
    REQUIRE(osc::sim::save_snapshot(a, snap).empty());

    LuaGuard gb;
    osc::blueprints::BlueprintStore fresh{gb.L};
    register_unit(gb.L, fresh, "tank");
    SimState b(gb.L, &fresh);
    setup(b);
    const std::string err = osc::sim::load_snapshot(b, snap);
    INFO(err);
    CHECK(err.empty());
    CHECK(b.tick_count() == 1);
}

TEST_CASE("A damaged snapshot is refused before anything loads", "[savegame]") {
    LuaGuard ga;
    SimState a(ga.L, nullptr);
    setup(a);
    for (int i = 0; i < 5; ++i) a.tick();
    std::vector<osc::u8> snap;
    REQUIRE(osc::sim::save_snapshot(a, snap).empty());
    for (size_t at : {size_t{3}, snap.size() / 3, snap.size() / 2, snap.size() - 9}) {
        auto bad = snap;
        bad[at] ^= 0x10;
        LuaGuard gb;
        SimState b(gb.L, nullptr);
        setup(b);
        CHECK_FALSE(osc::sim::load_snapshot(b, bad).empty());
        CHECK(b.tick_count() == 0); // untouched
    }
    LuaGuard gc;
    SimState c(gc.L, nullptr);
    setup(c);
    c.tick();
    CHECK_FALSE(osc::sim::load_snapshot(c, snap).empty()); // only into a sim that hasn't run
}

TEST_CASE("Only its own installation's snapshot is trusted", "[savegame]") {
    LuaGuard ga;
    SimState a(ga.L, nullptr);
    setup(a);
    a.set_recording(true);
    a.tick();
    SavedGame save = osc::sim::save_game(a, "signed");
    REQUIRE_FALSE(save.snapshot.empty());
    osc::sim::SnapshotKey mine{}, theirs{};
    mine.fill(7);
    theirs.fill(9);
    osc::core::Sha256Digest binary{};
    binary.fill(3);
    CHECK_FALSE(osc::sim::snapshot_signed(save, mine)); // not signed yet
    osc::sim::sign_snapshot(save, mine, binary);
    SavedGame loaded;
    REQUIRE(SavedGame::deserialize(save.serialize(), loaded) == SaveLoadError::None);
    CHECK(loaded.snapshot_binary == binary); // the binary that took it, carried
    CHECK(osc::sim::snapshot_signed(loaded, mine));
    CHECK_FALSE(osc::sim::snapshot_signed(loaded, theirs));
    SavedGame relabelled = loaded;
    relabelled.snapshot_binary[0] ^= 1; // the signature covers the binary
    CHECK_FALSE(osc::sim::snapshot_signed(relabelled, mine));
    loaded.snapshot[loaded.snapshot.size() / 2] ^= 1; // changed after signing
    CHECK_FALSE(osc::sim::snapshot_signed(loaded, mine));
}

namespace {

struct PauseHeard {
    LuaGuard ui;
    lua_State* sim_L;
    osc::lua::SyncQueue sync;
    explicit PauseHeard(SimState& sim) : sim_L(sim.lua_state()) {
        osc::sim::set_sim(ui.L, &sim);
        osc::sim::set_sim(sim_L, &sim);
        // UserSync.lua's: gamemain.OnPause and OnResume as Sync.PausedBy comes and goes
        const char* hooks = "pauses, resumes = 0, 0 Sync, PreviousSync = {}, {} "
                            "function OnSync() "
                            "  if Sync.PausedBy then "
                            "    if not PreviousSync.PausedBy then pauses = pauses + 1 end "
                            "  elseif PreviousSync.PausedBy then resumes = resumes + 1 end "
                            "end";
        REQUIRE(luaL_loadbuffer(ui.L, hooks, std::strlen(hooks), "hooks") == 0);
        REQUIRE(lua_pcall(ui.L, 0, 0, 0) == 0);
    }
    int count(const char* name) const {
        lua_pushstring(ui.L, name);
        lua_rawget(ui.L, LUA_GLOBALSINDEX);
        const int n = static_cast<int>(lua_tonumber(ui.L, -1));
        lua_pop(ui.L, 1);
        return n;
    }
    bool session_paused() const {
        bool paused = true;
        REQUIRE(osc::lua::session_is_paused(ui.L, paused));
        return paused;
    }
    void beat() { sync.deliver(sim_L, ui.L); }
};

} // namespace

TEST_CASE("A game saved on pause loads unpaused, as retail's, and replays as it played",
          "[savegame][pause]") {
    const osc::u32 source = GENERATE(0u, 1u);
    const bool from_snapshot = GENERATE(true, false);
    const auto boot = [](SimState& sim) {
        sim.set_seed(31);
        auto ids = setup(sim);
        sim.set_pause_timeouts(0, 3);
        sim.set_pause_timeouts(1, 3);
        return ids;
    };
    LuaGuard ga;
    SimState a(ga.L, nullptr);
    const auto ids = boot(a);
    a.set_recording(true);
    for (int i = 0; i < 5; ++i) {
        a.tick();
    }
    osc::sim::SimCallbackEntry pause;
    pause.func_name = osc::sim::kRequestPauseCallback;
    a.schedule_callback(source, std::move(pause));
    for (int i = 0; i < 4; ++i) {
        a.tick();
    }
    REQUIRE(a.paused_by() == static_cast<osc::i32>(source));
    REQUIRE(a.tick_count() == 5);
    const SavedGame save = osc::sim::save_game(a, "paused");
    REQUIRE_FALSE(save.snapshot.empty());
    PauseHeard paused_ui(a);
    paused_ui.beat();
    CHECK(paused_ui.count("pauses") == 1);

    LuaGuard gb;
    SimState b(gb.L, nullptr);
    REQUIRE(boot(b) == ids);
    b.set_recording(true);
    if (from_snapshot) {
        REQUIRE(osc::sim::load_snapshot(b, save.snapshot).empty());
        b.adopt_history(save.game);
    } else {
        osc::sim::ReplayPlayback catch_up(save.game);
        catch_up.resume(b);
        tick_until(
            [&] {
                b.tick();
                REQUIRE(catch_up.check(b));
            },
            "the load catches up to the saved tick", 20, [&] { return !b.resuming(); });
    }
    REQUIRE(b.beat_count() == a.beat_count());
    PauseHeard ui(b);
    b.schedule_post_load();
    CHECK_FALSE(b.paused());
    CHECK_FALSE(ui.session_paused());
    for (int i = 0; i < 5; ++i) {
        ui.beat();
        b.tick();
    }
    ui.beat();
    CHECK(b.tick_count() == 10);
    CHECK(ui.count("pauses") == 0);
    CHECK(ui.count("resumes") == 0);
    CHECK(b.pause_timeouts(source) == 2);

    const SavedGame again = osc::sim::save_game(b, "again");
    LuaGuard gc;
    SimState c(gc.L, nullptr);
    REQUIRE(boot(c) == ids);
    c.set_recording(true);
    osc::sim::ReplayPlayback replay(again.game);
    replay.resume(c);
    tick_until(
        [&] {
            c.tick();
            REQUIRE(replay.check(c));
        },
        "the load catches up to the saved tick", 30, [&] { return !c.resuming(); });
    CHECK(c.tick_count() == 10);
    CHECK_FALSE(c.paused());
}

TEST_CASE("A save holds none of the Sync its user side hasn't had", "[savegame][sync]") {
    const auto run = [](lua_State* L, const char* code) {
        REQUIRE(luaL_loadbuffer(L, code, std::strlen(code), "code") == 0);
        REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
    };
    const auto boot = [&](lua_State* L, SimState& sim, osc::lua::SyncQueue& sync) {
        run(L, "function ResetSyncTable() Sync = {} end ResetSyncTable()");
        setup(sim);
        sim.set_beat_observer([&sync](const SimState& s) {
            lua_State* SL = s.lua_state();
            lua_pushstring(SL, "Sync");
            lua_rawget(SL, LUA_GLOBALSINDEX);
            lua_pushstring(SL, "Beat");
            lua_pushnumber(SL, s.beat_count());
            lua_rawset(SL, -3);
            lua_pop(SL, 1);
            sync.queue(SL, nullptr);
        });
    };
    const auto delivered = [&](osc::lua::SyncQueue& sync, lua_State* sim_L) {
        LuaGuard ui;
        run(ui.L, "seen = '' function OnSync() seen = seen .. Sync.Beat .. ',' end");
        while (sync.pending()) {
            sync.deliver(sim_L, ui.L);
        }
        lua_pushstring(ui.L, "seen");
        lua_rawget(ui.L, LUA_GLOBALSINDEX);
        std::string seen = lua_tostring(ui.L, -1);
        lua_pop(ui.L, 1);
        return seen;
    };

    LuaGuard ga;
    SimState a(ga.L, nullptr);
    osc::lua::SyncQueue sync_a;
    boot(ga.L, a, sync_a);
    a.set_recording(true);
    for (int i = 0; i < 3; ++i) {
        a.tick();
    }
    const SavedGame save = osc::sim::save_game(a, "three beats queued");
    REQUIRE_FALSE(save.snapshot.empty());
    CHECK(delivered(sync_a, ga.L) == "1,2,3,");

    LuaGuard gb;
    SimState b(gb.L, nullptr);
    osc::lua::SyncQueue sync_b;
    boot(gb.L, b, sync_b);
    REQUIRE(osc::sim::load_snapshot(b, save.snapshot).empty());
    b.tick();
    CHECK(delivered(sync_b, gb.L) == "4,");
}

TEST_CASE("SessionIsBeingRecorded answers true in a recorded new game", "[savegame][lua]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    setup(sim);
    CHECK_FALSE(ui_says_recorded(sim)); // not recording, as a replay plays
    sim.set_recording(true);
    sim.tick();
    CHECK_FALSE(sim.loaded_from_save());
    CHECK(ui_says_recorded(sim));
}

TEST_CASE("SessionIsBeingRecorded answers false in a game loaded from a save", "[savegame][lua]") {
    // Moho's CSavedGame::CreateSinglePlayerSessionInfo starts a loaded save's
    // session unrecorded. The engine's sim records it all the same (a later
    // save writes its history), so the answer is the session's, not the
    // recording's.
    LuaGuard ga;
    SimState a(ga.L, nullptr);
    a.set_seed(31);
    const auto ids = setup(a);
    a.set_recording(true);
    a.schedule_command(0, {ids[0]}, move_to(300.0f, 0.0f), true);
    for (int i = 0; i < 10; ++i) a.tick();
    const SavedGame save = osc::sim::save_game(a, "mid-game");
    REQUIRE_FALSE(save.snapshot.empty());

    // Restored from its snapshot, as App::restore_save does
    LuaGuard gb;
    SimState b(gb.L, nullptr);
    b.set_seed(save.game.seed);
    setup(b);
    REQUIRE(osc::sim::load_snapshot(b, save.snapshot).empty());
    b.set_recording(true);
    b.adopt_history(save.game);
    CHECK(b.recording());
    CHECK(b.loaded_from_save());
    CHECK_FALSE(ui_says_recorded(b));

    // Caught up from its history instead, as the load falls back to
    LuaGuard gc;
    SimState c(gc.L, nullptr);
    c.set_seed(save.game.seed);
    setup(c);
    osc::sim::ReplayPlayback(save.game).resume(c);
    c.set_recording(true);
    CHECK(c.recording());
    CHECK(c.loaded_from_save());
    CHECK_FALSE(ui_says_recorded(c));
    tick_until([&] { c.tick(); }, "the load catches up to the saved tick", 20,
               [&] { return !c.resuming(); });
    CHECK_FALSE(ui_says_recorded(c)); // the player's again: still a loaded game
}

TEST_CASE("A game loaded from a save saves again with its whole history", "[savegame]") {
    LuaGuard ga;
    SimState a(ga.L, nullptr);
    a.set_seed(31);
    const auto ids = setup(a);
    a.set_recording(true);
    a.schedule_command(0, {ids[0]}, move_to(300.0f, 0.0f), true);
    for (int i = 0; i < 10; ++i) a.tick();
    const SavedGame first = osc::sim::save_game(a, "first");
    for (int i = 0; i < 10; ++i) a.tick();

    LuaGuard gb;
    SimState b(gb.L, nullptr);
    b.set_seed(first.game.seed);
    setup(b);
    REQUIRE(osc::sim::load_snapshot(b, first.snapshot).empty());
    b.set_recording(true);
    b.adopt_history(first.game);
    for (int i = 0; i < 10; ++i) b.tick();
    REQUIRE(b.loaded_from_save()); // unrecorded, as the session reports it...
    const SavedGame again = osc::sim::save_game(b, "again");
    // ...and the save holds the game from its first tick
    CHECK(again.beat == 20);
    CHECK(again.game.checksums == a.recorded_replay().checksums);
    CHECK(again.game.commands.size() == a.recorded_replay().commands.size());
}

TEST_CASE("A sim snapshot of the version before the current one is rejected even under the "
          "current SavedGame header and build ID",
          "[savegame][save]") {
    const auto read_u32_le = [](const std::vector<osc::u8>& buf, size_t off) {
        osc::u32 v = 0;
        std::memcpy(&v, buf.data() + off, sizeof v);
        return v;
    };
    const auto write_u32_le = [](std::vector<osc::u8>& buf, size_t off, osc::u32 v) {
        std::memcpy(buf.data() + off, &v, sizeof v);
    };
    // Mirrors sim_snapshot.cpp's trailing integrity hash so the OSCSNAP1 container stays valid
    // when we downgrade the embedded OSCSIM01 version by one.
    const auto snapshot_hash = [](const osc::u8* p, size_t n) {
        osc::u64 h = 0xcbf29ce484222325ull;
        size_t i = 0;
        for (; i + 8 <= n; i += 8) {
            osc::u64 w = 0;
            std::memcpy(&w, p + i, sizeof w);
            h = (h ^ w) * 0x9E3779B97F4A7C15ull;
            h ^= h >> 32;
        }
        for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
        return h;
    };

    LuaGuard ga;
    SimState src(ga.L, nullptr);
    src.set_seed(42);
    setup(src);
    src.set_recording(true);
    for (int i = 0; i < 4; ++i) src.tick();

    // 1. Direct save_sim_state / load_sim_state version gate.
    std::vector<osc::u8> state_bytes = osc::sim::save_sim_state(src);
    REQUIRE(state_bytes.size() >= 12);
    REQUIRE(std::memcmp(state_bytes.data(), "OSCSIM01", 8) == 0);
    const osc::u32 current = read_u32_le(state_bytes, 8);
    REQUIRE(current >= 140u);

    std::vector<osc::u8> older_bytes = state_bytes;
    write_u32_le(older_bytes, 8, current - 1);

    LuaGuard gb;
    SimState target(gb.L, nullptr);
    target.set_seed(7);
    setup(target);
    const osc::u32 checksum_before = target.compute_sync_checksum();
    const size_t entities_before = target.entity_registry().count();
    const std::string err = osc::sim::load_sim_state(target, older_bytes);
    CHECK(err == "a sim snapshot of another version");
    CHECK(target.tick_count() == 0);
    CHECK(target.entity_registry().count() == entities_before);
    CHECK(target.compute_sync_checksum() == checksum_before);

    // 2. Wrapped inside a SavedGame with current SavedGame::kVersion and current build_id():
    // outer SavedGame deserialization and OSCSNAP1 hash pass, while load_sim_state rejects it.
    SavedGame save = osc::sim::save_game(src, "legacy-embedded");
    REQUIRE(save.version == SavedGame::kVersion);
    REQUIRE(save.build == osc::sim::build_id());
    REQUIRE(save.snapshot.size() > 16);

    const std::array<osc::u8, 8> sim_magic{'O', 'S', 'C', 'S', 'I', 'M', '0', '1'};
    const auto it =
        std::search(save.snapshot.begin(), save.snapshot.end(), sim_magic.begin(), sim_magic.end());
    REQUIRE(it != save.snapshot.end());
    const size_t sim_off = static_cast<size_t>(it - save.snapshot.begin());
    REQUIRE(sim_off + 12 <= save.snapshot.size() - sizeof(osc::u64));
    REQUIRE(read_u32_le(save.snapshot, sim_off + 8) == current);

    write_u32_le(save.snapshot, sim_off + 8, current - 1);
    const size_t body_len = save.snapshot.size() - sizeof(osc::u64);
    const osc::u64 new_hash = snapshot_hash(save.snapshot.data(), body_len);
    std::memcpy(save.snapshot.data() + body_len, &new_hash, sizeof new_hash);

    SavedGame loaded;
    REQUIRE(SavedGame::deserialize(save.serialize(), loaded) == SaveLoadError::None);
    CHECK(loaded.version == SavedGame::kVersion);
    CHECK(loaded.build == osc::sim::build_id());

    LuaGuard gc;
    SimState target2(gc.L, nullptr);
    target2.set_seed(save.game.seed);
    setup(target2);
    const osc::u32 checksum2_before = target2.compute_sync_checksum();
    const std::string snap_err = osc::sim::load_snapshot(target2, loaded.snapshot);
    CHECK(snap_err == "the sim's state: a sim snapshot of another version");
    CHECK(target2.tick_count() == 0);
    CHECK(target2.compute_sync_checksum() == checksum2_before);

    // 3. load_snapshot's own version gate.
    std::vector<osc::u8> old_heap = osc::sim::save_game(src, "old-heap").snapshot;
    REQUIRE(old_heap.size() > 16);
    write_u32_le(old_heap, 8, 1);
    const size_t old_body = old_heap.size() - sizeof(osc::u64);
    const osc::u64 old_hash = snapshot_hash(old_heap.data(), old_body);
    std::memcpy(old_heap.data() + old_body, &old_hash, sizeof old_hash);
    CHECK(osc::sim::load_snapshot(target2, old_heap) == "a sim snapshot of another version");
    CHECK(target2.tick_count() == 0);
    CHECK(target2.compute_sync_checksum() == checksum2_before);
}

TEST_CASE("Continued play after restoring a v140 save preserves active painted intel through "
          "movement, disable, and unit destruction",
          "[savegame][save][intel][fow]") {
    using osc::map::IntelLayer;

    const auto make_flat_terrain = [] {
        constexpr osc::u32 kMap = 256;
        std::vector<osc::u16> heights((kMap + 1) * (kMap + 1), 1024);
        osc::map::Heightmap hm(kMap, kMap, 1.0f / 128.0f, std::move(heights));
        return std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false);
    };

    const auto boot_intel_sim = [&](SimState& sim) {
        sim.set_seed(77);
        sim.set_terrain(make_flat_terrain());
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("explored");
        sim.set_victory_condition("sandbox");
        sim.build_intel_grids();

        auto scout = std::make_unique<Unit>();
        scout->set_army(0);
        scout->set_layer("Land");
        scout->set_motion_type("RULEUMT_Land");
        scout->set_max_speed(8.0f);
        scout->set_position({32.0f, 8.0f, 32.0f});
        scout->set_intel_radius("Vision", 20.0f);
        scout->enable_intel("Vision");
        scout->set_intel_radius("Radar", 36.0f);
        scout->enable_intel("Radar");
        const osc::sim::EntityId scout_id = sim.entity_registry().register_entity(std::move(scout));

        auto omni_tower = std::make_unique<Unit>();
        omni_tower->set_army(0);
        omni_tower->set_layer("Land");
        omni_tower->set_position({184.0f, 8.0f, 184.0f});
        omni_tower->set_intel_radius("Vision", 16.0f);
        omni_tower->enable_intel("Vision");
        omni_tower->set_intel_radius("Omni", 32.0f);
        omni_tower->enable_intel("Omni");
        const osc::sim::EntityId tower_id =
            sim.entity_registry().register_entity(std::move(omni_tower));

        auto enemy = std::make_unique<Unit>();
        enemy->set_army(1);
        enemy->set_layer("Land");
        enemy->set_position({210.0f, 8.0f, 48.0f});
        enemy->set_intel_radius("Vision", 18.0f);
        enemy->enable_intel("Vision");
        const osc::sim::EntityId enemy_id = sim.entity_registry().register_entity(std::move(enemy));

        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 77;
        sim.set_game_setup(game);
        return std::array<osc::sim::EntityId, 3>{scout_id, tower_id, enemy_id};
    };

    const auto assert_intel_equal = [](const SimState& a, const SimState& b) {
        REQUIRE(a.intel_grids() != nullptr);
        REQUIRE(b.intel_grids() != nullptr);
        REQUIRE(a.intel_grids()->armies() == b.intel_grids()->armies());
        for (osc::u32 army = 0; army < a.intel_grids()->armies(); ++army) {
            for (const IntelLayer layer :
                 {IntelLayer::Vision, IntelLayer::Water, IntelLayer::Radar, IntelLayer::Sonar,
                  IntelLayer::Omni, IntelLayer::RadarCounter, IntelLayer::SonarCounter,
                  IntelLayer::VisionCounter}) {
                REQUIRE(a.intel_grids()->grid(army, layer).cells() ==
                        b.intel_grids()->grid(army, layer).cells());
            }
        }
    };

    LuaGuard ga;
    SimState orig(ga.L, nullptr);
    const auto [scout_id, tower_id, enemy_id] = boot_intel_sim(orig);
    orig.set_recording(true);

    // Tick until per-unit painted_intel_ is active on all intel-bearing units.
    for (int i = 0; i < 4; ++i) orig.tick();

    const auto* orig_scout = dynamic_cast<const Unit*>(orig.entity_registry().find(scout_id));
    const auto* orig_tower = dynamic_cast<const Unit*>(orig.entity_registry().find(tower_id));
    REQUIRE(orig_scout != nullptr);
    REQUIRE(orig_tower != nullptr);
    REQUIRE(orig_scout->has_painted_intel());
    REQUIRE(orig_tower->has_painted_intel());
    REQUIRE(orig.intel_grids() != nullptr);
    CHECK(orig.intel_grids()->grid(0, IntelLayer::Vision).visible(32.0f, 32.0f));
    CHECK(orig.intel_grids()->grid(0, IntelLayer::Radar).visible(32.0f, 32.0f));
    CHECK(orig.intel_grids()->grid(0, IntelLayer::Omni).visible(184.0f, 184.0f));
    CHECK(orig.intel_grids()->grid(1, IntelLayer::Vision).visible(210.0f, 48.0f));
    CHECK_FALSE(orig.intel_grids()->grid(0, IntelLayer::Vision).visible(136.0f, 32.0f));

    // Round-trip through SavedGame (embedded v140 sim snapshot + Lua heap) AND direct state_io.
    const SavedGame save = osc::sim::save_game(orig, "intel-v140");
    SavedGame decoded;
    REQUIRE(SavedGame::deserialize(save.serialize(), decoded) == SaveLoadError::None);

    LuaGuard gb;
    SimState restored(gb.L, nullptr);
    boot_intel_sim(restored);
    const std::string load_err = osc::sim::load_snapshot(restored, decoded.snapshot);
    INFO(load_err);
    REQUIRE(load_err.empty());

    const auto* rest_scout = dynamic_cast<const Unit*>(restored.entity_registry().find(scout_id));
    const auto* rest_tower = dynamic_cast<const Unit*>(restored.entity_registry().find(tower_id));
    REQUIRE(rest_scout != nullptr);
    REQUIRE(rest_tower != nullptr);
    CHECK(rest_scout->has_painted_intel());
    CHECK(rest_tower->has_painted_intel());
    CHECK(restored.compute_sync_checksum() == orig.compute_sync_checksum());
    assert_intel_equal(orig, restored);

    // Also verify direct save_sim_state / load_sim_state restores active painted_intel_.
    {
        const std::vector<osc::u8> raw_v140 = osc::sim::save_sim_state(orig);
        LuaGuard gc;
        SimState direct(gc.L, nullptr);
        boot_intel_sim(direct);
        REQUIRE(osc::sim::load_sim_state(direct, raw_v140).empty());
        const auto* d_scout = dynamic_cast<const Unit*>(direct.entity_registry().find(scout_id));
        REQUIRE(d_scout != nullptr);
        CHECK(d_scout->has_painted_intel());
        CHECK(direct.compute_sync_checksum() == orig.compute_sync_checksum());
        assert_intel_equal(orig, direct);
    }

    // Continued play phase 1: move scout from (32, 32) to distant (136, 32) in both sims.
    const UnitCommand cmd = move_to(136.0f, 32.0f);
    orig.schedule_command(0, {scout_id}, cmd, true);
    restored.schedule_command(0, {scout_id}, cmd, true);
    for (int i = 0; i < 160; ++i) {
        orig.tick();
        restored.tick();
        REQUIRE(restored.compute_sync_checksum() == orig.compute_sync_checksum());
        if (i % 16 == 15) assert_intel_equal(orig, restored);
    }
    assert_intel_equal(orig, restored);

    // Scout reached (136, 32): old origin (32, 32) must be cleanly unpainted (0 leaked cells),
    // and new location (136, 32) must have active vision + radar.
    REQUIRE(rest_scout->position().x > 125.0f);
    CHECK_FALSE(restored.intel_grids()->grid(0, IntelLayer::Vision).visible(32.0f, 32.0f));
    CHECK_FALSE(restored.intel_grids()->grid(0, IntelLayer::Radar).visible(32.0f, 32.0f));
    CHECK(restored.intel_grids()->grid(0, IntelLayer::Vision).visible(136.0f, 32.0f));
    CHECK(restored.intel_grids()->grid(0, IntelLayer::Radar).visible(136.0f, 32.0f));

    // Continued play phase 2: disable Radar on the scout — Vision stays painted, Radar unpaints.
    auto* orig_scout_mut = dynamic_cast<Unit*>(orig.entity_registry().find(scout_id));
    auto* rest_scout_mut = dynamic_cast<Unit*>(restored.entity_registry().find(scout_id));
    REQUIRE(orig_scout_mut != nullptr);
    REQUIRE(rest_scout_mut != nullptr);
    orig_scout_mut->disable_intel("Radar");
    rest_scout_mut->disable_intel("Radar");
    for (int i = 0; i < 3; ++i) {
        orig.tick();
        restored.tick();
        REQUIRE(restored.compute_sync_checksum() == orig.compute_sync_checksum());
    }
    assert_intel_equal(orig, restored);
    CHECK(restored.intel_grids()->grid(0, IntelLayer::Vision).visible(136.0f, 32.0f));
    CHECK_FALSE(restored.intel_grids()->grid(0, IntelLayer::Radar).visible(136.0f, 32.0f));
    for (const osc::i8 c : restored.intel_grids()->grid(0, IntelLayer::Radar).cells()) {
        REQUIRE(c == 0);
    }

    // Continued play phase 3: destroy the omni/vision tower — its Vision and Omni fully unpaint.
    orig.entity_registry().unregister_entity(tower_id);
    restored.entity_registry().unregister_entity(tower_id);
    for (int i = 0; i < 3; ++i) {
        orig.tick();
        restored.tick();
        REQUIRE(restored.compute_sync_checksum() == orig.compute_sync_checksum());
    }
    assert_intel_equal(orig, restored);
    CHECK_FALSE(restored.intel_grids()->grid(0, IntelLayer::Vision).visible(184.0f, 184.0f));
    CHECK_FALSE(restored.intel_grids()->grid(0, IntelLayer::Omni).visible(184.0f, 184.0f));
    for (const osc::i8 c : restored.intel_grids()->grid(0, IntelLayer::Omni).cells()) {
        REQUIRE(c == 0);
    }
    // Army 1's untouched unit still retains its vision.
    CHECK(restored.entity_registry().find(enemy_id) != nullptr);
    CHECK(restored.intel_grids()->grid(1, IntelLayer::Vision).visible(210.0f, 48.0f));
}

namespace {

/// Where two saves first differ; -1: nowhere. (Catch2 would print them whole.)
std::ptrdiff_t differs_at(const std::vector<osc::u8>& a, const std::vector<osc::u8>& b) {
    const auto [at, other] = std::mismatch(a.begin(), a.end(), b.begin(), b.end());
    return at == a.end() && other == b.end() ? -1 : at - a.begin();
}

} // namespace

TEST_CASE("A save keeps what few entities have: a beam's setup, sounds, children, names",
          "[savegame][save]") {
    const auto boot = [](SimState& sim) {
        sim.set_seed(9);
        std::vector<osc::u16> heights(129 * 129, 1024);
        osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");
    };
    LuaGuard ga;
    SimState orig(ga.L, nullptr);
    boot(orig);
    const auto add = [&orig](float x) {
        auto u = std::make_unique<Unit>();
        u->set_army(0);
        u->set_position({x, 8.0f, 30.0f});
        Unit* const raw = u.get();
        orig.entity_registry().register_entity(std::move(u));
        return raw;
    };
    Unit* const dressed = add(20.0f);
    Unit* const plain = add(40.0f);
    Unit* const was_dressed = add(60.0f);
    dressed->set_custom_name("Old Faithful");
    dressed->set_strategic_underlay("icon_objective");
    dressed->set_beam_endpoint({1.0f, 2.0f, 3.0f});
    dressed->set_beam_launcher_id(plain->entity_id());
    dressed->beam_setup().length = 17.0f;
    dressed->set_ambient_sound("__ambient", "Units", "Hum", "Far");
    dressed->set_ambient_sound("__rumble", "Units", "Roll");
    dressed->add_child(plain->entity_id(), 4);
    dressed->add_child(was_dressed->entity_id(), 5);
    was_dressed->set_ambient_sound("__ambient", "Units", "Hum");
    was_dressed->set_ambient_sound("__ambient", {}, {}); // and silenced
    was_dressed->add_child(plain->entity_id(), 1);
    was_dressed->remove_child(plain->entity_id());

    const auto check = [&](const SimState& sim) {
        const auto* a = sim.entity_registry().find(dressed->entity_id());
        const auto* b = sim.entity_registry().find(plain->entity_id());
        const auto* c = sim.entity_registry().find(was_dressed->entity_id());
        REQUIRE((a && b && c));
        CHECK(a->custom_name() == "Old Faithful");
        CHECK(a->strategic_underlay() == "icon_objective");
        CHECK(a->beam_endpoint().y == 2.0f);
        CHECK(a->beam_launcher_id() == b->entity_id());
        CHECK(a->beam_setup().length == 17.0f);
        REQUIRE(a->ambient_sounds().size() == 2);
        REQUIRE(a->ambient_sound("__ambient"));
        CHECK(a->ambient_sound("__ambient")->cue == "Hum");
        CHECK(a->ambient_sound("__ambient")->lod_cutoff == "Far");
        CHECK(a->ambient_sound("__rumble")->bank == "Units");
        REQUIRE(a->children().size() == 2);
        CHECK(a->children()[0].entity_id == b->entity_id());
        CHECK(a->children()[1].bone == 5);
        for (const auto* bare : {b, c}) {
            CHECK(bare->custom_name().empty());
            CHECK(bare->ambient_sounds().empty());
            CHECK(bare->children().empty());
            CHECK_FALSE(bare->ambient_sound("__ambient"));
            CHECK_FALSE(bare->beam_launcher_id());
        }
    };
    check(orig);
    const std::vector<osc::u8> bytes = osc::sim::save_sim_state(orig);
    LuaGuard gb;
    SimState loaded(gb.L, nullptr);
    boot(loaded);
    REQUIRE(osc::sim::load_sim_state(loaded, bytes).empty());
    check(loaded);
    CHECK(differs_at(osc::sim::save_sim_state(loaded), bytes) == -1);
}

TEST_CASE("A save keeps the successor an upgrading structure hands its selection to",
          "[savegame][save]") {
    const auto boot = [](SimState& sim) {
        sim.set_seed(9);
        std::vector<osc::u16> heights(129 * 129, 1024);
        osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");
    };
    LuaGuard ga;
    SimState orig(ga.L, nullptr);
    boot(orig);
    std::vector<osc::sim::EntityId> ids;
    for (const float x : {20.0f, 40.0f}) {
        auto u = std::make_unique<Unit>();
        u->set_army(0);
        u->set_position({x, 8.0f, 30.0f});
        ids.push_back(orig.entity_registry().register_entity(std::move(u)));
    }
    static_cast<Unit*>(orig.entity_registry().find(ids[0]))->set_selection_inheritor(ids[1]);

    const std::vector<osc::u8> bytes = osc::sim::save_sim_state(orig);
    LuaGuard gb;
    SimState loaded(gb.L, nullptr);
    boot(loaded);
    REQUIRE(osc::sim::load_sim_state(loaded, bytes).empty());
    const auto* upgrading = static_cast<const Unit*>(loaded.entity_registry().find(ids[0]));
    const auto* next = static_cast<const Unit*>(loaded.entity_registry().find(ids[1]));
    REQUIRE((upgrading && next));
    CHECK(upgrading->selection_inheritor() == ids[1]);
    CHECK_FALSE(next->selection_inheritor());
}

TEST_CASE("What an army remembers of a blip outlives a new army's coming, and a save",
          "[savegame][save][fow]") {
    const auto boot = [](SimState& sim) {
        sim.set_seed(9);
        std::vector<osc::u16> heights(129 * 129, 1024);
        osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("explored");
        sim.set_victory_condition("sandbox");
        sim.build_intel_grids();
    };
    LuaGuard ga;
    SimState orig(ga.L, nullptr);
    boot(orig);
    auto scout = std::make_unique<Unit>();
    scout->set_army(0);
    scout->set_layer("Land");
    scout->set_position({30.0f, 8.0f, 30.0f});
    scout->set_intel_radius("Vision", 20.0f);
    scout->enable_intel("Vision");
    orig.entity_registry().register_entity(std::move(scout));
    auto tower = std::make_unique<Unit>();
    tower->set_army(1);
    tower->set_layer("Land");
    tower->set_position({36.0f, 8.0f, 30.0f});
    tower->add_category("VISIBLETORECON");
    const osc::sim::EntityId tower_id = orig.entity_registry().register_entity(std::move(tower));
    const auto blip_of_tower = [tower_id](const SimState& sim, osc::u32 army) {
        return sim.blip_of(static_cast<const Unit&>(*sim.entity_registry().find(tower_id)), army);
    };
    for (int i = 0; i < 12; ++i) orig.tick();
    const osc::sim::ReconBlip* seen = blip_of_tower(orig, 0);
    REQUIRE(seen);
    CHECK(seen->position.x == 36.0f);
    CHECK(seen->army == 1);

    const std::vector<osc::u8> bytes = osc::sim::save_sim_state(orig);
    LuaGuard gb;
    SimState loaded(gb.L, nullptr);
    boot(loaded);
    REQUIRE(osc::sim::load_sim_state(loaded, bytes).empty());
    CHECK(differs_at(osc::sim::save_sim_state(loaded), bytes) == -1);

    orig.add_army("ARMY_3", "ARMY_3");
    for (SimState* sim : {&orig, &loaded}) {
        seen = blip_of_tower(*sim, 0);
        REQUIRE(seen);
        CHECK(seen->position.x == 36.0f);
        CHECK(seen->army == 1);
        CHECK(blip_of_tower(*sim, 900) == nullptr); // no such army
    }
    CHECK(blip_of_tower(orig, 2) == nullptr); // the new one has seen nothing
}

namespace {

/// A UI state bound to `sim`, as the player of its first army holds it.
struct PlayerUi {
    osc::lua::LuaState ui;

    PlayerUi(SimState& sim, lua_State* sim_lua) {
        osc::lua::register_moho_bindings(ui, sim);
        osc::lua::set_focus_army(sim_lua, ui.raw(), 0);
    }

    void run(const std::string& code) {
        auto r = ui.do_string(code);
        INFO((r.ok() ? std::string() : r.error().message));
        REQUIRE(r.ok());
    }
};

std::string lua_id(osc::sim::EntityId id) {
    return std::to_string(id.moho());
}

} // namespace

TEST_CASE("A save carries the selection sets of the units still in the game, by unit then name",
          "[savegame][lua]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    const std::vector<osc::sim::EntityId> ids = setup(sim);
    auto gone = std::make_unique<Unit>();
    gone->set_army(0);
    const osc::sim::EntityId gone_id = sim.entity_registry().register_entity(std::move(gone));
    PlayerUi player(sim, g.L);
    osc::lua::push_units_for_ui(player.ui.raw(), {ids[2], ids[0], gone_id});
    lua_setglobal(player.ui.raw(), "units");
    player.run(R"(
        units[1]:AddSelectionSet('1')
        units[2]:AddSelectionSet('abc')
        units[2]:AddSelectionSet('1')
        units[2]:AddSelectionSet('2')
        units[2]:RemoveSelectionSet('2')
        units[3]:AddSelectionSet('1')
    )");
    sim.entity_registry().unregister_entity(gone_id);

    SavedGame save = sample_save();
    save.selection_sets = osc::lua::selection_sets(player.ui.raw())->saved(sim.entity_registry());
    const osc::sim::SelectionSetLabels expected = {{ids[0], "1"}, {ids[0], "abc"}, {ids[2], "1"}};
    CHECK(save.selection_sets == expected);
    SavedGame out;
    REQUIRE(SavedGame::deserialize(save.serialize(), out) == SaveLoadError::None);
    CHECK(out.selection_sets == expected);
}

TEST_CASE("A loaded game's selection sets go back on its units and to selection.lua, as Moho's "
          "ApplyPendingSaveData",
          "[savegame][lua]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    const std::vector<osc::sim::EntityId> ids = setup(sim);
    const osc::sim::SelectionSetLabels labels = {
        {ids[0], "1"}, {ids[0], "abc"}, {ids[2], "1"}, {osc::sim::EntityId::of(900, 1), "3"}};
    PlayerUi player(sim, g.L);
    lua_State* L = player.ui.raw();
    const bool faf = GENERATE(false, true);
    CAPTURE(faf);
    player.run(std::string(faf ? "selection = {}" : R"(
        selection = {}
        function selection.ResetSelectionSets(sets)
            reset = sets
        end
    )") + R"(
        function import(path)
            if path == '/lua/ui/game/selection.lua' then
                return selection
            end
        end
    )");
    osc::lua::restore_selection_sets(L, labels);
    lua_pushstring(L, "first");
    lua_pushstring(L, lua_id(ids[0]).c_str());
    lua_rawset(L, LUA_GLOBALSINDEX);
    lua_pushstring(L, "third");
    lua_pushstring(L, lua_id(ids[2]).c_str());
    lua_rawset(L, LUA_GLOBALSINDEX);
    player.run(R"(
        local function expect(what, got, want)
            if got ~= want then
                error(what .. ': ' .. tostring(got) .. ', ' .. tostring(want) .. ' expected')
            end
        end
        local function ids(units)
            local out = {}
            for _, u in units do
                table.insert(out, u:GetEntityId())
            end
            return table.concat(out, ',')
        end
        if reset then
            expect('set 1', ids(reset['1']), first .. ',' .. third)
            expect('set abc', ids(reset['abc']), first)
            expect('set 3', reset['3'], nil)
            units = reset['abc']
        end
    )");
    if (faf) {
        osc::lua::push_units_for_ui(L, {ids[0]});
        lua_setglobal(L, "units");
    }
    player.run("assert(table.concat(units[1]:GetSelectionSets(), ',') == '1,abc')");
}
