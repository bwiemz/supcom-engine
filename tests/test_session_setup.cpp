#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "app/support.hpp"
#include "core/front_end_data.hpp"
#include "core/preferences.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/session_manager.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/manipulator.hpp"
#include "sim/replay.hpp"
#include "sim/saved_game.hpp"
#include "sim/shield.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "ui/ui_control.hpp"
#include "vfs/virtual_file_system.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace {

struct LaunchWorld {
    osc::lua::LuaState ui;
    osc::sim::SimState front_end{ui.raw(), nullptr};
    osc::ui::UIControlRegistry registry;
    osc::FrontEndData front_end_data;
    osc::core::Preferences prefs;

    explicit LaunchWorld(bool facilities) {
        osc::lua::register_moho_bindings(ui, front_end);
        osc::lua::register_ui_bindings(ui, registry);
        lua_State* L = ui.raw();
        lua_pushstring(L, "__osc_front_end_data");
        lua_pushlightuserdata(L, &front_end_data);
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_pushstring(L, "__osc_preferences");
        lua_pushlightuserdata(L, &prefs);
        lua_rawset(L, LUA_REGISTRYINDEX);
        prefs.set_bool("debug.enable_debug_facilities", facilities);
    }

    osc::sim::GameSetup setup(const osc::sim::Replay* replay = nullptr) {
        return osc::app::launch_setup(ui.raw(), replay, "/maps/x/x_scenario.lua", 1);
    }
    osc::sim::GameSetup campaign(const std::string& option) {
        REQUIRE(ui.do_string("LaunchSinglePlayerSession({teamInfo = {{Human = true}},"
                             " scenarioInfo = {file = '/maps/x/x_scenario.lua',"
                             "  Options = {CheatsEnabled = '" +
                             option + "'}}})")
                    .ok());
        return setup();
    }
    osc::sim::GameSetup skirmish(const std::string& option) {
        REQUIRE(ui.do_string("comm = setmetatable({}, {__index = moho.lobby_methods})"
                             " comm.__index = comm"
                             " InternalCreateLobby(comm, 'None', 0, 8, 'Solo', nil, nil)"
                             ":LaunchGame({PlayerOptions = {{Human = true}}, GameOptions = {"
                             "  ScenarioFile = '/maps/x/x_scenario.lua', CheatsEnabled = '" +
                             option + "'}})")
                    .ok());
        return setup();
    }
};

struct LaunchedGame {
    osc::lua::LuaState lua;
    osc::sim::SimState sim{lua.raw(), nullptr};

    explicit LaunchedGame(const osc::sim::GameSetup& setup) {
        sim.add_army("ARMY_1", "ARMY_1");
        REQUIRE(lua.do_string("ScenarioInfo = {}").ok());
        osc::lua::ScenarioMetadata meta;
        meta.armies = {"ARMY_1"};
        osc::lua::SessionManager session;
        session.configure(setup);
        REQUIRE(session.start_session(lua, osc::vfs::VirtualFileSystem{}, sim, meta).ok());
        sim.set_game_setup(setup);
        sim.set_recording(true);
    }

    bool option_is(const std::string& value) {
        return lua
            .do_string("for key in ScenarioInfo.Options do"
                       " assert(not string.find(key, '__osc')) end"
                       " assert(ScenarioInfo.Options.CheatsEnabled == '" +
                       value + "')")
            .ok();
    }
};

} // namespace

