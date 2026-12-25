#include "lua/session_manager.hpp"

#include "lua/lua_state.hpp"
#include "lua/mp_net_state.hpp"
#include "lua/sim_loader.hpp"
#include "sim/army_brain.hpp"
#include "sim/game_colors.hpp"
#include "sim/lua_bytes.hpp"
#include "sim/platoon.hpp"
#include "sim/prop_script.hpp"
#include "sim/sim_state.hpp"
#include "vfs/virtual_file_system.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

namespace osc::lua {

namespace {

constexpr std::array<std::array<u8, 3>, 8> kArmyColors = {{
    {51, 102, 255},
    {255, 51, 51},
    {51, 204, 51},
    {255, 255, 51},
    {255, 128, 26},
    {179, 51, 230},
    {51, 230, 230},
    {230, 230, 230},
}};

void apply_game_options_to_brain(const GameOptionsConfig& options,
                                 sim::ArmyBrain* brain) {
    if (!options.configured || !brain) return;

    for (const auto& [key, value] : options.values) {
        if (key == "UnitCap" && value.type == GameOptionValue::Type::Number) {
            brain->set_unit_cap(static_cast<i32>(value.number_value));
        }
    }
}

namespace {
// Read a numeric option that may arrive as a Number or a numeric String
// ("Off"/"none"/non-numeric → 0).
double option_as_number(const GameOptionValue& value) {
    if (value.type == GameOptionValue::Type::Number) return value.number_value;
    if (value.type == GameOptionValue::Type::String) {
        try {
            return std::stod(value.string_value);
        } catch (...) {
            return 0.0;
        }
    }
    return 0.0;
}

std::optional<f32> scenario_number(lua_State* L, int info, const std::string& key) {
    if (!lua_istable(L, info)) {
        return std::nullopt;
    }
    lua_pushstring(L, key.c_str());
    lua_rawget(L, info);
    std::optional<f32> value;
    if (lua_isnumber(L, -1)) {
        value = static_cast<f32>(lua_tonumber(L, -1));
    }
    lua_pop(L, 1);
    return value;
}
} // namespace

void apply_game_options_to_sim(const GameOptionsConfig& options,
                               sim::SimState& sim) {
    if (!options.configured) return;
    double no_rush_minutes = 0.0;
    for (const auto& [key, value] : options.values) {
        if (key == "Victory" && value.type == GameOptionValue::Type::String) {
            sim.set_victory_condition(value.string_value);
        } else if (key == "Share" && value.type == GameOptionValue::Type::String) {
            sim.set_share_condition(value.string_value);
        } else if (key == "FogOfWar" && value.type == GameOptionValue::Type::String) {
            sim.set_fog_of_war(value.string_value);
        } else if (key == "NoRushOption") {
            no_rush_minutes = option_as_number(value);
        }
    }
    sim.set_cheats_enabled(sim::cheats_allowed(options));
    if (no_rush_minutes > 0.0) {
        sim.set_no_rush(static_cast<float>(no_rush_minutes * 60.0), 0.0f);
    }
}

void push_game_option(lua_State* L, int table_idx, const std::string& key,
                      const GameOptionValue& value) {
    lua_pushstring(L, key.c_str());
    switch (value.type) {
    case GameOptionValue::Type::String:
        lua_pushstring(L, value.string_value.c_str());
        break;
    case GameOptionValue::Type::Number:
        lua_pushnumber(L, value.number_value);
        break;
    case GameOptionValue::Type::Boolean:
        lua_pushboolean(L, value.bool_value ? 1 : 0);
        break;
    }
    lua_rawset(L, table_idx);
}

} // anonymous namespace

void apply_no_rush_scenario(lua_State* L, sim::SimState& sim) {
    const int top = lua_gettop(L);
    lua_pushstring(L, "ScenarioInfo");
    lua_rawget(L, LUA_GLOBALSINDEX);
    const int info = lua_gettop(L);
    const auto number = [&](const std::string& key) { return scenario_number(L, info, key); };
    sim.set_no_rush(sim.no_rush_seconds(), number("norushradius").value_or(100.0f));
    for (size_t i = 0; i < sim.army_count(); ++i) {
        sim::ArmyBrain* brain = sim.get_army(static_cast<i32>(i));
        if (!brain) {
            continue;
        }
        const auto x = number("norushoffsetX_" + brain->name());
        const auto y = number("norushoffsetY_" + brain->name());
        brain->set_no_rush_offset(x && y ? sim::Vector3{*x, 0.0f, *y} : sim::Vector3{});
    }
    lua_settop(L, top);
}

void apply_path_capacity_scenario(lua_State* L, sim::SimState& sim) {
    using Layer = sim::ArmyBrain::PathLayer;
    const int top = lua_gettop(L);
    lua_pushstring(L, "ScenarioInfo");
    lua_rawget(L, LUA_GLOBALSINDEX);
    const int info = lua_gettop(L);
    const auto cap = [&](const char* key) -> std::optional<i32> {
        const std::optional<f32> value = scenario_number(L, info, key);
        if (!value) {
            return std::nullopt;
        }
        return static_cast<i32>(*value);
    };
    const std::optional<i32> land = cap("pathcap_land");
    const std::optional<i32> sea = cap("pathcap_sea");
    const std::optional<i32> both = cap("pathcap_both");
    for (size_t i = 0; i < sim.army_count(); ++i) {
        sim::ArmyBrain* brain = sim.get_army(static_cast<i32>(i));
        if (!brain) {
            continue;
        }
        brain->set_pathcap(Layer::Land, land);
        brain->set_pathcap(Layer::Sea, sea);
        brain->set_pathcap(Layer::Both, both);
    }
    lua_settop(L, top);
}

void apply_config_to_brain(const ArmySlotConfig* cfg, sim::ArmyBrain* brain,
                           const sim::GameColors& colors) {
    if (!brain) {
        return;
    }
    const int color_idx =
        !cfg ? -1 : (cfg->player_color >= 1 ? cfg->player_color : cfg->army_color);
    if (brain->is_civilian()) {
        const u32 argb = colors.civilian_army_color;
        brain->set_color(static_cast<u8>(argb >> 16), static_cast<u8>(argb >> 8),
                         static_cast<u8>(argb));
    } else if (color_idx >= 1 && color_idx <= static_cast<int>(colors.player_colors.size())) {
        const u32 argb = colors.player_colors[static_cast<size_t>(color_idx - 1)];
        brain->set_color(static_cast<u8>(argb >> 16), static_cast<u8>(argb >> 8),
                         static_cast<u8>(argb));
    } else if (colors.player_colors.empty() && color_idx >= 1 &&
               color_idx <= static_cast<int>(kArmyColors.size())) {
        const auto& color = kArmyColors[static_cast<size_t>(color_idx - 1)];
        brain->set_color(color[0], color[1], color[2]);
    }
    if (!cfg) {
        return;
    }
    brain->set_faction(cfg->faction);
    if (cfg->handicap > 0) brain->set_handicap(cfg->handicap / 100.0);
}

namespace {

/// The armies a launch's players table names (a lobby's PlayerOptions,
/// or a single-player launch's teamInfo) into `setup`'s slots.
void read_player_slots(lua_State* L, int options, sim::GameSetup& setup) {
    // {[slot] = {Human = true, ...}, [slot] = {Human = false, AIPersonality
    // = 'adaptive', ...}}. The slots taken, in order, are the armies, each
    // its slot's army of the scenario (Moho's LaunchGame: players in slots 1
    // and 5 play armies 0 and 1, ARMY_1 and ARMY_5). Random spawn leaves
    // gaps, which luaL_getn would stop at.
    std::vector<double> taken;
    lua_pushnil(L);
    while (lua_next(L, options) != 0) {
        if (lua_type(L, -2) == LUA_TNUMBER && lua_istable(L, -1)) {
            lua_pushstring(L, "Civilian");
            lua_rawget(L, -2);
            const bool civilian = lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);
            if (civilian) {
                setup.civilians = true;
            } else {
                taken.push_back(lua_tonumber(L, -2));
            }
        }
        lua_pop(L, 1);
    }
    std::sort(taken.begin(), taken.end());
    setup.slots.resize(taken.size());
    for (size_t army = 0; army < taken.size(); ++army) {
        lua_pushnumber(L, taken[army]);
        lua_rawget(L, options);
        const int entry = lua_gettop(L);
        // (A key that is no slot, 0 or 2.5 say: none, the first army
        // free; its team and start spot default to its place)
        const bool whole =
            taken[army] >= 1 && taken[army] <= 1024 && taken[army] == std::floor(taken[army]);
        const int slot = whole ? static_cast<int>(taken[army]) : 0;
        const int place = whole ? slot : static_cast<int>(army) + 1;
        ++setup.army_count;
        auto& cfg = setup.slots[army];
        cfg.configured = true;
        cfg.slot = slot;
        auto read_int = [&](const char* key, int def) {
            lua_pushstring(L, key);
            lua_rawget(L, entry);
            const int v = lua_isnumber(L, -1) ? static_cast<int>(lua_tonumber(L, -1)) : def;
            lua_pop(L, 1);
            return v;
        };
        lua_pushstring(L, "Human");
        lua_rawget(L, entry);
        cfg.human = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        if (!cfg.human) {
            setup.ai_armies.push_back(static_cast<int>(army));
            lua_pushstring(L, "AIPersonality");
            lua_rawget(L, entry);
            if (lua_type(L, -1) == LUA_TSTRING) {
                cfg.ai_personality = lua_tostring(L, -1);
                setup.ai_personality = cfg.ai_personality;
            }
            lua_pop(L, 1);
        }
        cfg.faction = read_int("Faction", 1); // 1 UEF, 2 Aeon, 3 Cybran, 4 Seraphim
        cfg.team = read_int("Team", place);
        cfg.start_spot = read_int("StartSpot", place);
        cfg.player_color = read_int("PlayerColor", -1);
        cfg.army_color = read_int("ArmyColor", -1);
        cfg.handicap = read_int("Handicap", 0);
        lua_pop(L, 1); // entry
    }
}

/// Moho's CLobby::LaunchGame: CivilianAlliance a string, but "none".
bool lobby_adds_civilians(const GameOptionsConfig& options) {
    for (const auto& [key, value] : options.values) {
        if (key == "CivilianAlliance") {
            constexpr std::string_view none = "none";
            const std::string_view text = value.string_value;
            return value.type == GameOptionValue::Type::String &&
                   !std::equal(text.begin(), text.end(), none.begin(), none.end(),
                               [](char a, char b) {
                                   return std::tolower(static_cast<unsigned char>(a)) == b;
                               });
        }
    }
    return false;
}

} // namespace

