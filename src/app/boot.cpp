// The run's boot: the engine, the game's sim, the UI state and the session
// (M192 step 2b, moved from run()).

#include "app/app_internal.hpp"
#include "app/window_mode.hpp"
#include "core/worker_pool.hpp"
#include "lua/match_records.hpp"
#include "lua/net_lobby.hpp"
#include "lua/session_clients.hpp"
#include "lua/binding_coverage.hpp"
#include "lua/command_line_mods.hpp"
#include "lua/engine_bindings.hpp"
#include "lua/game_mods.hpp"
#include "lua/gpgnet_session.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/script_loader.hpp"
#include "lua/session_manager.hpp"
#include "lua/sim_bindings.hpp"
#include "lua/sim_loader.hpp"
#include "lua/smoke_test.hpp"
#include "lua/user_bindings.hpp"
#include "lua/user_stand_ins.hpp"
#include "map/terrain.hpp"
#include "platform/browser.hpp"
#include "platform/paths.hpp"
#include "sim/anim_cache.hpp"
#include "sim/bone_cache.hpp"
#include "sim/lua_sim.hpp"

extern "C" {
#include <lua.h>
}

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <memory>
#include <random>
#include <spdlog/spdlog.h>

namespace osc::app {

std::optional<int> App::boot() {
    if (auto code = boot_engine()) return code;
    if (auto code = boot_game()) return code;
    if (auto code = boot_ui()) return code;
    return start();
}

std::optional<int> App::boot_engine() {
    // Phase 1: Init + VFS (sim Lua state). --mod's mods on disk mount
    // first, where retail's init file mounts the player's mods folder,
    // before the game's data.
    for (const auto& mod : opt.mods) {
        if (mod.path.empty()) continue;
        if (!osc::lua::mount_path(vfs, mod.path, mod.mount_point)) {
            spdlog::error("--mod {}: can't be mounted", mod.given);
            return 1;
        }
        spdlog::info("--mod {}: mounted at {}", mod.path.string(), mod.mount_point);
    }
    auto init_result = loader.execute_init(*sim_lua_state, config, vfs);
    if (!init_result) {
        spdlog::error("Init failed: {}", init_result.error().message);
        return 1;
    }
    // Mount /preferences for FAF Blueprints.lua (PreGameData) when running an
    // interactive game or given an explicit --prefs path, without exposing user
    // preferences to deterministic headless/flow tests.
    {
        std::filesystem::path prefs_file = parse_string_arg(argc, argv, "--prefs", "");
        if (prefs_file.empty() && opt.interactive && !opt.scripted_window) {
            prefs_file = osc::platform::known_folder(osc::platform::KnownFolder::Config) /
                         "opensupcom" / "Game.prefs";
        }
        std::error_code ec;
        if (!prefs_file.empty() && std::filesystem::is_regular_file(prefs_file, ec)) {
            osc::lua::mount_path(vfs, prefs_file.parent_path(), "/preferences");
        }
    }
    // The sound banks the init file mounted at /sounds: FA's, and any mod's
    // or map's it mounted there too
    sound.load_banks(vfs);

    // Phase 2: Blueprint loading (sim Lua state owns the store), with the
    // game's mods (M221b): a recorded game's, or those --mod picks for a new
    // game from the command line (none without it). The game's setup, and
    // so its recording, keeps them.
    if (opt.replay_to_play) {
        osc::lua::set_active_mods(sim_lua_state->raw(), opt.replay_to_play->setup.mods);
    } else if (opt.save_to_load) {
        osc::lua::set_active_mods(sim_lua_state->raw(), opt.save_to_load->game.setup.mods);
    } else if (opt.mods_picked) {
        auto mods = osc::lua::resolve_command_line_mods(vfs, opt.mods);
        if (!mods) {
            spdlog::error("{}", mods.error().message);
            return 1;
        }
        game_setup.mods = std::move(mods.value().game);
        command_line_ui_mods = std::move(mods.value().ui_uids);
        osc::lua::set_active_mods(sim_lua_state->raw(), game_setup.mods);
    }
    auto bp_result = loader.load_blueprints(*sim_lua_state, vfs, store);
    if (!bp_result) {
        spdlog::error("Blueprint loading failed: {}", bp_result.error().message);
        return 1;
    }

    // Spot check
    auto* acu = store.find("uel0001");
    if (acu) {
        auto desc = store.get_string_field(*acu, "Description");
        spdlog::info("Spot check: uel0001 found ({})", desc.value_or("no description"));
    } else {
        spdlog::warn("Spot check: uel0001 (UEF ACU) not found");
    }

    spdlog::info("OpenSupCom initialization complete.");

    if (const auto trace = parse_string_arg(argc, argv, "--checksum-trace", ""); !trace.empty()) {
        checksum_trace.open(trace, std::ios::trunc);
        if (!checksum_trace) {
            spdlog::error("--checksum-trace: cannot write {}", trace);
            return 1;
        }
        g_checksum_trace = &checksum_trace;
    }
    if (const auto trace = parse_string_arg(argc, argv, "--entity-trace", ""); !trace.empty()) {
        entity_trace.open(trace, std::ios::trunc);
        if (!entity_trace) {
            spdlog::error("--entity-trace: cannot write {}", trace);
            return 1;
        }
        g_entity_trace = &entity_trace;
        const auto range = parse_string_arg(argc, argv, "--entity-trace-ticks", "");
        if (const auto dash = range.find('-'); dash != std::string::npos) {
            g_entity_trace_from = static_cast<osc::u32>(std::stoul(range.substr(0, dash)));
            g_entity_trace_to = static_cast<osc::u32>(std::stoul(range.substr(dash + 1)));
        }
    }
    if (const auto trace = parse_string_arg(argc, argv, "--rng-trace", ""); !trace.empty()) {
        rng_trace.open(trace, std::ios::trunc);
        if (!rng_trace) {
            spdlog::error("--rng-trace: cannot write {}", trace);
            return 1;
        }
        g_rng_trace = &rng_trace;
        const auto range = parse_string_arg(argc, argv, "--rng-trace-ticks", "");
        if (const auto dash = range.find('-'); dash != std::string::npos) {
            g_rng_trace_from = static_cast<osc::u32>(std::stoul(range.substr(0, dash)));
            g_rng_trace_to = static_cast<osc::u32>(std::stoul(range.substr(dash + 1)));
        }
    }
    if (const auto log = parse_string_arg(argc, argv, "--steer-log", ""); !log.empty()) {
        steer_log.open(log, std::ios::trunc);
        if (!steer_log) {
            spdlog::error("--steer-log: cannot write {}", log);
            return 1;
        }
        g_steer_log = &steer_log;
    }
    g_moho_pathing = !parse_flag(argc, argv, "--grid-pathing");
    if (!g_moho_pathing) spdlog::info("Grid pathing (--grid-pathing)");
    g_no_ai = arg_option(std::vector<std::string>(argv + 1, argv + argc), {"noai"}, 0).has_value();
    if (g_no_ai) spdlog::info("No opponent AI (/noai)");
    g_moho_random = parse_flag(argc, argv, "--moho-random");
    sound.set_sim_clocked(opt.headless);
    return std::nullopt;
}

std::optional<int> App::boot_game() {
    // Phase 3: Map + Sim boot (only when --map provided)
    if (opt.replay_to_play) {
        game_setup = opt.replay_to_play->setup;
        game_setup.moho_pathing = recorded_moho_pathing(*opt.replay_to_play);
    } else if (opt.save_to_load) {
        game_setup = opt.save_to_load->game.setup;
        game_setup.moho_pathing = recorded_moho_pathing(opt.save_to_load->game);
    } else { // (its mods, --mod's, set before the blueprints loaded)
        game_setup.scenario = opt.map_path;
        game_setup.seed = new_game_seed(opt.seed_arg, opt.reproducible_run);
        game_setup.moho_random = g_moho_random;
        game_setup.moho_pathing = g_moho_pathing;
        if (opt.ai_skirmish) {
            // Every army the AI's (--ai-armies of them); listed once they exist.
            game_setup.army_count = static_cast<int>(opt.ai_army_count);
            game_setup.ai_personality = opt.ai_personality;
            // Cheat variants: a personality ending in "cheat"
            if (opt.ai_personality.size() > 5 &&
                opt.ai_personality.compare(opt.ai_personality.size() - 5, 5, "cheat") == 0) {
                game_setup.cheat_mult = 2.0;
                game_setup.build_mult = 2.0;
            }
        } else if (request.ai_army_2) {
            game_setup.ai_armies = {1}; // ARMY_2 (0-based index 1) is AI
        }
    }

    if (!opt.map_path.empty()) {
        sim_state = std::make_unique<osc::sim::SimState>(sim_lua_state->raw(), &store);
        sim_state->set_seed(game_setup.seed);
        sim_state->set_checksum_trace(g_checksum_trace);
        sim_state->set_entity_trace(g_entity_trace, g_entity_trace_from, g_entity_trace_to);
        sim_state->set_rng_trace(g_rng_trace, g_rng_trace_from, g_rng_trace_to);
        sim_state->set_steer_log(g_steer_log);
        sim_state->set_moho_pathing(game_setup.moho_pathing);
        sim_state->set_moho_random(game_setup.moho_random);
        sim_state->set_faf_exe(!config.faf_data_path.empty());
        sim_state->set_run_opponent_ai(!g_no_ai);
        spdlog::info("Game seed {:#018x}{}", game_setup.seed,
                     game_setup.moho_random ? ", Moho's random stream" : "");

        attach_sound(*sim_lua_state, *sim_state, &sound);
        // Only a drawn world needs its ticks captured.
        if (!opt.headless) {
            world_interp.attach(*sim_state, &ui_lua_state);
        }

        // Bone cache (lazy-loaded per-blueprint SCM bone data)
        auto bone_cache = std::make_unique<osc::sim::BoneCache>(&vfs, &store);
        sim_state->set_bone_cache(std::move(bone_cache));

        // Animation cache (lazy-loaded SCA animation data)
        auto anim_cache = std::make_unique<osc::sim::AnimCache>(&vfs);
        sim_state->set_anim_cache(std::move(anim_cache));

        // Load scenario and map
        {
            osc::lua::ScenarioLoader scenario_loader;
            auto meta_result = scenario_loader.load_scenario(*sim_lua_state, vfs, opt.map_path,
                                                             *sim_state, wants_ui_state());
            if (!meta_result) {
                spdlog::error("Scenario load failed: {}", meta_result.error().message);
                return 1;
            }
            scenario_meta = meta_result.value();

            // The setup's armies (all of the scenario's when it doesn't say;
            // a lobby's slots taken, each its slot's army)
            for (const std::string& name :
                 osc::sim::session_army_names(game_setup, scenario_meta.armies))
                sim_state->add_army(name, name);
            if (opt.ai_skirmish && !opt.replay_to_play && !opt.save_to_load) {
                for (size_t a = 0; a < sim_state->army_count(); ++a)
                    game_setup.ai_armies.push_back(static_cast<int>(a));
            }
            // A command-line game has no civilian armies, as in the original: retail's
            // StartCommandLineSession asks MapUtils.GetExtraArmies for them, which looks for
            // ExtraArmies beside the configuration's teams, where no map has it (they are in
            // its customprops, where the lobby's launch finds them).
            if (!opt.replay_to_play && !opt.save_to_load) {
                game_setup.civilians = opt.civilians && scenario_meta.type != "campaign";
            }
            if (game_setup.civilians) {
                for (const std::string& name : scenario_meta.extra_armies) {
                    sim_state->add_army(name, name).set_civilian(true);
                }
            }
            // A campaign operation, as retail's SetupCampaignSession starts
            // one (M209): the first army the player's, every other the AI's
            // (personality ""), and the campaign's options. Its script ends
            // the game (ScenarioFramework), so no victory condition.
            if (scenario_meta.type == "campaign" && !opt.ai_skirmish && !opt.replay_to_play &&
                !opt.save_to_load && game_setup.ai_armies.empty()) {
                for (size_t a = 1; a < sim_state->army_count(); ++a)
                    game_setup.ai_armies.push_back(static_cast<int>(a));
                game_setup.ai_personality.clear();
                const auto difficulty_arg = parse_string_arg(argc, argv, "--difficulty", "2");
                int difficulty = 2;
                const auto [end, ec] =
                    std::from_chars(difficulty_arg.data(),
                                    difficulty_arg.data() + difficulty_arg.size(), difficulty);
                if (ec != std::errc{} || end != difficulty_arg.data() + difficulty_arg.size() ||
                    difficulty < 1 || difficulty > 3) {
                    spdlog::warn("--difficulty expects 1, 2 or 3, got '{}': playing 2",
                                 difficulty_arg);
                    difficulty = 2;
                }
                auto& options = game_setup.options;
                options.configured = true;
                options.set_string("FogOfWar", "explored");
                options.set_number("Difficulty", difficulty);
                options.set_bool("DoNotShareUnitCap", true);
                options.set_number("Timeouts", -1);
                options.set_string("GameSpeed", "normal");
                options.set_string("FACampaignFaction", "uef");
                options.set_string("Victory", "sandbox");
            }
        }

        // Fallback: add a default army if none from scenario
        if (sim_state->army_count() == 0) {
            sim_state->add_army("ARMY_1", "Player");
        }

        osc::lua::SimLoader sim_loader;
        auto sim_result = sim_loader.boot_sim(*sim_lua_state, vfs, *sim_state);
        if (!sim_result) {
            spdlog::error("Sim boot failed: {}", sim_result.error().message);
            return 1;
        }

        // Register GiveResources SimCallback handler (M151b)
        // Use rawget/rawset to bypass config.lua global lock
        {
            lua_State* sL = sim_lua_state->raw();
            // Get or create SimCallbacks table
            lua_pushstring(sL, "SimCallbacks");
            lua_rawget(sL, LUA_GLOBALSINDEX);
            if (!lua_istable(sL, -1)) {
                lua_pop(sL, 1);
                lua_newtable(sL);
                lua_pushstring(sL, "SimCallbacks");
                lua_pushvalue(sL, -2);
                lua_rawset(sL, LUA_GLOBALSINDEX);
            }
            // Register GiveResources function
            auto give_res = sim_lua_state->do_string(R"(
            local sc = rawget(_G, 'SimCallbacks')
            sc.GiveResources = function(args)
                if not args or not args.From or not args.To then return end
                LOG('GiveResources: army ' .. tostring(args.From) .. ' -> army ' .. tostring(args.To) ..
                    ' mass=' .. tostring(args.Mass or 0) .. ' energy=' .. tostring(args.Energy or 0))
            end
        )");
            if (!give_res) {
                spdlog::warn("GiveResources SimCallback registration error: {}",
                             give_res.error().message);
            }
            lua_settop(sL, 0); // clean stack
        }
    } // end if (!map_path.empty()) — Phase 3
    return std::nullopt;
}

/// The UI Lua state's own setup, as Moho gives the front end and each game
/// a state of their own: the engine's bindings and objects in it, then
/// userInit.lua -- or, a game's, SessionInit.lua. boot_ui runs it for the
/// first state, reset_ui_state for each later one (M191 step 4).
std::optional<int> App::init_ui_state(const std::string* game_mods,
                                      const std::vector<std::string>* ui_mods) {
    // === UI Lua State ===
    ui_lua_state.set_vfs(&vfs);
    ui_lua_state.set_blueprint_store(&store);
    {
        lua_State* uL = ui_lua_state.raw();
        lua_pushstring(uL, "osc_sound_manager");
        lua_pushlightuserdata(uL, &sound);
        lua_rawset(uL, LUA_REGISTRYINDEX);
    }

    // Run the init file on the UI state (the VFS's mounts and hook directories)
    auto ui_init_result = loader.execute_init(ui_lua_state, config, vfs);
    if (!ui_init_result) {
        spdlog::error("UI Lua init failed: {}", ui_init_result.error().message);
        return 1;
    }

    // Load blueprints into UI state (separate store — UI refs must not
    // overwrite sim_L registry refs in the main store). A game's state has
    // the game's mods, as Moho's session state gets them (and the
    // blueprints they made) from the game's rules (M221b).
    if (game_mods) osc::lua::set_active_mods(ui_lua_state.raw(), *game_mods);
    auto ui_bp_result = loader.load_blueprints(ui_lua_state, vfs, ui_store);
    if (!ui_bp_result) {
        spdlog::warn("UI blueprint load: {}", ui_bp_result.error().message);
    }

    // Register moho class tables on UI state (unit_methods, etc.)
    // When no map, create a temporary dummy SimState for registration.
    // Sim-dependent moho methods check get_sim(L) and return gracefully when null.
    {
        // A throwaway Lua state for it: at the front end the sim's is gone.
        std::unique_ptr<lua_State, void (*)(lua_State*)> dummy_L{nullptr, lua_close};
        std::unique_ptr<osc::sim::SimState> dummy_sim;
        if (!sim_state) {
            dummy_L.reset(lua_open());
            dummy_sim = std::make_unique<osc::sim::SimState>(dummy_L.get(), &store);
        }
        osc::lua::register_moho_bindings(ui_lua_state, sim_state ? *sim_state : *dummy_sim);
        // A drawn game's captured ticks serve the UI's unit objects too.
        if (!opt.headless) osc::lua::set_ui_world_source(ui_lua_state.raw(), &world_interp.history);
        // If we used a dummy, clear the sim pointer in UI registry so moho methods
        // return gracefully instead of dereferencing a dangling pointer.
        if (dummy_sim) sim::set_sim(ui_lua_state.raw(), nullptr);
    }

    // The localization cache, loaded once (boot_ui), in the UI registry
    {
        lua_State* uL = ui_lua_state.raw();
        lua_pushstring(uL, "__osc_loc_cache");
        lua_pushlightuserdata(uL, &loc_cache);
        lua_rawset(uL, LUA_REGISTRYINDEX);
    }

    // Preferences, loaded once (boot_ui), in the UI registry
    {
        lua_State* uL = ui_lua_state.raw();
        lua_pushstring(uL, "__osc_preferences");
        lua_pushlightuserdata(uL, &prefs);
        lua_rawset(uL, LUA_REGISTRYINDEX);
    }

    // Replays and saved games (FA's special files), set up once (boot_ui)
    osc::lua::register_special_file_bindings(ui_lua_state, &*special_files);
    // The match records beside the replays, for the match history screens
    osc::lua::register_match_record_bindings(ui_lua_state);

    // OpenURL: the protocols the init file allows, opened in the browser
    url_opener.protocols = loader.url_protocols();
    url_opener.open = [](const std::string& url) {
        if (!osc::platform::open_url(url)) spdlog::warn("OpenURL: no handler started for {}", url);
    };
    osc::lua::register_url_bindings(ui_lua_state, &url_opener);

    // WldUIProvider — long-lived instance stored in registry for InternalCreateWldUIProvider
    {
        lua_State* uL = ui_lua_state.raw();
        lua_pushstring(uL, "__osc_wld_ui_provider");
        lua_pushlightuserdata(uL, &wld_provider);
        lua_rawset(uL, LUA_REGISTRYINDEX);
    }

    // UI control registry (M71)

    // Register file I/O bindings on ui_L for lobby map enumeration (M148c)
    // IMPORTANT: must come BEFORE register_ui_bindings so that the real
    // ForkThread/KillThread/WaitSeconds/Sound overwrite the blueprint stubs.
    osc::lua::register_blueprint_bindings(ui_lua_state);

    osc::lua::register_ui_bindings(ui_lua_state, ui_registry);
    osc::lua::register_user_bindings(ui_lua_state, !config.faf_data_path.empty());
    osc::lua::register_core_bindings(ui_lua_state);

    // Set root frame size to window dimensions (1600x900) so LazyVar layout
    // resolves correctly. Must happen BEFORE CreateUI() so FillParent etc. work.
    {
        ui_lua_state.do_string("local f = GetFrame(0)\n"
                               "if f then\n"
                               "  f.Width:Set(1600)\n"
                               "  f.Height:Set(900)\n"
                               "  f.Left:Set(0)\n"
                               "  f.Top:Set(0)\n"
                               "  f.Right:Set(1600)\n"
                               "  f.Bottom:Set(900)\n"
                               "end\n");
    }

    // UI-side thread manager (reuses ThreadManager with frame counts instead of sim ticks)
    ui_thread_manager.register_in_registry(ui_lua_state.raw());

    // Also store under __osc_ui_thread_manager for ForkThread lookup.
    // register_in_registry stores under "osc_thread_mgr" for Destroy() support.
    {
        lua_State* uL = ui_lua_state.raw();
        lua_pushstring(uL, "__osc_ui_thread_manager");
        lua_pushlightuserdata(uL, &ui_thread_manager);
        lua_rawset(uL, LUA_REGISTRYINDEX);
    }

    // Set focus army (0 = ARMY_1)
    {
        lua_State* uL = ui_lua_state.raw();
        lua_pushstring(uL, "__osc_focus_army");
        lua_pushnumber(uL, 0);
        lua_rawset(uL, LUA_REGISTRYINDEX);
    }

    // Register engine globals on UI Lua state
    // Note: GetCurrentUIState and WorldIsLoading are registered by register_ui_bindings (M144c)
    register_session_ui_globals(ui_lua_state);

    // User-state init, as Moho runs it for every UI state (front end and
    // game): retail /lua/userInit.lua -- plus its /schook hook -- runs
    // globalInit (which turns the moho.* tables into Lua classes, so MAUI's
    // Class(moho.frame_methods, Control) works), and defines WaitSeconds,
    // FrontEndData and the Prefetcher. The engine globals it and the UI
    // bootstrap expect must exist first.
    osc::lua::register_prefetch_bindings(ui_lua_state);
    osc::lua::register_category_bindings(ui_lua_state);
    // The Moho globals FA's UI bootstrap expects that no binding above
    // defines yet: each once, from one typed table
    osc::lua::register_user_stand_ins(ui_lua_state);
    {
        // A game's state runs SessionInit.lua, as Moho's session loader does:
        // userInit.lua, then the player's UI-only mods join __active_mods,
        // then UserSync.lua (M221b).
        const bool session = game_mods && vfs.file_exists("/lua/SessionInit.lua");
        const char* init_script = session                                ? "/lua/SessionInit.lua"
                                  : vfs.file_exists("/lua/userInit.lua") ? "/lua/userInit.lua"
                                                                         : "/lua/globalInit.lua";
        // A command line's game picked its UI mods (--mod): SessionInit
        // reads them as the player's selection, which is then put back.
        std::optional<osc::core::Preferences::StandIn> stand_in;
        if (session && ui_mods) stand_in.emplace(prefs, "active_mods", *ui_mods);
        if (auto r = osc::lua::run_vfs_script(ui_lua_state.raw(), init_script)) {
            spdlog::info("Loaded {} on ui_L", init_script);
        } else {
            spdlog::warn("{} error: {}", init_script, r.error().message);
        }
        stand_in.reset();
        if (session) osc::lua::mark_session_init(ui_lua_state.raw());
    }

    return std::nullopt;
}

bool App::wants_ui_state() const {
    return !opt.headless || opt.map_path.empty() || tests || opt.instrument ||
           !parse_string_arg(argc, argv, "--binding-coverage", "").empty();
}

std::optional<int> App::boot_ui() {
    // What outlives every UI state: localization, preferences, the user's
    // special files.
    if (wants_ui_state()) loc_cache.load_from_vfs(ui_lua_state.raw(), &vfs); // the UI's alone
    // Preferences (Game.prefs). An interactive game keeps them in the user's
    // config dir. Tests and captures never touch that file, so the player's
    // settings cannot change a result: --prefs PATH seeds them instead, and
    // is written back only when interactive. A scripted window (a flow test)
    // is no player's game: it reads the player's file only when given it,
    // and writes no file back (a test's fixture included). (The campaign's
    // flow test had written its progress into the player's profile, and
    // read it back on its next run.)
    {
        std::filesystem::path file = parse_string_arg(argc, argv, "--prefs", "");
        if (file.empty() && opt.interactive && !opt.scripted_window) {
            file = osc::platform::known_folder(osc::platform::KnownFolder::Config) / "opensupcom" /
                   "Game.prefs";
        }
        if (!file.empty()) {
            std::error_code ec;
            const bool existed = std::filesystem::exists(file, ec) && !ec;
            if (!prefs.load(file) && existed) {
                std::filesystem::path backup = file;
                backup += ".bad";
                std::filesystem::rename(file, backup, ec);
                if (!ec) {
                    spdlog::warn("Preferences file '{}' could not be read; preserved as '{}' "
                                 "before creating a default profile",
                                 file.string(), backup.string());
                } else {
                    spdlog::warn("Preferences file '{}' could not be read (backup rename failed: "
                                 "{}); leaving original file untouched",
                                 file.string(), ec.message());
                    file.clear();
                }
            }
        }
        if (opt.interactive && !opt.scripted_window && !file.empty()) prefs.set_path(file);
        // Retail's menus need a current profile; it would ask for one in a
        // first-run dialog (and then offer the tutorial). The engine makes
        // "Player" instead.
        if (prefs.ensure_profile("Player")) {
            prefs.set_bool(prefs.current_profile_path() + ".MenuTutorialPrompt", true);
            prefs.save();
        }
    }
    // Replays and saved games (FA's special files). An interactive game keeps
    // them in FA's user folder; other runs (a scripted window's too) use
    // --user-dir, else a temporary folder of their own (removed at exit),
    // never the player's.
    user_dir = parse_string_arg(argc, argv, "--user-dir", "");
    if (user_dir.empty() && opt.interactive && !opt.scripted_window)
        user_dir = osc::lua::SpecialFiles::default_root();
    if (user_dir.empty()) {
        std::random_device rd;
        temp_user_dir =
            std::filesystem::temp_directory_path() / fmt::format("opensupcom-user-{:08x}", rd());
        user_dir = temp_user_dir;
    }
    temp_user_dir_remover.dir = temp_user_dir;
    special_files.emplace(user_dir);
    if (!wants_ui_state()) {
        // A second copy of every blueprint and of FA's UI scripts, for nobody
        spdlog::info("Headless game: no UI state");
        osc::set_ui_state(osc::UIState::Game);
        return std::nullopt;
    }
    // A --map game's state is the game's when its interface starts; a
    // headless test mode keeps a bare one, as the front end's.
    const bool game_ui = !opt.map_path.empty() && (!opt.headless || request.world_ui);
    if (auto code =
            init_ui_state(game_ui ? &game_setup.mods : nullptr,
                          game_ui && command_line_ui_mods ? &*command_line_ui_mods : nullptr))
        return code;

    // State transition: INIT → GAME or INIT → FRONT_END. Moho's UI state is
    // the entry point's before its SetupUI runs (StartUIMainEntryWithState):
    // userInit.lua above saw "none".
    if (!opt.map_path.empty()) {
        osc::set_ui_state(osc::UIState::Game);
        osc::core::call_setup_ui(ui_lua_state.raw());
    } else if (!opt.host_game.empty() || !opt.join_game.empty()) {
        // /hostgame and /joingame: as Moho's CScApp, the lobby at once, in its
        // UI state, after SetupUI (UI_StartHostLobbyUI, UI_StartJoinLobbyUI)
        osc::set_ui_state(osc::UIState::Lobby);
        osc::core::call_setup_ui(ui_lua_state.raw());
        if (const auto& host = opt.host_game; !host.empty()) {
            const int port = static_cast<int>(std::strtol(host[1].c_str(), nullptr, 10));
            osc::core::call_start_host_lobby_ui(ui_lua_state.raw(), host[0], port, host[2], host[3],
                                                osc::core::find_map_scenario(host[4]));
        } else {
            const auto& join = opt.join_game;
            osc::core::call_start_join_lobby_ui(ui_lua_state.raw(), join[0], join[1], join[2]);
        }
    } else if (!opt.gpgnet_endpoint.empty()) {
        // /gpgnet: the matchmaking client drives the game (M220a). As Moho's
        // CScApp: link to it, and show gpgnet.lua's screen until it makes a
        // lobby; an endpoint that isn't one ends the run.
        osc::core::call_setup_ui(ui_lua_state.raw());
        if (!osc::lua::gpgnet_attach(opt.gpgnet_endpoint)) {
            spdlog::error("Invalid address:port for connecting to the gpg.net client: \"{}\".",
                          opt.gpgnet_endpoint);
            return 1;
        }
        if (auto r = ui_lua_state.do_string("import('/lua/multiplayer/gpgnet.lua').CreateUI()"); !r)
            spdlog::warn("GPGNet: {}", r.error().message);
    } else {
        // No map: the front end, after SetupUI (the cursor, the skin). A
        // player's starts as Moho's does, with FA's splash screens
        // (uimain.lua's StartSplashScreen, which leaves through
        // EngineStartFrontEndUI). Tests, captures and scripted runs go
        // straight to the main menu, unless a test asks for the splash.
        const bool splash = request.splash || (opt.interactive && !opt.scripted_window &&
                                               !parse_flag(argc, argv, "--auto-skirmish"));
        osc::set_ui_state(splash ? osc::UIState::Splash : osc::UIState::FrontEnd);
        osc::core::call_setup_ui(ui_lua_state.raw());
        if (auto r =
                ui_lua_state.do_string(splash ? "import('/lua/ui/uimain.lua').StartSplashScreen()"
                                              : "EngineStartFrontEndUI()");
            !r)
            spdlog::warn("Front end: {}", r.error().message);
        // Auto-trigger Skirmish: bypass lobby UI, directly launch with sessionConfig
        if (parse_flag(argc, argv, "--auto-skirmish")) {
            ui_lua_state.do_string(R"(
                ForkThread(function()
                    WaitSeconds(2.0)
                    LOG('Auto-skirmish: launching with 1 human + 1 AI...')
                    LaunchSinglePlayerSession({
                        ScenarioFile = '/maps/SCMP_009/SCMP_009_scenario.lua',
                        GameOptions = {
                            ScenarioFile = '/maps/SCMP_009/SCMP_009_scenario.lua',
                        },
                        PlayerOptions = {
                            [1] = {
                                Human = true,
                                PlayerName = 'Player',
                                Faction = 1,
                                Team = 1,
                                StartSpot = 1,
                            },
                            [2] = {
                                Human = false,
                                PlayerName = 'AI: Adaptive',
                                AIPersonality = 'adaptive',
                                Faction = 2,
                                Team = 2,
                                StartSpot = 2,
                            },
                        },
                    })
                end)
            )");
        }
        // Auto-trigger lobby via ButtonSkirmish (tests full lobby flow)
        if (parse_flag(argc, argv, "--auto-lobby")) {
            ui_lua_state.do_string(R"(
                ForkThread(function()
                    WaitSeconds(2.0)
                    LOG('Auto-lobby: triggering ButtonSkirmish...')
                    import('/lua/ui/menus/main.lua').ButtonSkirmish()
                end)
            )");
        }
        spdlog::info("Front-end UI initialized (no --map)");
    }
    return std::nullopt;
}

/// The App's registries and managers the UI's bindings reach through the
/// UI state's registry: beat functions, key maps, FrontEndData, the command
/// line, the game-state manager.
void App::publish_session_objects() {
    // BeatFunctionRegistry for per-frame Lua callbacks (M145b) — outer scope for headless test
    // access
    {
        lua_State* uL = ui_lua_state.raw();
        lua_pushstring(uL, "__osc_beat_registry");
        lua_pushlightuserdata(uL, &beat_registry);
        lua_rawset(uL, LUA_REGISTRYINDEX);
    }

    // Key map registry for hotkey dispatch (M150b) — outer scope for headless test access
    {
        lua_State* uL = ui_lua_state.raw();
        lua_pushstring(uL, "__osc_keymap_registry");
        lua_pushlightuserdata(uL, &keymap_registry);
        lua_rawset(uL, LUA_REGISTRYINDEX);
        lua_pushstring(uL, "__osc_console");
        lua_pushlightuserdata(uL, &console);
        lua_rawset(uL, LUA_REGISTRYINDEX);
        lua_pushstring(uL, "__osc_range_overlays");
        lua_pushlightuserdata(uL, &range_overlays);
        lua_rawset(uL, LUA_REGISTRYINDEX);
    }

    // FrontEndData — cross-state key-value store (M147c)
    {
        lua_State* uL = ui_lua_state.raw();
        lua_pushstring(uL, "__osc_front_end_data");
        lua_pushlightuserdata(uL, &front_end_data);
        lua_rawset(uL, LUA_REGISTRYINDEX);
    }

    // Command-line args for HasCommandLineArg (M147d); the sim's
    // ShouldCreateInitialArmyUnits reads the process's, as Moho's does.
    {
        lua_State* uL = ui_lua_state.raw();
        lua_pushstring(uL, "__osc_cmdline_args");
        lua_pushlightuserdata(uL, &opt.cmdline_args);
        lua_rawset(uL, LUA_REGISTRYINDEX);
        osc::lua::set_process_command_line(&opt.cmdline_args);
    }

    // GameStateManager — outer scope for headless test access (M144b)
    {
        lua_State* uL = ui_lua_state.raw();
        lua_pushstring(uL, "__osc_game_state_mgr");
        lua_pushlightuserdata(uL, &game_state_mgr);
        lua_rawset(uL, LUA_REGISTRYINDEX);
    }
}

void App::reset_ui_state(const std::string* game_mods, const std::vector<std::string>* ui_mods) {
    lua_State* old = ui_lua_state.raw();
    spdlog::info("UI state: a fresh one for the next front end or game");
    // What the old state's scripts built goes while the state still runs:
    // the controls' OnDestroy, then the beat functions.
    if (auto r = ui_lua_state.do_string("moho.control_methods.Destroy(GetFrame(0))"); !r)
        spdlog::warn("UI state: tearing down the controls: {}", r.error().message);
    beat_registry.clear(old);
    // The key map outlives the state, as Moho's does: its actions are
    // console commands, not the state's functions.
    ui_registry = ui::UIControlRegistry{};

    lua::close_net_lobbies(old);    // their sockets close, and their refs go before the state
    lua::reset_session_chat();      // its game's chat not yet delivered goes too
    ui_lua_state = lua::LuaState(); // closes the old state
    ui_store.rebind(ui_lua_state.raw());
    ui_thread_manager.rebind(ui_lua_state.raw());
    if (init_ui_state(game_mods, ui_mods)) spdlog::error("UI state: the new state's init failed");
    publish_session_objects();
    if (instrument_harness) {
        instrument_harness->install_panic_handler(ui_lua_state.raw());
        instrument_harness->install_global_interceptor(ui_lua_state.raw());
        instrument_harness->install_all_method_interceptors(ui_lua_state.raw());
    }
}

std::optional<int> App::start() {
    if (wants_ui_state()) spdlog::info("Dual Lua states initialized (sim_L + ui_L)");
    osc::WorkerPool::instance().set_enabled(opt.workers);

    // Terrain query test
    if (sim_state && sim_state->terrain()) {
        auto* t = sim_state->terrain();
        osc::f32 cx = static_cast<osc::f32>(t->map_width()) / 2;
        osc::f32 cz = static_cast<osc::f32>(t->map_height()) / 2;
        spdlog::info("Terrain test:");
        spdlog::info("  Center ({}, {}): terrain={:.1f}, surface={:.1f}", cx, cz,
                     t->get_terrain_height(cx, cz), t->get_surface_height(cx, cz));
    }

    // Phase 4: Session lifecycle
    if (!opt.map_path.empty()) {
        if (!opt.replay_to_play && !opt.save_to_load) {
            osc::sim::set_cheats_allowed(game_setup.options, prefs.debug_facilities());
        }
        osc::lua::SessionManager session_mgr;
        session_mgr.configure(game_setup);
        auto session_result =
            session_mgr.start_session(*sim_lua_state, vfs, *sim_state, scenario_meta);
        if (!session_result) {
            spdlog::error("Session start failed: {}", session_result.error().message);
            return 1;
        }
        sim_state->set_game_setup(game_setup);
        // Recorded for --record, an interactive game for its LastGame, and
        // a game that will be saved (a loaded one too: its recording grows
        // back to the whole game as it catches up).
        // A save first: its snapshot restored (M208c), or its orders
        // queued, with its command delay, before the recording starts from
        // the sim's.
        // A save first: restored from its snapshot (M208c), else its orders
        // queued, with its command delay, before the recording starts from
        // the sim's. (A restore that fails isn't retried by catching up
        // here, as the game's own load does: a headless load is a test.)
        bool restore = false;
        if (opt.save_to_load) {
            const auto& save = *opt.save_to_load;
            std::string why;
            const Restore result = restore_save(save, why);
            if (result == Restore::Failed) {
                spdlog::error("Saved game '{}': not restored: {}", save.name, why);
                std::printf("LOAD failed tick=%u\n", save.beat);
                return 1;
            }
            restore = result == Restore::Done;
            if (restore) {
                std::printf("LOAD resumed tick=%u\n", sim_state->tick_count());
            } else {
                catch_up.emplace(save.game);
                catch_up->resume(*sim_state);
                spdlog::info("Saved game '{}': catching up to beat {} ({})", save.name, save.beat,
                             why);
            }
        }
        // (a restored game records already, its history adopted)
        if (!restore && (!g_record_path.empty() || opt.interactive || !opt.save_path.empty() ||
                         opt.save_to_load))
            sim_state->set_recording(true);
        if (opt.replay_to_play) {
            if (opt.profile_enabled) {
                enable_profiling();
            }
            const int code = play_replay(*sim_state, *opt.replay_to_play);
            if (opt.profile_enabled) {
                log_profile_summary();
            }
            return code;
        }
    }

    // Binding-coverage report (roadmap M184): runs on the fully booted sim and
    // UI states, then exits.
    if (const std::string coverage_out = parse_string_arg(argc, argv, "--binding-coverage", "");
        !coverage_out.empty()) {
        if (!sim_lua_state) {
            spdlog::error("--binding-coverage needs --map <scenario>");
            return 1;
        }
        return osc::lua::coverage::run_coverage_report(
            sim_lua_state->raw(), ui_lua_state.raw(), vfs, coverage_out,
            parse_string_arg(argc, argv, "--binding-baseline", ""),
            parse_string_arg(argc, argv, "--binding-moho-user", ""));
    }

    if (opt.profile_enabled) {
        enable_profiling();
    }

    publish_session_objects();
    // Moho's IN_InitKeyHandler: retail's key names and default mappings,
    // once; the key map outlives each UI state.
    osc::lua::register_console_commands(console);
    osc::lua::register_session_console_commands(console);
    register_option_commands(console, held_convars, range_overlays);
    if (wants_ui_state()) osc::lua::load_key_mappings(ui_lua_state.raw(), keymap_registry);
    // SetupUI already ran during the UI state's boot above; the initial
    // transitions pass nullptr so it does not run a second time.
    if (!opt.map_path.empty()) {
        game_state_mgr.transition_to(osc::GameState::GAME, nullptr);
        if (sim_lua_state) {
            lua_State* sL = sim_lua_state->raw();
            lua_pushstring(sL, "__osc_game_state_mgr");
            lua_pushlightuserdata(sL, &game_state_mgr);
            lua_rawset(sL, LUA_REGISTRYINDEX);
        }
        // FA's game interface. Headless test modes other than those asking
        // for it keep a bare root frame: they build and inspect their own
        // controls.
        if (!opt.headless || request.world_ui) {
            begin_world_ui(ui_lua_state.raw(), wld_provider);
            finish_world_ui(ui_lua_state.raw(), wld_provider, false, sim_lua_state.get(),
                            sim_state.get(), world_interp.sync);
        }
    } else {
        // No map: start in FRONT_END state (main menu)
        game_state_mgr.transition_to(osc::GameState::FRONT_END, nullptr);
    }

    if (tests) {
        if (auto code = tests->front_end(engine)) return code;
    }

    // Instrumented mode: install SmokeTestHarness for interactive play (M166)
    if (opt.instrument) {
        instrument_harness = std::make_unique<osc::lua::SmokeTestHarness>();
        instrument_harness->activate();
        // Install on ui_L (persistent)
        instrument_harness->install_panic_handler(ui_lua_state.raw());
        instrument_harness->install_global_interceptor(ui_lua_state.raw());
        instrument_harness->install_all_method_interceptors(ui_lua_state.raw());
        // Install on sim_L if it exists
        if (sim_lua_state) {
            instrument_harness->install_panic_handler(sim_lua_state->raw());
            instrument_harness->install_global_interceptor(sim_lua_state->raw());
            instrument_harness->install_all_method_interceptors(sim_lua_state->raw());
        }
        spdlog::info("Instrumented mode active — smoke report on exit");
    }
    return std::nullopt;
}

} // namespace osc::app