TEST_CASE("LaunchSinglePlayerSession accepts GameOptions ScenarioFile", "[launch][lua]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::ui::UIControlRegistry ui_registry;
    osc::FrontEndData front_end_data;

    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_ui_bindings(lua, ui_registry);

    lua_State* L = lua.raw();
    lua_pushstring(L, "__osc_front_end_data");
    lua_pushlightuserdata(L, &front_end_data);
    lua_rawset(L, LUA_REGISTRYINDEX);

    auto result = lua.do_string(R"(
        LaunchSinglePlayerSession({
            GameOptions = {
                ScenarioFile = '/maps/the_pass/the_pass_scenario.lua',
            },
            PlayerOptions = {
                [1] = { Human = true, Faction = 1, Team = 1, StartSpot = 1 },
            },
        })
    )");
    REQUIRE(result.ok());

    lua_pushstring(L, "__osc_launch_requested");
    lua_rawget(L, LUA_REGISTRYINDEX);
    bool launch_requested = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);

    lua_pushstring(L, "__osc_launch_scenario");
    lua_rawget(L, LUA_REGISTRYINDEX);
    std::string scenario = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);

    REQUIRE(launch_requested);
    REQUIRE(scenario == "/maps/the_pass/the_pass_scenario.lua");

    front_end_data.clear();
}

TEST_CASE("A single-player launch cheats by the debug preference, a lobby's by its option",
          "[launch][cheat]") {
    const bool facilities = GENERATE(false, true);
    const std::string option = GENERATE("false", "true");
    CAPTURE(facilities, option);
    LaunchWorld front_end(facilities);

    LaunchedGame campaign(front_end.campaign(option));
    CHECK(campaign.sim.cheats_option() == facilities);
    CHECK(campaign.option_is(option));

    LaunchedGame skirmish(front_end.skirmish(option));
    CHECK(skirmish.sim.cheats_option() == (option == "true"));
    CHECK(skirmish.option_is(option));
}

TEST_CASE("A game with no options takes the right to cheat it is given", "[launch][cheat]") {
    osc::sim::GameSetup command_line;
    osc::sim::set_cheats_allowed(command_line.options, false);
    CHECK_FALSE(command_line.options.configured);
    osc::sim::set_cheats_allowed(command_line.options, true);
    LaunchedGame game(command_line);
    CHECK(game.sim.cheats_option());
    CHECK(game.option_is("false"));
}

TEST_CASE("A recording and a save hold the right to cheat their game ran with",
          "[launch][cheat][replay]") {
    const bool facilities = GENERATE(false, true);
    CAPTURE(facilities);
    const std::string option = facilities ? "false" : "true";
    LaunchedGame played(LaunchWorld(facilities).campaign(option));
    REQUIRE(played.sim.cheats_option() == facilities);

    osc::sim::Replay replay;
    REQUIRE(osc::sim::Replay::deserialize(played.sim.recorded_replay().serialize(), replay));
    LaunchWorld watcher(!facilities);
    LaunchedGame watched(watcher.setup(&replay));
    CHECK(watched.sim.cheats_option() == facilities);
    CHECK(watched.option_is(option));

    osc::sim::SavedGame save;
    REQUIRE(
        osc::sim::SavedGame::deserialize(osc::sim::save_game(played.sim, "save", false).serialize(),
                                         save) == osc::sim::SaveLoadError::None);
    LaunchedGame loaded(watcher.setup(&save.game));
    loaded.sim.adopt_history(save.game);
    CHECK(loaded.sim.cheats_option() == facilities);
    CHECK(LaunchedGame(watcher.setup(&loaded.sim.recorded_replay())).sim.cheats_option() ==
          facilities);
}

TEST_CASE("A recording without the reserved option plays by its CheatsEnabled option",
          "[launch][cheat][replay]") {
    const bool facilities = GENERATE(false, true);
    const std::string option = GENERATE("false", "true");
    CAPTURE(facilities, option);
    osc::sim::Replay recorded;
    recorded.has_setup = true;
    recorded.setup.scenario = "/maps/x/x_scenario.lua";
    recorded.setup.options.configured = true;
    recorded.setup.options.set_string("CheatsEnabled", option);
    osc::sim::Replay replay;
    REQUIRE(osc::sim::Replay::deserialize(recorded.serialize(), replay));
    LaunchedGame watched(LaunchWorld(facilities).setup(&replay));
    CHECK(watched.sim.cheats_option() == (option == "true"));
    CHECK(watched.option_is(option));
}