sim::GameSetup read_session_config(lua_State* L, int table_idx) {
    sim::GameSetup setup;
    const int top = lua_gettop(L);
    lua_pushstring(L, "GameOptions");
    lua_rawget(L, table_idx);
    if (lua_istable(L, -1)) setup.options = read_game_options(L, lua_gettop(L));
    lua_settop(L, top);

    lua_pushstring(L, "PlayerOptions");
    lua_rawget(L, table_idx);
    if (lua_istable(L, -1)) {
        read_player_slots(L, lua_gettop(L), setup);
        setup.civilians = lobby_adds_civilians(setup.options);
    }
    lua_settop(L, top);

    // A single-player launch's session (SinglePlayerLaunch.lua's, as Moho's
    // WLD_SetupSessionInfo takes it): its scenarioInfo, which becomes the
    // sim's ScenarioInfo (its Options, a campaign's campaignInfo and
    // tutorial flag), and its teamInfo, one player's options per army in
    // the scenario's order.
    lua_pushstring(L, "scenarioInfo");
    lua_rawget(L, table_idx);
    if (lua_istable(L, -1)) {
        const int info = lua_gettop(L);
        lua_pushstring(L, "Options");
        lua_rawget(L, info);
        if (lua_istable(L, -1) && !setup.options.configured)
            setup.options = read_game_options(L, lua_gettop(L));
        lua_pop(L, 1);
        lua_pushstring(L, "campaignInfo");
        lua_rawget(L, info);
        if (lua_istable(L, -1)) {
            if (auto bytes = sim::lua_to_bytes(L, -1)) setup.campaign_info = std::move(*bytes);
            else
                spdlog::warn("Launch: its campaignInfo can't be carried; the operation's end "
                             "won't name it");
        }
        lua_pop(L, 1);
        lua_pushstring(L, "tutorial");
        lua_rawget(L, info);
        setup.tutorial = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    }
    lua_settop(L, top);
    if (setup.slots.empty()) {
        lua_pushstring(L, "teamInfo");
        lua_rawget(L, table_idx);
        if (lua_istable(L, -1)) read_player_slots(L, lua_gettop(L), setup);
        lua_settop(L, top);
    }

    // The game's mods (M221b): the lobby's GameMods, which retail's lobby
    // sets to Mods.GetGameMods(...) just before its LaunchGame (Moho's
    // CLobby reads it there), or a single-player launch's scenarioMods
    // (WLD_SetupSessionInfo's).
    for (const char* key : {"GameMods", "scenarioMods"}) {
        lua_pushstring(L, key);
        lua_rawget(L, table_idx);
        const bool given = lua_istable(L, -1);
        if (given) {
            if (auto bytes = sim::lua_to_bytes(L, -1)) setup.mods = std::move(*bytes);
            else
                spdlog::warn("Launch: its {} can't be carried (a table inside itself, or nested "
                             "too deep); the game has no mods",
                             key);
        }
        lua_pop(L, 1);
        if (given) break;
    }
    return setup;
}

