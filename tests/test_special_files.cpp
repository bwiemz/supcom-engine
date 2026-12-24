// FA's special files (M199b): replays and saved games, one folder per
// profile, as retail's file picker and replay dialog use them.

#include <catch2/catch_test_macros.hpp>

#include "core/game_state.hpp"
#include "lua/lua_state.hpp"
#include "lua/network_saves.hpp"
#include "lua/special_files.hpp"
#include "sim/build_info.hpp"
#include "sim/lua_bytes.hpp"
#include "sim/lua_sim.hpp"
#include "sim/saved_game.hpp"
#include "sim/replay.hpp"
#include "sim/sim_state.hpp"

extern "C" {
#include <lua.h>
}

#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>

#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#endif

namespace fs = std::filesystem;
using osc::lua::SpecialFiles;

namespace {

/// A fresh folder, removed afterwards.
struct TempDir {
    fs::path path;
    TempDir() {
        std::random_device rd;
        path = fs::temp_directory_path() / ("osc-special-files-" + std::to_string(rd()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void touch(const fs::path& path) {
    fs::create_directories(path.parent_path());
    std::ofstream(path) << "x";
}

osc::sim::Replay playable_replay() {
    osc::sim::Replay r;
    r.has_setup = true;
    r.setup.scenario = "/maps/SCMP_009/SCMP_009_scenario.lua";
    r.final_beat = 10;
    return r;
}

/// Run Lua; the error message, or empty.
std::string run(osc::lua::LuaState& lua, const char* code) {
    auto r = lua.do_string(code);
    return r ? std::string() : r.error().message;
}

} // namespace

TEST_CASE("Special files live per profile, with our own extension", "[specialfiles]") {
    TempDir dir;
    SpecialFiles files(dir.path);
    const auto* replay = SpecialFiles::find_type("Replay");
    REQUIRE(replay);
    CHECK(SpecialFiles::find_type("SaveGame"));
    CHECK_FALSE(SpecialFiles::find_type("Screenshot"));

    CHECK(files.path(*replay, "Player", "LastGame") ==
          dir.path / "replays" / "Player" / "LastGame.oscreplay");
    // No name reaches outside the folder, whoever passes it (a script, or a
    // profile name stored in the preferences).
    for (const char* bad : {"", ".", "..", "a/b", "a\\b", "C:", "/etc/cron.d"}) {
        CHECK(files.path(*replay, bad, "LastGame").empty());
        CHECK(files.path(*replay, "Player", bad).empty());
    }

    touch(files.path(*replay, "Player", "b"));
    touch(files.path(*replay, "Player", "a"));
    touch(files.path(*replay, "Other", "c"));
    touch(dir.path / "replays" / "Player" / "fa.SCFAReplay");  // FA's own: not ours
    touch(dir.path / "replays" / "FAOnly" / "old.SCFAReplay"); // no profile of ours
    const auto listed = files.list(*replay);
    REQUIRE(listed.size() == 2);
    CHECK(listed.at("Player") == std::vector<std::string>{"a", "b"});
    CHECK(listed.at("Other") == std::vector<std::string>{"c"});
}

TEST_CASE("A campaign's saves sit with the others, under their own extension",
          "[specialfiles][savegame]") {
    TempDir dir;
    SpecialFiles files(dir.path);
    const auto* campaign = SpecialFiles::find_type("CampaignSave");
    const auto* skirmish = SpecialFiles::find_type("SaveGame");
    REQUIRE(campaign);
    REQUIRE(skirmish);
    CHECK(files.path(*campaign, "Player", "op1") ==
          dir.path / "savegames" / "Player" / "op1.osccampaignsave");
    // Each type lists its own files from the shared folder.
    touch(files.path(*campaign, "Player", "op1"));
    touch(files.path(*skirmish, "Player", "skirmish"));
    CHECK(files.list(*campaign).at("Player") == std::vector<std::string>{"op1"});
    CHECK(files.list(*skirmish).at("Player") == std::vector<std::string>{"skirmish"});
    CHECK(files.holds(*campaign, files.path(*campaign, "Player", "op1")));
    CHECK_FALSE(files.holds(*skirmish, files.path(*campaign, "Player", "op1")));
}

TEST_CASE("The special-file globals, as retail's file picker uses them", "[specialfiles]") {
    TempDir dir;
    SpecialFiles files(dir.path);
    osc::lua::LuaState lua;
    osc::lua::register_special_file_bindings(lua, &files);
    const auto* type = SpecialFiles::find_type("Replay");
    touch(files.path(*type, "Player", "match"));

    CHECK(run(lua, R"(
        local data = GetSpecialFiles('Replay')
        if data.extension ~= 'oscreplay' then error('extension ' .. data.extension) end
        if string.sub(data.directory, -1) ~= '/' then error('no trailing slash') end
        local names = data.files.Player
        if not names or names[1] ~= 'match' then error('Player files not listed') end
        -- the file picker's own fspec
        local fspec = data.directory .. 'Player/' .. names[1] .. '.' .. data.extension
        if fspec ~= GetSpecialFilePath('Player', 'match', 'Replay') then
            error(fspec .. ' vs ' .. GetSpecialFilePath('Player', 'match', 'Replay'))
        end
        local info = GetSpecialFileInfo('Player', 'match', 'Replay')
        if not info or not info.TimeStamp or not info.WriteTime.year then error('no info') end
        if GetSpecialFileInfo('Player', 'missing', 'Replay') then error('info for no file') end
        -- names are one path component: no climbing out of the folder
        if GetSpecialFilePath('..', 'x', 'Replay') ~= '' then error('.. accepted') end
        if GetSpecialFilePath('Player', 'a/b', 'Replay') ~= '' then error('/ accepted') end
        RemoveSpecialFile('Player', 'match', 'Replay')
        if GetSpecialFileInfo('Player', 'match', 'Replay') then error('not removed') end
    )")
              .empty());
    CHECK_FALSE(run(lua, "GetSpecialFiles('Screenshot')").empty()); // unknown type
}

TEST_CASE("RemoveProfileDirectories takes a profile's replays and saves", "[specialfiles]") {
    TempDir dir;
    SpecialFiles files(dir.path);
    osc::lua::LuaState lua;
    osc::lua::register_special_file_bindings(lua, &files);
    const auto* replay = SpecialFiles::find_type("Replay");
    const auto* save = SpecialFiles::find_type("SaveGame");
    touch(files.path(*replay, "Gone", "match"));
    touch(files.path(*save, "Gone", "quick"));
    touch(files.path(*replay, "Kept", "match"));
    touch(dir.path / "savegames" / "Other" / "fa.SCFASave");
    const fs::path fa_own = dir.path / "replays" / "Other" / "fa.SCFAReplay";
    touch(fa_own);
    touch(files.path(*replay, "Other", "ours"));

    CHECK(run(lua, "RemoveProfileDirectories('Gone') RemoveProfileDirectories('Other') "
                   "RemoveProfileDirectories('..')")
              .empty());
    CHECK_FALSE(fs::exists(dir.path / "replays" / "Gone"));
    CHECK_FALSE(fs::exists(dir.path / "savegames" / "Gone"));
    CHECK(fs::exists(files.path(*replay, "Kept", "match")));
    CHECK(fs::exists(fa_own));
    CHECK(fs::exists(dir.path / "savegames" / "Other" / "fa.SCFASave"));
    CHECK_FALSE(fs::exists(files.path(*replay, "Other", "ours")));
}

TEST_CASE("LaunchReplaySession asks the game loop to play a replay", "[specialfiles][replay]") {
    TempDir dir;
    SpecialFiles files(dir.path);
    osc::lua::LuaState lua;
    osc::lua::register_special_file_bindings(lua, &files);
    const fs::path good = dir.path / "good.oscreplay";
    REQUIRE(osc::lua::write_replay_file(playable_replay(), good));
    osc::sim::Replay no_setup = playable_replay();
    no_setup.has_setup = false; // can't start a game
    const fs::path bare = dir.path / "bare.oscreplay";
    REQUIRE(osc::lua::write_replay_file(no_setup, bare));
    touch(dir.path / "junk.oscreplay");

    lua_State* L = lua.raw();
    for (const auto& refused : {dir.path / "junk.oscreplay", bare, dir.path / "none"}) {
        lua_pushstring(L, "__f");
        lua_pushstring(L, refused.string().c_str());
        lua_rawset(L, LUA_GLOBALSINDEX);
        CHECK(run(lua, "if LaunchReplaySession(__f) then error('launched') end").empty());
    }
    lua_pushstring(L, "__osc_launch_requested");
    lua_rawget(L, LUA_REGISTRYINDEX);
    CHECK(lua_isnil(L, -1));
    lua_pop(L, 1);

    lua_pushstring(L, "__f");
    lua_pushstring(L, good.string().c_str());
    lua_rawset(L, LUA_GLOBALSINDEX);
    CHECK(run(lua, "if LaunchReplaySession(__f) ~= true then error('refused') end").empty());
    lua_pushstring(L, "__osc_launch_requested");
    lua_rawget(L, LUA_REGISTRYINDEX);
    CHECK(lua_toboolean(L, -1));
    lua_pushstring(L, "__osc_launch_scenario");
    lua_rawget(L, LUA_REGISTRYINDEX);
    CHECK(std::string(lua_tostring(L, -1)) == "/maps/SCMP_009/SCMP_009_scenario.lua");
    lua_pushstring(L, "__osc_launch_replay");
    lua_rawget(L, LUA_REGISTRYINDEX);
    CHECK(std::string(lua_tostring(L, -1)) == good.string());
    lua_pop(L, 3);
}

TEST_CASE("Replay files round-trip, and one without a setup is refused", "[specialfiles][replay]") {
    TempDir dir;
    const fs::path path = dir.path / "deep" / "folder" / "r.oscreplay"; // folders made
    REQUIRE(osc::lua::write_replay_file(playable_replay(), path));
    const auto back = osc::lua::read_replay_file(path);
    REQUIRE(back);
    CHECK(back->setup.scenario == "/maps/SCMP_009/SCMP_009_scenario.lua");
    CHECK(back->final_beat == 10);

    osc::sim::Replay no_setup;
    REQUIRE(osc::lua::write_replay_file(no_setup, dir.path / "old.oscreplay"));
    CHECK_FALSE(osc::lua::read_replay_file(dir.path / "old.oscreplay"));
}

#ifndef _WIN32
namespace {

struct FileSizeLimit {
    rlimit was{};
    void (*handler)(int) = SIG_DFL;
    explicit FileSizeLimit(rlim_t bytes) {
        REQUIRE(getrlimit(RLIMIT_FSIZE, &was) == 0);
        handler = std::signal(SIGXFSZ, SIG_IGN);
        rlimit now = was;
        now.rlim_cur = bytes;
        REQUIRE(setrlimit(RLIMIT_FSIZE, &now) == 0);
    }
    ~FileSizeLimit() {
        setrlimit(RLIMIT_FSIZE, &was);
        std::signal(SIGXFSZ, handler);
    }
    FileSizeLimit(const FileSizeLimit&) = delete;
    FileSizeLimit& operator=(const FileSizeLimit&) = delete;
};

} // namespace

TEST_CASE("A replay cut short as it is written leaves the one before it whole",
          "[specialfiles][replay]") {
    TempDir dir;
    const fs::path path = dir.path / "LastGame.oscreplay";
    REQUIRE(osc::lua::write_replay_file(playable_replay(), path));

    osc::sim::Replay longer = playable_replay();
    longer.final_beat = 50000;
    longer.checksum_from = 1;
    longer.checksums.assign(50000, 0x12345678u);
    const size_t size = longer.serialize().size();
    REQUIRE(size > 8192);
    bool written = true;
    {
        const FileSizeLimit limit(size / 2);
        written = osc::lua::write_replay_file(longer, path);
    }
    CHECK_FALSE(written);
    const auto kept = osc::lua::read_replay_file(path);
    REQUIRE(kept);
    CHECK(kept->final_beat == 10);
    CHECK(std::distance(fs::directory_iterator(dir.path), fs::directory_iterator()) == 1);

    REQUIRE(osc::lua::write_replay_file(longer, path));
    CHECK(osc::lua::read_replay_file(path)->final_beat == 50000);
}
#endif

TEST_CASE("A snapshot is restored only by the installation and binary that took it",
          "[specialfiles][savegame]") {
    TempDir dir, elsewhere;
    osc::core::Sha256Digest this_binary{}, other_binary{};
    this_binary.fill(1);
    other_binary.fill(2);
    const SpecialFiles here(dir.path, this_binary);
    // Another build of the same build id (a dirty build, Debug for Release)
    // in the same installation, sharing its key
    const SpecialFiles rebuilt(dir.path, other_binary);
    const SpecialFiles other_installation(elsewhere.path, this_binary);
    const SpecialFiles unknown(dir.path, std::nullopt);

    osc::sim::SavedGame save;
    save.snapshot = {1, 2, 3, 4};
    REQUIRE(here.sign_snapshot(save));
    std::string why;
    CHECK(here.trusts_snapshot(save, why));
    // Through the file
    osc::sim::SavedGame loaded;
    save.game = playable_replay();
    save.beat = save.game.final_beat;
    save.build = osc::sim::build_id();
    REQUIRE(osc::sim::SavedGame::deserialize(save.serialize(), loaded) ==
            osc::sim::SaveLoadError::None);
    CHECK(here.trusts_snapshot(loaded, why));

    CHECK_FALSE(rebuilt.trusts_snapshot(loaded, why));
    CHECK(why == "its snapshot was taken by another binary of this build");
    CHECK_FALSE(other_installation.trusts_snapshot(loaded, why));
    CHECK(why == "its snapshot isn't this installation's");
    CHECK_FALSE(unknown.trusts_snapshot(loaded, why));

    // Naming the other binary breaks the signature, which covers it
    osc::sim::SavedGame relabelled = loaded;
    relabelled.snapshot_binary = other_binary;
    CHECK_FALSE(rebuilt.trusts_snapshot(relabelled, why));
    CHECK(why == "its snapshot isn't this installation's");

    // Nothing to sign without the binary's identity or a snapshot
    osc::sim::SavedGame unsigned_save;
    unsigned_save.snapshot = {1, 2, 3, 4};
    CHECK_FALSE(unknown.sign_snapshot(unsigned_save));
    osc::sim::SavedGame empty;
    CHECK_FALSE(here.sign_snapshot(empty));
    CHECK_FALSE(here.trusts_snapshot(empty, why));
}

TEST_CASE("The running binary knows itself", "[specialfiles][savegame]") {
    const auto identity = SpecialFiles::running_binary();
    REQUIRE(identity.has_value()); // a build id, else the file's digest
    CHECK(SpecialFiles::running_binary() == identity);
    CHECK(*identity != osc::core::Sha256Digest{});
}

TEST_CASE("A saved network game is found as a lobby resuming it asks (OE-128)",
          "[specialfiles][savegame]") {
    TempDir dir;
    SpecialFiles files(dir.path);
    osc::lua::LuaState lua;
    osc::lua::register_special_file_bindings(lua, &files);
    lua_State* L = lua.raw();

    osc::sim::SavedGame save;
    save.name = "evening";
    save.build = osc::sim::build_id();
    save.game = playable_replay();
    save.game.final_beat = 1200;
    save.beat = save.game.final_beat;
    // A player with no profile chosen keeps them under "multiplayer"
    const fs::path path = osc::lua::network_save_path(L, "evening");
    CHECK(path == files.path(*SpecialFiles::find_type("SaveGame"), "multiplayer", "evening"));
    REQUIRE(osc::lua::write_saved_game(save, path));

    // The resume's check: this save, from that tick
    osc::sim::SavedGame found;
    CHECK(osc::lua::check_network_save(L, "evening", 1200, found).empty());
    CHECK(found.name == "evening");
    CHECK_FALSE(osc::lua::check_network_save(L, "evening", 1300, found).empty());
    CHECK_FALSE(osc::lua::check_network_save(L, "missing", 1200, found).empty());
    CHECK_FALSE(osc::lua::check_network_save(L, "../evening", 1200, found).empty());
}

TEST_CASE("InternalSaveGame raises with no session", "[specialfiles][savegame]") {
    // Moho's cfunc_InternalSaveGameL raises "No session to save!" with no sim
    // driver; the callback goes only into the save it queues.
    TempDir dir;
    SpecialFiles files(dir.path);
    osc::lua::LuaState lua;
    osc::lua::register_special_file_bindings(lua, &files);
    lua_State* L = lua.raw();
    const fs::path file = files.path(*SpecialFiles::find_type("SaveGame"), "Player", "probe");
    const std::string refused = "called = false\n"
                                "local ok, err = pcall(InternalSaveGame, '" +
                                file.generic_string() +
                                "', 'probe', function() called = true end)\n"
                                "assert(not ok, 'it answered')\n"
                                "assert(string.find(err, 'No session to save!', 1, true), err)\n"
                                "assert(not called, 'it called back')\n";

    // No game: the front end.
    CHECK(run(lua, refused.c_str()).empty());

    // A sim, but no session yet: a --map game's userInit.lua runs before it.
    osc::sim::SimState sim(L, nullptr);
    sim.set_recording(true);
    osc::sim::set_sim(L, &sim);
    CHECK(run(lua, refused.c_str()).empty());
    CHECK_FALSE(fs::exists(file));

    // In a game, the callback has the outcome: here a refusal of its own.
    osc::GameStateManager game_state;
    game_state.transition_to(osc::GameState::GAME, nullptr);
    lua_pushstring(L, "__osc_game_state_mgr");
    lua_pushlightuserdata(L, &game_state);
    lua_rawset(L, LUA_REGISTRYINDEX);
    const std::string outside = "local result\n"
                                "InternalSaveGame('" +
                                (dir.path / "outside.oscsave").generic_string() +
                                "', 'probe', function(worked, errmsg)\n"
                                "    result = {worked = worked, errmsg = errmsg}\n"
                                "end)\n"
                                "assert(result, 'no callback')\n"
                                "assert(result.worked == false, 'saved')\n"
                                "assert(result.errmsg == 'Games are saved only in the savegames "
                                "folder.', result.errmsg)\n";
    CHECK(run(lua, outside.c_str()).empty());
}

TEST_CASE("Other players' saves replace only this game's own (OE-128)",
          "[specialfiles][savegame]") {
    TempDir dir;
    const fs::path folder = dir.path;
    const auto write = [](const fs::path& path, const std::string& text) {
        std::ofstream(path, std::ios::binary) << text;
    };
    const auto read = [](const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    const fs::path evening = folder / "evening.save";
    osc::lua::NetworkSaves saves;
    saves.begin_game({});
    // A save as `path`, which another player asked for on `tick`
    const auto remote = [&](const fs::path& path, osc::u32 tick) {
        const std::string why = saves.make_way(path, false, tick);
        if (why.empty()) {
            write(path, "tick " + std::to_string(tick));
            saves.wrote(path, false, tick);
        }
        return why.empty();
    };

    // Last week's game has the name: it is kept under another
    write(evening, "last week's");
    write(folder / "evening (1).save", "older still");
    REQUIRE(remote(evening, 500));
    CHECK(read(evening) == "tick 500");
    CHECK(read(folder / "evening (1).save") == "older still");
    CHECK(read(folder / "evening (2).save") == "last week's");

    // This game's own is replaced, as often as the players save
    CHECK_FALSE(remote(evening, 599)); // not at every moment
    CHECK(read(evening) == "tick 500");
    for (osc::u32 tick = 600; tick <= 3000; tick += 100) CHECK(remote(evening, tick));
    CHECK(read(evening) == "tick 3000");
    CHECK_FALSE(fs::exists(folder / "evening (3).save"));

    // So many files, and no more
    osc::u32 tick = 3000;
    for (size_t n = 1; n < osc::lua::NetworkSaves::kMaxRemoteFiles; ++n)
        CHECK(remote(folder / ("save" + std::to_string(n) + ".save"), tick += 100));
    CHECK_FALSE(remote(folder / "one more.save", tick += 100));
    CHECK(remote(evening, tick += 100));

    // This player's own requests go where they say
    const fs::path mine = folder / "mine.save";
    write(mine, "mine");
    CHECK(saves.make_way(mine, true, tick).empty());
    CHECK(read(mine) == "mine");

    // The next game: it may replace the save it resumed, from its first tick
    saves.begin_game(evening);
    REQUIRE(remote(evening, 10));
    CHECK(read(evening) == "tick 10");
    CHECK_FALSE(fs::exists(folder / "evening (3).save"));
    REQUIRE(remote(mine, 200)); // not this game's
    CHECK(read(folder / "mine (1).save") == "mine");
}