TEST_CASE("SessionManager slot configs override AI and setup defaults", "[session][config]") {
    osc::lua::SessionManager mgr;

    std::vector<osc::lua::ArmySlotConfig> slots(2);
    slots[0].configured = true;
    slots[0].human = true;
    slots[0].faction = 3;
    slots[0].team = 2;
    slots[0].start_spot = 4;
    slots[0].player_color = 6;
    slots[0].army_color = 7;

    slots[1].configured = true;
    slots[1].human = false;
    slots[1].faction = 2;
    slots[1].team = 2;
    slots[1].start_spot = 1;
    slots[1].ai_personality = "rushcheat";

    mgr.set_army_slot_configs(slots);

    REQUIRE_FALSE(mgr.is_ai_army(0));
    REQUIRE(mgr.is_ai_army(1));

    auto first = mgr.slot_config_for_army(0);
    REQUIRE(first != nullptr);
    REQUIRE(first->faction == 3);
    REQUIRE(first->team == 2);
    REQUIRE(first->start_spot == 4);
    REQUIRE(first->player_color == 6);
    REQUIRE(first->army_color == 7);

    auto second = mgr.slot_config_for_army(1);
    REQUIRE(second != nullptr);
    REQUIRE(second->ai_personality == "rushcheat");
}

TEST_CASE("SessionManager applies lobby game option overrides", "[session][config]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::lua::SessionManager mgr;
    osc::lua::ScenarioMetadata meta;

    auto setup = lua.do_string("ScenarioInfo = {}");
    REQUIRE(setup.ok());

    osc::lua::GameOptionsConfig options;
    options.configured = true;
    options.set_string("Victory", "sandbox");
    options.set_string("FogOfWar", "none");
    options.set_number("UnitCap", 750);
    options.set_string("PrebuiltUnits", "On");
    options.set_bool("CheatsEnabled", true);
    options.set_number("CheatMult", 3.5);
    options.set_number("BuildMult", 4.25);
    options.restricted_categories = {"NUKE", "EXPERIMENTAL"};
    mgr.set_game_options(options);

    auto result = mgr.start_session(lua, osc::vfs::VirtualFileSystem{}, sim, meta);
    REQUIRE(result.ok());

    auto check_string = [&](const char* key) {
        lua_getglobal(lua.raw(), "ScenarioInfo");
        lua_pushstring(lua.raw(), "Options");
        lua_rawget(lua.raw(), -2);
        lua_pushstring(lua.raw(), key);
        lua_rawget(lua.raw(), -2);
        std::string value = lua_type(lua.raw(), -1) == LUA_TSTRING
            ? lua_tostring(lua.raw(), -1)
            : "";
        lua_pop(lua.raw(), 3);
        return value;
    };

    auto check_number = [&](const char* key) {
        lua_getglobal(lua.raw(), "ScenarioInfo");
        lua_pushstring(lua.raw(), "Options");
        lua_rawget(lua.raw(), -2);
        lua_pushstring(lua.raw(), key);
        lua_rawget(lua.raw(), -2);
        double value = lua_isnumber(lua.raw(), -1) ? lua_tonumber(lua.raw(), -1) : 0.0;
        lua_pop(lua.raw(), 3);
        return value;
    };

    auto check_bool = [&](const char* key) {
        lua_getglobal(lua.raw(), "ScenarioInfo");
        lua_pushstring(lua.raw(), "Options");
        lua_rawget(lua.raw(), -2);
        lua_pushstring(lua.raw(), key);
        lua_rawget(lua.raw(), -2);
        bool value = lua_toboolean(lua.raw(), -1) != 0;
        lua_pop(lua.raw(), 3);
        return value;
    };

    CHECK(check_string("Victory") == "sandbox");
    CHECK(check_string("FogOfWar") == "none");
    CHECK(check_string("PrebuiltUnits") == "On");
    CHECK(check_number("UnitCap") == 750);
    CHECK(check_bool("CheatsEnabled"));
    CHECK(check_number("CheatMult") == 3.5);
    CHECK(check_number("BuildMult") == 4.25);

    lua_getglobal(lua.raw(), "ScenarioInfo");
    lua_pushstring(lua.raw(), "Options");
    lua_rawget(lua.raw(), -2);
    lua_pushstring(lua.raw(), "RestrictedCategories");
    lua_rawget(lua.raw(), -2);
    lua_rawgeti(lua.raw(), -1, 1);
    CHECK(std::string(lua_tostring(lua.raw(), -1)) == "NUKE");
    lua_pop(lua.raw(), 1);
    lua_rawgeti(lua.raw(), -1, 2);
    CHECK(std::string(lua_tostring(lua.raw(), -1)) == "EXPERIMENTAL");
    lua_pop(lua.raw(), 4);
}