void SessionManager::configure(const sim::GameSetup& setup) {
    if (!setup.slots.empty()) set_army_slot_configs(setup.slots);
    if (setup.options.configured) set_game_options(setup.options);
    if (!setup.ai_armies.empty()) {
        set_ai_armies(setup.ai_armies);
        set_ai_personality(setup.ai_personality);
    }
    // After the options, which may carry their own multipliers.
    if (setup.cheat_mult != 1.0) set_cheat_mult(setup.cheat_mult);
    if (setup.build_mult != 1.0) set_build_mult(setup.build_mult);
    campaign_info_ = setup.campaign_info;
    tutorial_ = setup.tutorial;
}

GameOptionsConfig read_game_options(lua_State* L, int table_idx) {
    GameOptionsConfig options;
    if (!lua_istable(L, table_idx)) return options;
    if (table_idx < 0) table_idx = lua_gettop(L) + table_idx + 1;
    options.configured = true;

    lua_pushnil(L);
    while (lua_next(L, table_idx) != 0) {
        if (lua_type(L, -2) == LUA_TSTRING) {
            std::string key = lua_tostring(L, -2);
            if (key == "ScenarioFile" || key == sim::kCheatsFlagOption) {
                lua_pop(L, 1);
                continue;
            }

            if (key == "RestrictedCategories" && lua_istable(L, -1)) {
                int categories_idx = lua_gettop(L);
                for (int i = 1;; ++i) {
                    lua_rawgeti(L, categories_idx, i);
                    if (lua_isnil(L, -1)) {
                        lua_pop(L, 1);
                        break;
                    }
                    if (lua_type(L, -1) == LUA_TSTRING) {
                        options.restricted_categories.emplace_back(lua_tostring(L, -1));
                    }
                    lua_pop(L, 1);
                }
            } else if (lua_type(L, -1) == LUA_TSTRING) {
                options.set_string(key, lua_tostring(L, -1));
            } else if (lua_type(L, -1) == LUA_TNUMBER) {
                options.set_number(key, lua_tonumber(L, -1));
            } else if (lua_type(L, -1) == LUA_TBOOLEAN) {
                options.set_bool(key, lua_toboolean(L, -1) != 0);
            }
        }
        lua_pop(L, 1);
    }

    return options;
}