TEST_CASE("SessionManager seeds native lobby build rules", "[session][rules]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::lua::SessionManager mgr;
    osc::lua::ScenarioMetadata meta;
    meta.armies = {"ARMY_1", "ARMY_2"};
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");

    auto setup = lua.do_string("ScenarioInfo = {}");
    REQUIRE(setup.ok());

    osc::lua::GameOptionsConfig options;
    options.configured = true;
    options.set_number("UnitCap", 42);
    mgr.set_game_options(options);

    auto result = mgr.start_session(lua, osc::vfs::VirtualFileSystem{}, sim, meta);
    REQUIRE(result.ok());

    for (int army = 0; army < 2; ++army) {
        auto* brain = sim.get_army(army);
        REQUIRE(brain != nullptr);
        CHECK(brain->unit_cap() == 42);
    }
}

TEST_CASE("Sandbox victory option suppresses automatic army defeat", "[session][rules]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::lua::SessionManager mgr;
    osc::lua::ScenarioMetadata meta;
    meta.armies = {"ARMY_1"};
    sim.add_army("ARMY_1", "ARMY_1");

    auto setup = lua.do_string("ScenarioInfo = {}");
    REQUIRE(setup.ok());

    osc::lua::GameOptionsConfig options;
    options.configured = true;
    options.set_string("Victory", "sandbox");
    mgr.set_game_options(options);

    auto result = mgr.start_session(lua, osc::vfs::VirtualFileSystem{}, sim, meta);
    REQUIRE(result.ok());
    CHECK(sim.sandbox_victory());

    for (int i = 0; i < 60; ++i) {
        sim.tick();
    }

    auto* brain = sim.get_army(0);
    REQUIRE(brain != nullptr);
    CHECK(brain->state() == osc::sim::BrainState::InProgress);
    CHECK(sim.player_result() == 0);
}