bool scripts_decide_victory(lua_State* L) {
    // Retail's CheckVictory, and FAF's victory condition (the singleton
    // its BeginSession imports to start monitoring).
    static constexpr const char* kModules[] = {
        "/lua/victory.lua",
        "/lua/sim/victorycondition/victoryconditionsingleton.lua",
    };
    lua_pushstring(L, "__modules");
    lua_rawget(L, LUA_GLOBALSINDEX);
    bool loaded = false;
    if (lua_istable(L, -1)) {
        for (const char* name : kModules) {
            lua_pushstring(L, name);
            lua_rawget(L, -2);
            loaded = loaded || !lua_isnil(L, -1);
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);
    return loaded;
}

Result<void> SessionManager::start_session(LuaState& state,
                                            const vfs::VirtualFileSystem&,
                                            sim::SimState& sim,
                                            const ScenarioMetadata& meta) {
    spdlog::info("Starting session...");
    lua_State* L = state.raw();

    // The game's armies: the sim's, as the launch named them (a lobby's
    // slots taken, or the scenario's first); the scenario's without any
    std::vector<std::string> armies;
    for (size_t i = 0; i < sim.army_count(); ++i) {
        if (const auto* brain = sim.army_at(i)) {
            armies.push_back(brain->name());
            if (brain->is_civilian()) {
                civilian_armies_.insert(brain->name());
            }
        }
    }
    if (armies.empty()) armies = meta.armies;

    // An operation (the campaign's, the tutorial): Moho spawns nothing for
    // it and its launch (SetupCampaignSession) names no victory condition;
    // its scripts decide the game.
    const bool operation = meta.type == "campaign" || meta.type == "campaign_coop";

    // Step 1: Populate ScenarioInfo.ArmySetup for Lua code
    setup_army_info(L, armies, operation);
    apply_game_options_to_sim(game_options_, sim);

    // Step 2: Call SetupSession() — loads save + script files
    spdlog::info("  Calling SetupSession()...");
    auto setup_result = call_setup_session(L);
    if (!setup_result) {
        spdlog::warn("  SetupSession() failed: {} (continuing anyway)",
                      setup_result.error().message);
    }

    SimLoader::import_script_classes(state);

    // The map's props were made before the sim's scripts loaded; now they
    // get their script objects (trees, rocks...), before BeginSession.
    sim::create_map_prop_objects(L, sim);
    spdlog::info("Occupation grid: {} props and structures stand on it",
                 sim.ground_occupant_count());

    bool has_ai = !ai_army_indices_.empty();
    for (size_t i = 0; i < army_slot_configs_.size() && !has_ai; ++i) {
        has_ai = is_ai_army(static_cast<int>(i));
    }

    // If any armies are AI, set ScenarioInfo.GameHasAIs = true so
    // BeginSession loads AI templates (SetupSession resets it to false)
    if (has_ai) {
        lua_getglobal(L, "ScenarioInfo");
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "GameHasAIs");
            lua_pushboolean(L, 1);
            lua_rawset(L, -3);
        }
        lua_pop(L, 1);
    }

    // Step 3: Extract start positions from Scenario.MasterChain markers
    extract_start_positions(L, sim);

    // Step 4: Create army brains
    const size_t army_limit = armies.size();
    spdlog::info("  Creating army brains ({} of {} armies)...",
                 army_limit, meta.armies.size());
    i32 brains_created = 0;
    const sim::GameColors game_colors = sim::read_game_colors(L);
    for (size_t i = 0; i < army_limit; i++) {
        auto result = create_army_brain(L, sim, static_cast<i32>(i), armies[i], armies[i]);
        if (!result) {
            spdlog::warn("  Failed to create brain for {}: {}", armies[i], result.error().message);
        } else {
            auto* brain = sim.get_army(static_cast<i32>(i));
            apply_config_to_brain(slot_config_for_army(static_cast<int>(i)), brain, game_colors);
            apply_game_options_to_brain(game_options_, brain);
            brains_created++;
        }
    }
    apply_no_rush_scenario(L, sim);
    apply_path_capacity_scenario(L, sim);

    for (size_t i = 0; i < army_limit; i++) {
        const auto* left = slot_config_for_army(static_cast<int>(i));
        if (!left || left->team < 2) continue;
        for (size_t j = i + 1; j < army_limit; j++) {
            const auto* right = slot_config_for_army(static_cast<int>(j));
            if (right && right->team == left->team) {
                sim.set_alliance(static_cast<i32>(i), static_cast<i32>(j),
                                 sim::Alliance::Ally);
            }
        }
    }

    if (brains_created == 0 && !armies.empty()) {
        return Error("All army brain creations failed");
    }

    // Each player's army takes its player's commands, before BeginSession
    // (where FAF's union and common armies share them out), as Moho's
    // launch gives each army its unit sources. A lobby's game takes the
    // lobby's: each army its owner's source, numbered by slot, the
    // observers after (the sources its peers' frames carry). Otherwise
    // the players' armies are numbered in order, as FAF's scripts count
    // them (simInit's humanIndex), and as a lobby numbers them too.
    sim.begin_command_sources();
    if (const MpNetState& mp = mp_net_state(); mp.transport_ready) {
        for (size_t i = 0; i < army_limit; i++)
            if (const i32 source = mp.source_of_army(static_cast<i32>(i)); source >= 0)
                sim.set_command_source(static_cast<i32>(i), static_cast<u32>(source), true);
    } else {
        u32 next_source = 0;
        for (size_t i = 0; i < army_limit; i++) {
            if (is_human_army(static_cast<int>(i), armies[i])) {
                if (const auto* brain = sim.get_army(static_cast<i32>(i))) {
                    sim.set_command_source_name(next_source, brain->nickname());
                }
                sim.set_command_source(static_cast<i32>(i), next_source++, true);
            }
        }
    }

    // Step 5: Call BeginSession()
    spdlog::info("  Calling BeginSession()...");
    auto begin_result = call_begin_session(L);
    if (!begin_result) {
        spdlog::warn("  BeginSession() failed: {} (continuing anyway)",
                      begin_result.error().message);
    }
    spawn_prebuilt_units(L, sim);

    // The scripts decide the game when they have a victory check running,
    // as in Moho, and the engine's own adjudication stands down.
    {
        const bool scripts = scripts_decide_victory(L);
        sim.set_script_victory(scripts);
        spdlog::info("  Victory: {}", scripts ? "the scenario's scripts decide"
                                              : "the engine decides (no victory script)");
    }

    // Step 6: Ensure each non-civilian army has at least one unit (ACU).
    //         FA's OnPopulate may fail in our engine, so we create ACUs
    //         directly via the sim C++ API if they weren't spawned. Never in
    //         an operation: its scripts bring armies in when they mean to
    //         (the tutorial's, after its opening camera move).
    for (size_t i = 0; i < army_limit && !operation; i++) {
        auto* brain = sim.get_army(static_cast<i32>(i));
        if (!brain || brain->is_civilian()) continue;
        if (brain->get_unit_cost_total(sim.entity_registry()) > 0) continue;

        // Determine ACU blueprint from faction
        const char* acu_bp = "uel0001"; // UEF default
        int faction = brain->faction();
        if (faction == 2) acu_bp = "ual0001"; // Aeon
        else if (faction == 3) acu_bp = "url0001"; // Cybran
        else if (faction == 4) acu_bp = "xsl0001"; // Seraphim

        const auto& pos = brain->start_position();
        spdlog::info("  Army {} has no units — spawning ACU {} at ({:.0f}, {:.0f})", armies[i],
                     acu_bp, pos.x, pos.z);

        // Call CreateUnit(bp, army_1based, x, y, z) via Lua stack
        lua_getglobal(L, "CreateUnit");
        if (lua_isfunction(L, -1)) {
            lua_pushstring(L, acu_bp);
            lua_pushnumber(L, static_cast<int>(i) + 1); // 1-based
            lua_pushnumber(L, pos.x);
            lua_pushnumber(L, pos.y);
            lua_pushnumber(L, pos.z);
            int status = lua_pcall(L, 5, 1, 0);
            if (status != 0) {
                spdlog::warn("  CreateUnit ACU failed: {}",
                             lua_tostring(L, -1) ? lua_tostring(L, -1) : "unknown");
                lua_pop(L, 1);
            } else {
                lua_pop(L, 1); // pop unit table
            }
        } else {
            lua_pop(L, 1);
        }
    }

    session_active_ = true;

    // Set session_active flag in Lua registry for SessionIsActive()
    lua_pushstring(L, "osc_session_active");
    lua_pushboolean(L, 1);
    lua_rawset(L, LUA_REGISTRYINDEX);

    spdlog::info("Session started.");
    return {};
}