TEST_CASE("A lobby's slots taken are the armies, in order, each its slot's", "[session][config]") {
    // Random spawn leaves gaps: slots 2, 5 and 7 taken (a table this Lua
    // iterates 7, 5, 2)
    osc::lua::LuaState lua;
    auto made = lua.do_string(R"(
        config = {PlayerOptions = {}}
        config.PlayerOptions[7] = {Human = true, Faction = 4}
        config.PlayerOptions[5] = {Human = true, Faction = 2}
        config.PlayerOptions[2] = {Human = false, AIPersonality = 'rush'}
    )");
    REQUIRE(made.ok());
    lua_getglobal(lua.raw(), "config");
    const auto setup = osc::lua::read_session_config(lua.raw(), lua_gettop(lua.raw()));
    lua_pop(lua.raw(), 1);

    REQUIRE(setup.slots.size() == 3);
    CHECK(setup.army_count == 3);
    CHECK(setup.slots[0].slot == 2);
    CHECK_FALSE(setup.slots[0].human);
    CHECK(setup.slots[1].slot == 5);
    CHECK(setup.slots[1].faction == 2);
    CHECK(setup.slots[2].slot == 7);
    CHECK(setup.slots[2].faction == 4);
    CHECK(setup.ai_armies == std::vector<int>{0}); // the army, not the slot
    CHECK(setup.slots[1].team == 5);               // FFA: each its own

    // Named for their slots, as Moho's LaunchGame names them
    const std::vector<std::string> eight = {"ARMY_1", "ARMY_2", "ARMY_3", "ARMY_4",
                                            "ARMY_5", "ARMY_6", "ARMY_7", "ARMY_8"};
    CHECK(osc::sim::session_army_names(setup, eight) ==
          std::vector<std::string>{"ARMY_2", "ARMY_5", "ARMY_7"});
    // A slot the scenario hasn't takes its first free army, in its place
    CHECK(osc::sim::session_army_names(setup, {"ARMY_1", "ARMY_2", "ARMY_3", "ARMY_4", "ARMY_5"}) ==
          std::vector<std::string>{"ARMY_2", "ARMY_5", "ARMY_1"});
    // A key that is no slot takes the first army free, after the slots
    // have their own (never a real slot's)
    osc::sim::GameSetup odd;
    odd.slots.resize(2);
    odd.slots[0].slot = 0;
    odd.slots[1].slot = 1;
    CHECK(osc::sim::session_army_names(odd, eight) == std::vector<std::string>{"ARMY_2", "ARMY_1"});
    // Without a lobby: the scenario's first armies
    osc::sim::GameSetup plain;
    plain.army_count = 2;
    CHECK(osc::sim::session_army_names(plain, eight) ==
          std::vector<std::string>{"ARMY_1", "ARMY_2"});
    plain.army_count = 0;
    CHECK(osc::sim::session_army_names(plain, eight).size() == 8);
}

TEST_CASE("Each army starts at the marker bearing its name", "[session]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::lua::SessionManager mgr;
    osc::lua::ScenarioMetadata meta;
    meta.armies = {"ARMY_1", "ARMY_2", "ARMY_3", "ARMY_4"};
    // A lobby's players in slots 2 and 4
    sim.add_army("ARMY_2", "ARMY_2");
    sim.add_army("ARMY_4", "ARMY_4");
    std::vector<osc::lua::ArmySlotConfig> slots(2);
    for (auto& slot : slots) {
        slot.configured = true;
        slot.start_spot = 1; // retail's lobby leaves it 1: not where they start
    }
    slots[0].slot = 2;
    slots[1].slot = 4;
    mgr.set_army_slot_configs(slots);
    auto setup = lua.do_string(R"(
        ScenarioInfo = {}
        Scenario = {MasterChain = {_MASTERCHAIN_ = {Markers = {
            ARMY_1 = {position = {10, 1, 10}},
            ARMY_2 = {position = {20, 2, 20}},
            ARMY_4 = {position = {40, 4, 40}},
            Mass_01 = {position = {5, 0, 5}},
        }}}}
    )");
    REQUIRE(setup.ok());
    REQUIRE(mgr.start_session(lua, osc::vfs::VirtualFileSystem{}, sim, meta).ok());

    CHECK(sim.get_army(0)->start_position().x == 20.0f);
    CHECK(sim.get_army(0)->start_position().y == 2.0f);
    CHECK(sim.get_army(1)->start_position().x == 40.0f);
    // ArmySetup: the game's armies, by name, in order
    auto result = lua.do_string(R"(
        local setup = ScenarioInfo.ArmySetup
        assert(setup.ARMY_2 and setup.ARMY_2.ArmyIndex == 1, 'ARMY_2')
        assert(setup.ARMY_4 and setup.ARMY_4.ArmyIndex == 2, 'ARMY_4')
        assert(setup.ARMY_1 == nil and setup.ARMY_3 == nil, 'only the armies that play')
    )");
    CHECK(result.ok());
}

TEST_CASE("Each army draws its start just before its OnCreateArmyBrain, after SetupSession, and "
          "one with a marker still starts there",
          "[session][simrand]") {
    const int marked = GENERATE(0, 1, 2, 3);
    CAPTURE(marked);
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_sim_bindings(lua, sim);
    std::vector<osc::u16> heights(static_cast<size_t>(257) * 257, 1280);
    osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    sim.set_seed(42);
    sim.set_moho_random(true);
    osc::lua::ScenarioMetadata meta;
    meta.armies = {"ARMY_1", "ARMY_2", "ARMY_3"};
    for (const std::string& name : meta.armies) {
        sim.add_army(name, name);
    }
    CHECK(sim.random().words_drawn() == 0);

    REQUIRE(lua.do_string(R"(
        ScenarioInfo = {}
        drawn = {}
        function SetupSession() table.insert(drawn, Random()) end
        function OnCreateArmyBrain(index, brain, name, nickname)
            table.insert(drawn, Random())
        end
    )")
                .ok());
    if (marked != 0) {
        const std::string army = std::to_string(marked);
        REQUIRE(lua.do_string("Scenario = {MasterChain = {_MASTERCHAIN_ = {Markers = {ARMY_" +
                              army + " = {position = {20, 2, 30}}}}}}")
                    .ok());
    }
    osc::lua::SessionManager mgr;
    REQUIRE(mgr.start_session(lua, osc::vfs::VirtualFileSystem{}, sim, meta).ok());

    std::mt19937 words(static_cast<std::mt19937::result_type>(sim.seed()));
    const auto unit = [&words] {
        return static_cast<float>(static_cast<osc::u32>(words())) * 0x1p-32f;
    };
    const auto drawn = [&lua](int i) {
        lua_getglobal(lua.raw(), "drawn");
        lua_rawgeti(lua.raw(), -1, i);
        const auto value = static_cast<float>(lua_tonumber(lua.raw(), -1));
        lua_pop(lua.raw(), 2);
        return value;
    };
    CHECK(drawn(1) == unit());
    for (int army = 0; army < 3; ++army) {
        CAPTURE(army);
        const float x = unit() * 0.8f * 256.0f + 25.6f;
        const float z = unit() * 0.8f * 256.0f + 25.6f;
        CHECK(drawn(army + 2) == unit());
        const osc::sim::Vector3 start = sim.get_army(army)->start_position();
        if (army + 1 == marked) {
            CHECK(start.x == 20.0f);
            CHECK(start.y == 2.0f);
            CHECK(start.z == 30.0f);
        } else {
            CHECK(start.x == Catch::Approx(x));
            CHECK(start.z == Catch::Approx(z));
        }
    }
    CHECK(sim.random().words_drawn() == 10);
}

TEST_CASE("Armies whose scripts call GenerateArmyStart take words 2 and 3 of each army's four",
          "[session][simrand]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_sim_bindings(lua, sim);
    std::vector<osc::u16> heights(static_cast<size_t>(257) * 257, 1280);
    osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    sim.set_seed(42);
    sim.set_moho_random(true);
    osc::lua::ScenarioMetadata meta;
    meta.armies = {"ARMY_1", "ARMY_2"};
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");
    REQUIRE(lua.do_string(R"(
        ScenarioInfo = {}
        function OnCreateArmyBrain(index, brain, name, nickname) GenerateArmyStart(name) end
    )")
                .ok());
    osc::lua::SessionManager mgr;
    REQUIRE(mgr.start_session(lua, osc::vfs::VirtualFileSystem{}, sim, meta).ok());

    std::mt19937 words(static_cast<std::mt19937::result_type>(sim.seed()));
    for (int army = 0; army < 2; ++army) {
        CAPTURE(army);
        words.discard(2);
        const osc::sim::Vector3 start = sim.get_army(army)->start_position();
        for (const float at : {start.x, start.z}) {
            const auto word = static_cast<float>(static_cast<osc::u32>(words()));
            CHECK(at == Catch::Approx(word * 0x1p-32f * 0.8f * 256.0f + 25.6f));
        }
    }
    CHECK(sim.random().words_drawn() == 8);
}