void SessionManager::setup_army_info(lua_State* L, const std::vector<std::string>& armies,
                                     bool operation) {
    // Push ScenarioInfo onto stack
    lua_getglobal(L, "ScenarioInfo");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        return;
    }
    int si_idx = lua_gettop(L);

    // Create ScenarioInfo.Options (required by SetupSession)
    lua_pushstring(L, "Options");
    lua_newtable(L);
    int opts_idx = lua_gettop(L);

    // Populate default game options
    auto set_opt_str = [L, opts_idx](const char* key, const char* val) {
        lua_pushstring(L, key);
        lua_pushstring(L, val);
        lua_rawset(L, opts_idx);
    };
    auto set_opt_num = [L, opts_idx](const char* key, f64 val) {
        lua_pushstring(L, key);
        lua_pushnumber(L, val);
        lua_rawset(L, opts_idx);
    };

    set_opt_str("Share", "ShareUntilDeath");
    set_opt_str("TeamSpawn", "fixed");
    set_opt_str("TeamLock", "locked");
    // A skirmish's default; an operation's launch names none, so retail's
    // CheckVictory leaves it to the operation's scripts (with one, an army
    // the scripts have not brought in yet would be defeated at once).
    if (!operation) set_opt_str("Victory", "demoralization");
    set_opt_num("Timeouts", 3);
    set_opt_num("UnitCap", 1000);
    set_opt_num("GameSpeed", 0);         // normal
    set_opt_str("FogOfWar", "explored");
    set_opt_str("CheatsEnabled", "false");
    set_opt_str("PrebuiltUnits", "Off");
    set_opt_str("CivilianAlliance", "enemy");
    set_opt_str("RevealCivilians", "Yes");
    set_opt_str("NoRushOption", "Off");
    set_opt_num("Score", 1);
    set_opt_str("ShareUnitCap", "none");
    set_opt_str("TeamShareOverflow", "none");
    set_opt_str("CommonArmy", "Off");
    // A campaign's: its scripts read it (Difficulty = ScenarioInfo.Options.
    // Difficulty); 2, medium, is SinglePlayerLaunch's default (M209)
    set_opt_num("Difficulty", 2);

    // Cheat multipliers (used by SetupCheat when personality ends with "cheat")
    set_opt_num("CheatMult", cheat_mult_);
    set_opt_num("BuildMult", build_mult_);
    set_opt_str("OmniCheat", "off");

    // RestrictedCategories = {} (empty table)
    lua_pushstring(L, "RestrictedCategories");
    lua_newtable(L);
    lua_rawset(L, opts_idx);

    if (game_options_.configured) {
        for (const auto& [key, value] : game_options_.values) {
            if (key == "ScenarioFile" || key == "RestrictedCategories" ||
                key == sim::kCheatsFlagOption) {
                continue;
            }
            push_game_option(L, opts_idx, key, value);
        }

        if (!game_options_.restricted_categories.empty()) {
            lua_pushstring(L, "RestrictedCategories");
            lua_newtable(L);
            int restricted_idx = lua_gettop(L);
            int index = 1;
            for (const auto& category : game_options_.restricted_categories) {
                lua_pushstring(L, category.c_str());
                lua_rawseti(L, restricted_idx, index++);
            }
            lua_rawset(L, opts_idx);
        }
    }

    lua_rawset(L, si_idx); // ScenarioInfo.Options = opts table

    // A campaign launch's own ScenarioInfo fields (SetupCampaignSession's):
    // the operation's flow, which ScenarioFramework.EndOperation reports,
    // and the tutorial flag
    if (!campaign_info_.empty()) {
        lua_pushstring(L, "campaignInfo");
        if (sim::push_lua_bytes(L, campaign_info_)) lua_rawset(L, si_idx);
        else lua_pop(L, 1);
    }
    if (tutorial_) {
        lua_pushstring(L, "tutorial");
        lua_pushboolean(L, 1);
        lua_rawset(L, si_idx);
    }

    // Create ScenarioInfo.ArmySetup = {}
    lua_pushstring(L, "ArmySetup");
    lua_newtable(L);
    int setup_idx = lua_gettop(L);

    for (size_t i = 0; i < armies.size(); i++) {
        const auto& army_name = armies[i];
        lua_pushstring(L, army_name.c_str());
        lua_newtable(L);

        const bool is_civilian = is_civilian_army(army_name);
        lua_pushstring(L, "Civilian");
        lua_pushboolean(L, is_civilian ? 1 : 0);
        lua_rawset(L, -3);

        // Human flag — non-civilian armies are human unless marked as AI
        const bool is_ai = !is_civilian && is_ai_army(static_cast<int>(i));
        lua_pushstring(L, "Human");
        lua_pushboolean(L, is_human_army(static_cast<int>(i), army_name) ? 1 : 0);
        lua_rawset(L, -3);

        // ArmyName
        lua_pushstring(L, "ArmyName");
        lua_pushstring(L, army_name.c_str());
        lua_rawset(L, -3);

        // Nickname
        lua_pushstring(L, "Nickname");
        lua_pushstring(L, army_name.c_str());
        lua_rawset(L, -3);

        // ArmyIndex (1-based)
        lua_pushstring(L, "ArmyIndex");
        lua_pushnumber(L, static_cast<int>(i) + 1);
        lua_rawset(L, -3);

        const auto* cfg = slot_config_for_army(static_cast<int>(i));

        // Faction — default 1 (UEF)
        lua_pushstring(L, "Faction");
        lua_pushnumber(L, cfg ? cfg->faction : 1);
        lua_rawset(L, -3);

        // Team — default to FFA (each army own team); a civilian's
        // GetDefaultPlayerOptions' 1 (Moho's LaunchGame)
        lua_pushstring(L, "Team");
        lua_pushnumber(L, cfg ? cfg->team : is_civilian ? 1 : static_cast<int>(i) + 1);
        lua_rawset(L, -3);

        // AIPersonality — configurable for AI armies, empty for human/civilian
        lua_pushstring(L, "AIPersonality");
        const char* personality = "";
        if (is_ai) {
            personality = (cfg && !cfg->ai_personality.empty())
                ? cfg->ai_personality.c_str()
                : ai_personality_.c_str();
        }
        lua_pushstring(L, personality);
        lua_rawset(L, -3);

        // StartSpot (needed by some Lua code)
        lua_pushstring(L, "StartSpot");
        lua_pushnumber(L, cfg && cfg->start_spot > 0 ? cfg->start_spot
                          : is_civilian              ? 1
                                                     : static_cast<int>(i) + 1);
        lua_rawset(L, -3);

        lua_rawset(L, setup_idx); // ArmySetup[army_name] = entry
    }

    lua_rawset(L, si_idx); // ScenarioInfo.ArmySetup = setup table
    lua_pop(L, 1);         // pop ScenarioInfo
}