TEST_CASE("A lobby's sessionConfig becomes the game's setup", "[session][config][replay]") {
    osc::lua::LuaState lua;
    auto made = lua.do_string(R"(
        config = {
            GameOptions = {Victory = 'domination', UnitCap = 300},
            PlayerOptions = {
                [1] = {Human = true, Faction = 2, Team = 2, StartSpot = 3, PlayerColor = 4},
                [2] = {Human = false, AIPersonality = 'rush', Faction = 3, Handicap = 10},
            },
        }
    )");
    REQUIRE(made.ok());
    lua_getglobal(lua.raw(), "config");
    const auto setup = osc::lua::read_session_config(lua.raw(), lua_gettop(lua.raw()));
    lua_pop(lua.raw(), 1);

    REQUIRE(setup.slots.size() == 2);
    CHECK(setup.slots[0].configured);
    CHECK(setup.slots[0].human);
    CHECK(setup.slots[0].faction == 2);
    CHECK(setup.slots[0].team == 2);
    CHECK(setup.slots[0].start_spot == 3);
    CHECK(setup.slots[0].player_color == 4);
    CHECK_FALSE(setup.slots[1].human);
    CHECK(setup.slots[1].ai_personality == "rush");
    CHECK(setup.slots[1].team == 2); // defaults to the slot
    CHECK(setup.slots[1].start_spot == 2);
    CHECK(setup.slots[1].handicap == 10);
    CHECK(setup.army_count == 2);
    CHECK(setup.ai_armies == std::vector<int>{1});
    CHECK(setup.ai_personality == "rush");
    CHECK(setup.options.configured);
    CHECK(setup.options.values.size() == 2);
}

TEST_CASE("A lobby's game has the scenario's civilians unless CivilianAlliance is none",
          "[session][config]") {
    const auto [alliance, civilians] =
        GENERATE(std::pair{"'enemy'", true}, std::pair{"'removed'", true},
                 std::pair{"'None'", false}, std::pair{"nil", false});
    osc::lua::LuaState lua;
    auto made = lua.do_string(std::string("config = {GameOptions = {CivilianAlliance = ") +
                              alliance + "}, PlayerOptions = {[1] = {Human = true}}}");
    REQUIRE(made.ok());
    lua_getglobal(lua.raw(), "config");
    const auto setup = osc::lua::read_session_config(lua.raw(), lua_gettop(lua.raw()));
    lua_pop(lua.raw(), 1);
    CHECK(setup.civilians == civilians);
    CHECK(setup.slots.size() == 1);
}