Result<void> SessionManager::call_setup_session(lua_State* L) {
    lua_getglobal(L, "SetupSession");
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        return Error("SetupSession is not defined");
    }

    int status = lua_pcall(L, 0, 0, 0);
    if (status != 0) {
        std::string err = lua_tostring(L, -1) ? lua_tostring(L, -1)
                                               : "unknown error";
        lua_pop(L, 1);
        return Error("SetupSession() error: " + err);
    }
    return {};
}

void SessionManager::extract_start_positions(lua_State* L,
                                              sim::SimState& sim) {
    marker_armies_.clear();
    // Navigate: Scenario.MasterChain['_MASTERCHAIN_'].Markers
    lua_getglobal(L, "Scenario");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }
    int scenario_idx = lua_gettop(L);

    lua_pushstring(L, "MasterChain");
    lua_gettable(L, scenario_idx);
    if (!lua_istable(L, -1)) { lua_pop(L, 2); return; }
    int mc_idx = lua_gettop(L);

    lua_pushstring(L, "_MASTERCHAIN_");
    lua_gettable(L, mc_idx);
    if (!lua_istable(L, -1)) { lua_pop(L, 3); return; }
    int chain_idx = lua_gettop(L);

    lua_pushstring(L, "Markers");
    lua_gettable(L, chain_idx);
    if (!lua_istable(L, -1)) { lua_pop(L, 4); return; }
    int markers_idx = lua_gettop(L);

    // Each army starts at the marker bearing its name, as Moho places it
    // (a lobby's player in slot 5 plays ARMY_5, from ARMY_5's marker)
    std::map<std::string, sim::Vector3> markers;

    lua_pushnil(L);
    while (lua_next(L, markers_idx) != 0) {
        // key at -2, value at -1
        // lua_type, not lua_isstring: tostring on a numeric key converts it
        // in place and breaks lua_next.
        if (lua_type(L, -2) == LUA_TSTRING && lua_istable(L, -1)) {
            const std::string name = lua_tostring(L, -2);
            lua_pushstring(L, "position");
            lua_gettable(L, -2);
            if (lua_istable(L, -1)) {
                const int pos_idx = lua_gettop(L);
                f32 xyz[3] = {};
                for (int k = 0; k < 3; ++k) {
                    lua_pushnumber(L, k + 1);
                    lua_gettable(L, pos_idx);
                    xyz[k] = static_cast<f32>(lua_tonumber(L, -1));
                    lua_pop(L, 1);
                }
                markers[name] = {xyz[0], xyz[1], xyz[2]};
            }
            lua_pop(L, 1); // pop position table
        }
        lua_pop(L, 1); // pop value, keep key for next iteration
    }

    for (size_t i = 0; i < sim.army_count(); ++i) {
        auto* brain = sim.army_at(i);
        if (!brain) continue;
        const auto marker = markers.find(brain->name());
        if (marker == markers.end()) continue;
        brain->set_start_position(marker->second);
        marker_armies_.insert(brain->index());
        spdlog::debug("  {} starts at ({:.0f}, {:.1f}, {:.0f})", brain->name(), marker->second.x,
                      marker->second.y, marker->second.z);
    }

    lua_pop(L, 4); // markers, chain, masterchain, Scenario
}