TEST_CASE("A single-player launch's civilians are its teamInfo's, and take no slot",
          "[session][config]") {
    const bool civilian = GENERATE(true, false);
    osc::lua::LuaState lua;
    auto made = lua.do_string(std::string(R"(
        config = {scenarioInfo = {Options = {}}, teamInfo = {
            {Human = true, ArmyName = 'ARMY_1'},
            {Human = false, AIPersonality = 'rush', ArmyName = 'ARMY_2'},
            {Human = false, ArmyName = 'ARMY_9', Civilian = )") +
                              (civilian ? "true" : "false") + "}}}");
    REQUIRE(made.ok());
    lua_getglobal(lua.raw(), "config");
    const auto setup = osc::lua::read_session_config(lua.raw(), lua_gettop(lua.raw()));
    lua_pop(lua.raw(), 1);
    CHECK(setup.civilians == civilian);
    CHECK(setup.slots.size() == (civilian ? 2u : 3u));
}

TEST_CASE("A civilian army is one by its launch, not its name", "[session]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    osc::lua::SessionManager mgr;
    osc::lua::ScenarioMetadata meta;
    meta.armies = {"ARMY_1", "NEUTRAL_CIVILIAN"};
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("NEUTRAL_CIVILIAN", "NEUTRAL_CIVILIAN");
    sim.add_army("ARMY_9", "ARMY_9").set_civilian(true);
    std::vector<osc::lua::ArmySlotConfig> slots(2);
    for (auto& slot : slots) {
        slot.configured = true;
        slot.team = 3;
    }
    mgr.set_army_slot_configs(slots);
    REQUIRE(lua.do_string("ScenarioInfo = {}").ok());
    REQUIRE(mgr.start_session(lua, osc::vfs::VirtualFileSystem{}, sim, meta).ok());

    CHECK_FALSE(sim.get_army(1)->is_civilian());
    CHECK(sim.army_command_sources(1).size() == 1);
    CHECK(sim.army_command_sources(2).empty());
    auto result = lua.do_string(R"(
        local setup = ScenarioInfo.ArmySetup
        assert(setup.NEUTRAL_CIVILIAN.Civilian == false and setup.NEUTRAL_CIVILIAN.Human, 'a player')
        assert(setup.ARMY_9.Civilian and not setup.ARMY_9.Human, 'the civilian')
        assert(setup.ARMY_9.Team == 1 and setup.ARMY_9.StartSpot == 1, 'no team')
        assert(setup.ARMY_9.AIPersonality == '', 'no AI')
    )");
    CHECK(result.ok());
}

TEST_CASE("GameOptions parser preserves lobby scalar values and restrictions", "[session][config]") {
    osc::lua::LuaState lua;
    auto setup = lua.do_string(R"(
        options = {
            ScenarioFile = '/maps/example/example_scenario.lua',
            Victory = 'sandbox',
            UnitCap = 500,
            CheatsEnabled = true,
            CheatMult = 2.75,
            RestrictedCategories = {'NUKE', 'EXPERIMENTAL'},
        }
    )");
    REQUIRE(setup.ok());

    lua_getglobal(lua.raw(), "options");
    auto options = osc::lua::read_game_options(lua.raw(), lua_gettop(lua.raw()));
    lua_pop(lua.raw(), 1);

    REQUIRE(options.configured);
    REQUIRE(options.restricted_categories.size() == 2);
    CHECK(options.restricted_categories[0] == "NUKE");
    CHECK(options.restricted_categories[1] == "EXPERIMENTAL");

    bool saw_victory = false;
    bool saw_unit_cap = false;
    bool saw_cheats = false;
    bool saw_cheat_mult = false;
    bool saw_scenario = false;
    for (const auto& [key, value] : options.values) {
        if (key == "Victory") {
            saw_victory = value.type == osc::lua::GameOptionValue::Type::String &&
                          value.string_value == "sandbox";
        } else if (key == "UnitCap") {
            saw_unit_cap = value.type == osc::lua::GameOptionValue::Type::Number &&
                           value.number_value == 500;
        } else if (key == "CheatsEnabled") {
            saw_cheats = value.type == osc::lua::GameOptionValue::Type::Boolean &&
                         value.bool_value;
        } else if (key == "CheatMult") {
            saw_cheat_mult = value.type == osc::lua::GameOptionValue::Type::Number &&
                             value.number_value == 2.75;
        } else if (key == "ScenarioFile") {
            saw_scenario = true;
        }
    }

    CHECK(saw_victory);
    CHECK(saw_unit_cap);
    CHECK(saw_cheats);
    CHECK(saw_cheat_mult);
    CHECK_FALSE(saw_scenario);
}

TEST_CASE("The player plays the army set up as human, not the first", "[session]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim(lua.raw(), nullptr);
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");
    sim.add_army("ARMY_5", "ARMY_5");

    // No setup (a game not launched from a lobby): every army is human, as
    // InitializeArmyAI makes it, and the player plays the first
    CHECK(osc::app::human_army(lua.raw(), sim) == 0);

    // Random spawn put the player in the lobby's fifth slot, an AI in the
    // first two
    REQUIRE(lua.do_string("ScenarioInfo = { ArmySetup = {\n"
                          "  ARMY_1 = { Human = false }, ARMY_2 = { Human = false },\n"
                          "  ARMY_5 = { Human = true } } }")
                .ok());
    CHECK(osc::app::human_army(lua.raw(), sim) == 2);

    // AIs alone: watched from the first
    REQUIRE(lua.do_string("ScenarioInfo.ArmySetup.ARMY_5.Human = false").ok());
    CHECK(osc::app::human_army(lua.raw(), sim) == 0);
}