Result<void> SessionManager::create_army_brain(lua_State* L,
                                                sim::SimState& sim,
                                                i32 index,
                                                const std::string& name,
                                                const std::string& nickname) {
    auto* brain = sim.get_army(index);
    if (!brain) {
        return Error("Army index out of range: " + std::to_string(index));
    }

    // Moho's CArmyImpl draws a start for every army, one with a marker too
    const sim::Vector3 marker = brain->start_position();
    sim.generate_army_start(*brain);
    if (marker_armies_.contains(index)) {
        brain->set_start_position(marker);
    }

    // Create a Lua table for this brain
    lua_newtable(L);
    int brain_tbl = lua_gettop(L);

    // Store _c_object = lightuserdata(brain)
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, brain);
    lua_rawset(L, brain_tbl);

    // Store sim generation for stale-handle detection across reloads
    lua_pushstring(L, "_c_sim_gen");
    lua_pushnumber(L, static_cast<f64>(sim::SimState::sim_generation()));
    lua_rawset(L, brain_tbl);

    // Set metatable to moho.aibrain_methods (after Flatten by globalInit)
    lua_getglobal(L, "moho");
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "aibrain_methods");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_setmetatable(L, brain_tbl);
        } else {
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1); // pop moho

    // Store Name field in the Lua table
    lua_pushstring(L, "Name");
    lua_pushstring(L, name.c_str());
    lua_rawset(L, brain_tbl);

    // Store Nickname
    lua_pushstring(L, "Nickname");
    lua_pushstring(L, nickname.c_str());
    lua_rawset(L, brain_tbl);

    // OnBeginSession is NOT set here — the adaptive-ai metatable provides the
    // real implementation (initializes GridReclaim, NavUtils, etc.). A no-op
    // stub here would mask the metatable method via direct-field precedence.

    // Store a reference in the Lua registry so we can retrieve it later
    lua_pushvalue(L, brain_tbl);
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    brain->set_lua_table_ref(ref);

    // Create the ArmyPool platoon — the engine auto-creates this for every brain.
    // FA code assumes it always exists (e.g. GetPlatoonUniquelyNamed('ArmyPool')).
    {
        auto* pool = brain->create_platoon("ArmyPool");
        pool->set_unique_name("ArmyPool");
        lua_newtable(L);
        int ptbl = lua_gettop(L);

        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, pool);
        lua_rawset(L, ptbl);

        lua_pushstring(L, "PlanName");
        lua_pushstring(L, "");
        lua_rawset(L, ptbl);

        // Set metatable: try __platoon_class (FA's Platoon class), else raw moho
        lua_pushstring(L, "__platoon_class");
        lua_rawget(L, LUA_REGISTRYINDEX);
        if (!lua_istable(L, -1)) {
            lua_pop(L, 1);
            lua_pushstring(L, "__osc_platoon_mt");
            lua_rawget(L, LUA_REGISTRYINDEX);
            if (!lua_istable(L, -1)) {
                lua_pop(L, 1);
                // Build from moho.platoon_methods
                lua_newtable(L);
                lua_pushstring(L, "__index");
                lua_getglobal(L, "moho");
                if (lua_istable(L, -1)) {
                    lua_pushstring(L, "platoon_methods");
                    lua_rawget(L, -2);
                    lua_remove(L, -2); // remove moho
                } else {
                    lua_pop(L, 1);
                    lua_newtable(L); // empty fallback
                }
                lua_rawset(L, -3);
                // Cache it
                lua_pushstring(L, "__osc_platoon_mt");
                lua_pushvalue(L, -2);
                lua_rawset(L, LUA_REGISTRYINDEX);
            }
        }
        lua_setmetatable(L, ptbl);

        lua_pushvalue(L, ptbl);
        int pool_ref = luaL_ref(L, LUA_REGISTRYINDEX);
        pool->set_lua_table_ref(pool_ref);

        // Call OnCreate(self, plan) to initialize Trash, PlatoonData, etc.
        lua_pushstring(L, "OnCreate");
        lua_gettable(L, ptbl);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, ptbl);  // self
            lua_pushstring(L, "");   // plan (empty for ArmyPool)
            if (lua_pcall(L, 2, 0, 0) != 0) {
                spdlog::warn("ArmyPool OnCreate error: {}",
                              lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }

        lua_pop(L, 1); // pop platoon table
    }

    // Call OnCreateArmyBrain(index, brain, name, nickname)
    lua_getglobal(L, "OnCreateArmyBrain");
    if (lua_isfunction(L, -1)) {
        lua_pushnumber(L, index + 1);  // 1-based index for Lua
        lua_pushvalue(L, brain_tbl);    // brain table
        lua_pushstring(L, name.c_str());
        lua_pushstring(L, nickname.c_str());

        int status = lua_pcall(L, 4, 0, 0);
        if (status != 0) {
            const char* err = lua_tostring(L, -1);
            spdlog::warn("  OnCreateArmyBrain({}) error: {}", name,
                          err ? err : "unknown");
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1); // pop non-function
    }

    lua_pop(L, 1); // pop brain table
    return {};
}

void SessionManager::spawn_prebuilt_units(lua_State* L, sim::SimState& sim) {
    // Moho's Sim::PostInitialize: with the lobby's PrebuiltUnits "On", the
    // script's InitializePrebuiltUnits(armyName) for each army but the
    // civilians (it runs the brain's OnSpawnPreBuiltUnits: extractors on the
    // nearest deposits, a factory and power by the start).
    lua_getglobal(L, "ScenarioInfo");
    bool on = false;
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "Options");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "PrebuiltUnits");
            lua_rawget(L, -2);
            on = lua_type(L, -1) == LUA_TSTRING && std::string_view(lua_tostring(L, -1)) == "On";
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    if (!on) return;
    for (size_t i = 0; i < sim.army_count(); ++i) {
        const auto* brain = sim.get_army(static_cast<i32>(i));
        if (!brain || brain->is_civilian()) continue;
        lua_pushstring(L, "InitializePrebuiltUnits");
        lua_rawget(L, LUA_GLOBALSINDEX);
        if (!lua_isfunction(L, -1)) {
            lua_pop(L, 1);
            return;
        }
        lua_pushstring(L, brain->name().c_str());
        if (lua_pcall(L, 1, 0, 0) != 0) {
            spdlog::warn("  InitializePrebuiltUnits({}) error: {}", brain->name(),
                         lua_tostring(L, -1) ? lua_tostring(L, -1) : "unknown");
            lua_pop(L, 1);
        }
    }
}

Result<void> SessionManager::call_begin_session(lua_State* L) {
    lua_getglobal(L, "BeginSession");
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        return Error("BeginSession is not defined");
    }

    int status = lua_pcall(L, 0, 0, 0);
    if (status != 0) {
        std::string err = lua_tostring(L, -1) ? lua_tostring(L, -1)
                                               : "unknown error";
        lua_pop(L, 1);
        return Error("BeginSession() error: " + err);
    }
    return {};
}

} // namespace osc::lua
