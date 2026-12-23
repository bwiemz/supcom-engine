// The command line: usage and the arguments the application reads (M192
// step 2, moved from app.cpp).

#include "app/app_internal.hpp"
#include "core/log.hpp"
#include "core/version.hpp"
#include "platform/crash_handler.hpp"
#include "platform/engine_settings.hpp"
#include "platform/first_run.hpp"
#include "platform/game_install.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <spdlog/spdlog.h>

namespace osc::app {

namespace {

/// "<x>,<y>" as a point to click; nothing if it isn't one
std::optional<UiClick> parse_point(const char* text) {
    char* end = nullptr;
    UiClick at;
    at.x = std::strtod(text, &end);
    if (end == text || *end != ',') {
        return std::nullopt;
    }
    const char* rest = end + 1;
    at.y = std::strtod(rest, &end);
    if (end == rest || *end != '\0') {
        return std::nullopt;
    }
    return at;
}

/// How many earlier runs' logs a player's game keeps (M228b).
constexpr int kKeptLogs = 5;

/// The options that take the argument after them as their value, whatever
/// it says: the engine's, and the integration runner's own (--render-dump
/// to --mp-slow). Not Moho's /options (/gpgnet): Moho's CFG_GetArgOption
/// passes over one with too few arguments after it, as if it weren't given.
/// Nor --collect-logs, whose zip is optional. (Laid out by hand.)
// clang-format off
constexpr std::string_view kValueOptions[] = {
    "--init", "--fa-path", "--faf-data", "--log", "--map", "--ticks", "--seed", "--difficulty",
    "--ai-armies", "--ai-personality", "--replay", "--watch", "--record", "--load",
    "--post-load-at", "--save", "--save-at", "--user-dir", "--prefs", "--screenshot",
    "--screenshot-frame", "--golden", "--golden-tolerance", "--camera", "--capture-scale",
    "--click", "--click-at", "--mouse", "--fast-match", "--match-telemetry", "--play-for",
    "--play-rate", "--play-until-tick", "--bench", "--bench-scenario", "--render-bench",
    "--render-scene", "--render-frames", "--render-warmup", "--binding-coverage",
    "--binding-baseline", "--binding-moho-user", "--checksum-trace", "--entity-trace",
    "--entity-trace-ticks", "--rng-trace", "--rng-trace-ticks", "--gpgnet", "--lan-game-join",
    "--mp-port", "--lan-game-save", "--lan-game-resume", "--lan-game-quit-at",
    "--lan-game-self-destruct-at", "--render-dump", "--count-marks", "--mp-join", "--mp-frames",
    "--mp-drop-at", "--mp-slow", "--mod", "--allow-lua-error", "--steer-log"
};

constexpr std::string_view kFlagOptions[] = {
    "--help", "--version", "--print-install", "--collect-logs", "--check-mods", "--list-mods",
    "--json", "--simulate-crash", "--ai-skirmish", "--civilians", "--auto-lobby", "--auto-skirmish",
    "--builder-debug", "--campaign-flow-test", "--dump-threads", "--golden-update",
    "--gpgnet-scripted", "--gpu-passes", "--grid-pathing", "--instrument", "--lan-game-host",
    "--legacy-hud", "--load-by-replay", "--load-flow-test", "--loading-screen-test",
    "--mods-flow-lobby", "--mods-flow-test", "--moho-random", "--mp-host", "--no-decals",
    "--no-fog", "--no-sim-thread", "--no-workers", "--outro-flow-test", "--profile",
    "--profile-frames", "--replay-flow-test", "--restart-flow-test", "--scripted-orders",
    "--self-destruct-flow-test", "--tutorial-flow-test", "--ultra-visuals", "--noai",
    "--windowed", "--window", "--size", "--fullscreen", "--maximize", "--position"
};
// clang-format on

/// Moho's CFG_GetArgOption(option, count): the `count` arguments after the
/// first `option`, in any case, that has as many after it; none if no
/// `option` has.
std::vector<std::string> arg_option_values(int argc, char* argv[], std::string_view option,
                                           int count) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const bool same = arg.size() == option.size() &&
                          std::equal(arg.begin(), arg.end(), option.begin(), [](char a, char b) {
                              return std::tolower(static_cast<unsigned char>(a)) ==
                                     std::tolower(static_cast<unsigned char>(b));
                          });
        if (!same || argc - i - 1 < count) continue;
        return {argv + i + 1, argv + i + 1 + count};
    }
    return {};
}

/// A value option given last is refused, logged with its name (true).
bool refuse_missing_value(int argc, char* argv[]) {
    const char* option = option_without_value(argc, argv);
    if (!option) return false;
    spdlog::error("{} needs a value after it", option);
    return true;
}

} // namespace

const char* option_without_value(int argc, char* argv[]) {
    // Each scanner takes the argument after its option, so only the last
    // can go without one
    if (argc < 2) return nullptr;
    const std::string_view last = argv[argc - 1];
    const auto* found = std::find(std::begin(kValueOptions), std::end(kValueOptions), last);
    return found != std::end(kValueOptions) ? argv[argc - 1] : nullptr;
}

std::vector<std::string> unknown_options(int argc, char* argv[]) {
    std::vector<std::string> unknown;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (std::find(std::begin(kValueOptions), std::end(kValueOptions), arg) !=
            std::end(kValueOptions)) {
            ++i; // skip its value
            continue;
        }
        if (!arg.starts_with("--")) continue;
        // Case-insensitive match covers Moho's --windowed / --noai aliases too.
        const bool known_flag =
            std::any_of(std::begin(kFlagOptions), std::end(kFlagOptions), [&](std::string_view f) {
                return arg.size() == f.size() &&
                       std::equal(arg.begin(), arg.end(), f.begin(), [](char a, char b) {
                           return std::tolower(static_cast<unsigned char>(a)) ==
                                  std::tolower(static_cast<unsigned char>(b));
                       });
            });
        if (!known_flag) unknown.emplace_back(arg);
    }
    return unknown;
}

void print_usage() {
    // The option table is laid out by hand.
    // clang-format off
    std::cout << osc::core::version_line() << "\n"
              << "Open-source engine reimplementation for Supreme Commander: "
                 "Forged Alliance\n\n"
              << "Usage:\n"
              << "  opensupcom [options]\n\n"
              << "Options:\n"
              << "  --init <path>      Path to init.lua / init_faf.lua\n"
              << "  --fa-path <path>   Path to FA installation directory\n"
              << "  --faf-data <path>  Path to FAF data directory\n"
              << "  --print-install    Show which FA install would be used and exit\n"
              << "  --check-mods [mod ...]  Check the installed mods, or those named (a uid,\n"
              << "                     a mod's folder or archive on disk, or its /mods path),\n"
              << "                     as a game reads them: mod_info.lua, hooks, blueprints\n"
              << "                     and sound banks. Print a report (no window) and exit\n"
              << "                     1 on an error, 0 on warnings alone\n"
              << "  --list-mods        List the installed mods and exit\n"
              << "  --json             With --check-mods or --list-mods: the report as JSON\n"
              << "  --screenshot <png> Render on a fixed clock, save frame N, exit\n"
              << "  --match-telemetry <file>  Write the match's statistics (each army's\n"
              << "                     economy, units and kills every 30 game seconds)\n"
              << "                     as JSON Lines\n"
              << "  --fast-match <ticks>  Play a game started as a player's is (/hostgame,\n"
              << "                     the lobby) offscreen and unpaced: a sim tick a\n"
              << "                     frame, few frames drawn; exit after that many ticks\n"
              << "  --screenshot-frame <N>  Frame to capture (default 120)\n"
              << "  --camera <x>,<z>,<zoom> Initial camera target and zoom\n"
              << "  --capture-scale <s> Capture as a display at scale s draws it: the UI\n"
              << "                     at the capture's size, its pixels s times it\n"
              << "  --legacy-hud       Draw the C++ HUD placeholders over FA's game interface\n"
              << "  --prefs <path>     Game.prefs to use (default: the user's config dir;\n"
              << "                     tests and captures keep preferences in memory)\n"
              << "  --golden <name>    Capture like --screenshot, compare to golden image\n"
              << "  --golden-update    Record the golden image instead of comparing\n"
              << "  --click <label>    Click the button so labelled once it takes a click;\n"
              << "                     repeat for the next (captures of retail's menus)\n"
              << "  --click-at <x>,<y> Click that point, a frame after the click before;\n"
              << "                     in turn with --click (a scrollbar's track, say)\n"
              << "  --mouse \"<when> <verb> <what>\"  A player's mouse, a step at a time:\n"
              << "                     <when> a frame (as --screenshot-frame counts) or t<tick>;\n"
              << "                     move <x>,<y> (pixels) or w<x>,<z> (the ground there),\n"
              << "                     press|release left|right|middle|shift|ctrl|alt.\n"
              << "                     Steps go in turn; one held stays held\n"
              << "  --binding-coverage <file>  Report engine API the scripts call but\n"
              << "                     the engine lacks (needs --map)\n"
              << "  --binding-baseline <file>  With --binding-coverage: fail on gaps\n"
              << "                     not listed in this baseline\n"
              << "  --binding-moho-user <file>  With --binding-coverage: Moho's user-state\n"
              << "                     functions, each a gap where the UI state lacks it\n"
              << "  --dump-threads     At exit, list where each sim script thread waits\n"
              << "  --ai-armies <n>    With --ai-skirmish: number of AI armies (default 2)\n"
              << "  --map <vfs-path>   VFS path to *_scenario.lua (a campaign operation's\n"
              << "                     launches as the campaign does)\n"
              << "  --mod <uid|path>   With --map: the game plays with this mod (repeat for\n"
              << "                     more), an installed mod's uid or a mod's folder, .zip\n"
              << "                     or .scd (mounted at /mods/<name>); the mods it requires\n"
              << "                     join it. They replace the player's selected mods for\n"
              << "                     that game. Without --map, or with a replay or saved\n"
              << "                     game, a mod's path is only mounted\n"
              << "  --civilians        With --map: the map's civilian armies play, as in a\n"
              << "                     lobby's game. Forged Alliance's own /map leaves them out\n"
              << "  --difficulty <1-3> A campaign operation's difficulty (default 2)\n"
              << "  --ticks <n>        Number of sim ticks to run (default: 100)\n"
              << "  --seed <n>         The game's random seed (default: fixed for tests and\n"
              << "                     headless runs, fresh for an interactive game)\n"
              << "  --checksum-trace <f>  Write each tick's sync checksum and its parts\n"
              << "  --entity-trace <f>    Write every entity's synced state each tick\n"
              << "  --entity-trace-ticks <from>-<to>  ...only for these ticks\n"
              << "  --rng-trace <f>       Write each random draw and the script that made it\n"
              << "  --rng-trace-ticks <from>-<to>  ...only for these ticks\n"
              << "  --record <file>    Record the game as a replay, written when the run ends\n"
              << "  --watch <file>     Watch a replay in the game\n"
              << "  --user-dir <dir>   Replays and saved games folder (default: FA's user folder\n"
              << "                     for an interactive game, else a temporary one)\n"
              << "  --replay-flow-test Offscreen: open the first listed replay as retail's\n"
              << "                     replay dialog does, and watch it to its end\n"
              << "  --load-flow-test   Offscreen: load the first listed saved game as retail's\n"
              << "                     Load dialog does, play on, and save it again\n"
              << "  --mods-flow-test   Offscreen: a skirmish with the player's mods, launched\n"
              << "                     as retail's lobby launches one, reporting what they did\n"
              << "  --mods-flow-lobby  ...through retail's lobby, picking Resource Rich in its\n"
              << "                     mod manager with a player's clicks\n"
              << "  --self-destruct-flow-test Offscreen: a skirmish whose player, on ARMY_2,\n"
              << "                     self-destructs their commander as Ctrl-K does\n"
              << "  --restart-flow-test Offscreen: a skirmish restarted as its game menu's\n"
              << "                     Restart Game does, starting again from its launch\n"
              << "  --loading-screen-test Offscreen: a skirmish launched from the front end,\n"
              << "                     then its saved game loaded, each drawing its loading\n"
              << "                     movie as its world loads (the save's as it restores)\n"
              << "  --campaign-flow-test Offscreen: the campaign through retail's screens, from\n"
              << "                     the main menu through X1CA_001 to X1CA_002's briefing\n"
              << "  --tutorial-flow-test Offscreen: the tutorial from operation select, through\n"
              << "                     its first missions\n"
              << "  --outro-flow-test  Offscreen: X1CA_006 won, the outro movies, then the\n"
              << "                     credits from operation select\n"
              << "  --replay <file>    Play a recorded game headlessly, checking every tick's\n"
              << "                     checksum against the recording (exit 1 on divergence)\n"
              << "  --load <file>      Load a saved game: with --ticks or --ai-skirmish it\n"
              << "                     restores its snapshot (or catches up; exit 1 on\n"
              << "                     divergence) headlessly and plays on; else the game\n"
              << "                     opens it\n"
              << "  --load-by-replay   ...catching up from its history even with a snapshot\n"
              << "  --save <file> --save-at <tick>  Headless: save the game after that tick\n"
              << "  --scripted-orders  With --ai-skirmish: army 1 also takes a player's\n"
              << "                     orders (moves, pauses, fire states, stops), and one\n"
              << "                     more just before --save-at's save\n"
              << "  --allow-lua-error <text>  In a test mode: a script error whose message\n"
              << "                     holds the text is not a failure\n"
              << "  --bench <file>     With --ticks, --ai-skirmish or --fast-match: write\n"
              << "                     each tick's time and the game's checksum as JSON\n"
              << "                     (tools/bench.py); with --profile, the profile too\n"
              << "                     (each zone's own time, Lua functions, engine calls)\n"
              << "  --bench-scenario <name>  The --bench run's scenario, named in its report\n"
              << "  --render-bench <file>  With --load: render a scene of the saved game\n"
              << "                     offscreen at 1920x1080 and write its frames' figures\n"
              << "                     as JSON (M223b; tools/bench.py)\n"
              << "  --render-scene <battle|late|strategic>  The scene (default battle)\n"
              << "  --render-frames <n> --render-warmup <n>  Frames measured (default 600),\n"
              << "                     after the warm-up's (default 120)\n"
              << "  --gpu-passes       With --render-bench: also time each pass on the GPU\n"
              << "                     (the timestamps between passes add to the frame's time)\n"
              << "  --profile          Enable performance profiling (prints summary at exit)\n"
              << "  --profile-frames   Profile the frames, the sim left on its own thread\n"
              << "  --no-sim-thread    Run the sim's ticks on the main thread (OE-134)\n"
              << "  --no-workers       The sim's work on its own thread alone, not the worker pool\n"
              << "  --play-for <secs>  Close after this long in a game; log its frame times\n"
              << "  --play-rate <n>    ...played at game speed n (Moho's sim rate: 10 is 10x)\n"
              << "  --play-until-tick <n>  ...and closed at game tick n, or when the game is won\n"
              << "  --instrument       Interactive instrumented mode (smoke report on exit)\n"
              << "  --log <file>       Write the log there (default: a player's game logs to\n"
              << "                     the user's state folder, anything else to ./opensupcom.log)\n"
              << "  --collect-logs [zip]  Zip the logs, crash reports and settings for a bug\n"
              << "                     report, and exit\n"
              << "  --simulate-crash   Crash on purpose, to check crash reports\n"
              << "  --ultra-visuals    Enable optional Ultra visual fidelity preset (4K soft shadows,\n"
              << "                     16x anisotropy, extended LOD/VFX distances, and FXAA)\n"
              << "  --version          Print the version and exit\n"
              << "  --help             Show this help message\n";
    // clang-format on
}

osc::lua::InitConfig parse_args(int argc, char* argv[], const TestModes* tests,
                                const std::optional<fs::path>& chosen) {
    // A value option given last, read as not given, would leave the search
    // to find another install than the one asked for
    if (refuse_missing_value(argc, argv)) std::exit(1);

    osc::platform::GameInstallHints hints;
    bool print_install = false;

    for (int i = 1; i < argc; i++) {
        auto take_path = [&](std::optional<osc::fs::path>& out) {
            const char* value = argv[++i];
            if (*value) out = value; // "" means "not given"
        };
        if (std::strcmp(argv[i], "--init") == 0 && i + 1 < argc) {
            take_path(hints.init_file);
        } else if (std::strcmp(argv[i], "--fa-path") == 0 && i + 1 < argc) {
            take_path(hints.fa_path);
        } else if (std::strcmp(argv[i], "--faf-data") == 0 && i + 1 < argc) {
            take_path(hints.faf_data_path);
        } else if (std::strcmp(argv[i], "--print-install") == 0) {
            print_install = true;
        } else if (std::strcmp(argv[i], "--help") == 0) {
            print_usage();
            if (tests) tests->print_usage();
            std::exit(0);
        }
    }

    // The folder the player chose when nothing was found (M228a): the last
    // place looked
    const auto env = osc::platform::system_env();
    hints.chosen_fa_path =
        chosen
            ? chosen
            : osc::platform::load_engine_settings(osc::platform::engine_settings_path(env)).fa_path;
    auto search = osc::platform::locate_game_install(hints, env);

    if (print_install) {
        if (search.install) {
            std::cout << "source="    << search.install->source << "\n"
                      << "fa_path="   << search.install->fa_path.string() << "\n"
                      << "init_file=" << search.install->init_file.string() << "\n"
                      << "faf_data="  << search.install->faf_data_path.string() << "\n";
        } else {
            std::cout << "No Supreme Commander: Forged Alliance installation found.\n";
        }
        for (const auto& where : search.searched) {
            std::cout << "searched " << where << "\n";
        }
        std::exit(search.install ? 0 : 1);
    }

    osc::lua::InitConfig config;
    if (search.install) {
        config.fa_path = search.install->fa_path;
        config.init_file = search.install->init_file;
        config.faf_data_path = search.install->faf_data_path;
        spdlog::info("Game install ({}): {}", search.install->source,
                     config.fa_path.string());
    } else {
        for (const auto& where : search.searched) {
            spdlog::info("Searched for FA: {}", where);
        }
    }
    return config;
}

bool may_ask_player(const Options& opt) {
    return opt.interactive && !opt.scripted_window;
}

void open_run_log(const Options& opt, std::string_view explicit_log) {
    const auto arm_crash_dir = [&](const fs::path& log_file) {
        if (!may_ask_player(opt)) return;
        const auto env = osc::platform::system_env();
        osc::platform::set_crash_report_dir(osc::platform::engine_crash_dir(env),
                                            std::string(osc::core::version_line()) +
                                                "\nLog: " + log_file.string());
    };
    if (osc::log::file_open()) {
        arm_crash_dir(explicit_log.empty() ? fs::path("opensupcom.log") : fs::path(explicit_log));
        return;
    }
    if (may_ask_player(opt)) {
        const auto env = osc::platform::system_env();
        const auto file = osc::platform::engine_log_file(env);
        std::error_code ec;
        fs::create_directories(file.parent_path(), ec);
        osc::log::rotate(file, kKeptLogs);
        if (osc::log::open_file(file)) {
            spdlog::info("Log: {}", file.string());
            arm_crash_dir(file);
            return;
        }
    }
    osc::log::open_file("opensupcom.log");
}

std::optional<fs::path> first_run_find_fa() {
    auto prompter = osc::platform::make_native_prompter();
    if (!prompter) {
        spdlog::warn("No dialog to ask where FA is with (Linux: install zenity or kdialog)");
        return std::nullopt;
    }
    const auto env = osc::platform::system_env();
    const auto settings = osc::platform::engine_settings_path(env);
    const auto result =
        osc::platform::ask_for_fa_install(*prompter, settings, osc::platform::home_dir(env));
    if (!result.fa_path) return std::nullopt;
    spdlog::info("FA folder chosen: {}", result.fa_path->string());
    if (!result.saved)
        spdlog::warn("Couldn't save it in {}: the next start will ask again", settings.string());
    return result.fa_path;
}

osc::u32 parse_ticks_arg(int argc, char* argv[]) {
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--ticks") == 0 && i + 1 < argc) {
            char* end = nullptr;
            long val = std::strtol(argv[++i], &end, 10);
            if (end == argv[i] || val < 0 || val > 1'000'000) {
                spdlog::error("Invalid --ticks value: {}", argv[i]);
                std::exit(1);
            }
            return static_cast<osc::u32>(val);
        }
    }
    return 0; // 0 = no explicit tick count → windowed mode
}

std::string parse_map_arg(int argc, char* argv[]) {
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--map") == 0 && i + 1 < argc) {
            return argv[++i];
        }
    }
    return {};
}

bool parse_flag(int argc, char* argv[], const char* flag) {
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], flag) == 0) return true;
    }
    return false;
}

std::string parse_string_arg(int argc, char* argv[], const char* flag, const char* default_val) {
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], flag) == 0 && i + 1 < argc) {
            return argv[++i];
        }
    }
    return default_val;
}

std::optional<Options> parse_options(int argc, char* argv[], const TestRequest& request) {
    if (refuse_missing_value(argc, argv)) return std::nullopt;
    Options o;
    o.map_path = parse_map_arg(argc, argv);
    o.tick_count = parse_ticks_arg(argc, argv);
    // --replay <file>: play a recorded game (its setup names the map).
    if (const auto replay_arg = parse_string_arg(argc, argv, "--replay", ""); !replay_arg.empty()) {
        o.replay_to_play = load_replay(replay_arg);
        if (!o.replay_to_play) return std::nullopt;
        o.map_path = o.replay_to_play->setup.scenario;
    }
    o.scripted_orders = parse_flag(argc, argv, "--scripted-orders");
    o.load_by_replay = parse_flag(argc, argv, "--load-by-replay");
    o.bench_report = parse_string_arg(argc, argv, "--bench", "");
    o.bench_scenario = parse_string_arg(argc, argv, "--bench-scenario", "");
    o.render_bench_report = parse_string_arg(argc, argv, "--render-bench", "");
    o.render_scene = parse_string_arg(argc, argv, "--render-scene", "battle");
    o.gpu_passes = parse_flag(argc, argv, "--gpu-passes");
    o.render_frames = static_cast<u32>(
        std::strtoul(parse_string_arg(argc, argv, "--render-frames", "600").c_str(), nullptr, 10));
    o.render_warmup = static_cast<u32>(
        std::strtoul(parse_string_arg(argc, argv, "--render-warmup", "120").c_str(), nullptr, 10));
    // Scripted runs of the windowed loop: offscreen, silent, fixed clock.
    // --watch <file>: open a replay in the game, as the replay dialog does.
    // --replay-flow-test: the dialog's own path (the first replay
    // GetSpecialFiles lists), played to its end offscreen.
    o.watch_path = parse_string_arg(argc, argv, "--watch", "");
    o.replay_flow_test = parse_flag(argc, argv, "--replay-flow-test");
    // --load-flow-test: the Load dialog's path (the first saved game
    // GetSpecialFiles lists), caught up and saved again, offscreen.
    o.load_flow_test = parse_flag(argc, argv, "--load-flow-test");
    // --mods-flow-test: a skirmish with the player's mods (M221b).
    o.mods_flow_test = parse_flag(argc, argv, "--mods-flow-test");
    // --self-destruct-flow-test: the player, on ARMY_2, self-destructs.
    o.self_destruct_flow_test = parse_flag(argc, argv, "--self-destruct-flow-test");
    // --restart-flow-test: a skirmish restarted from its game menu (#811).
    o.restart_flow_test = parse_flag(argc, argv, "--restart-flow-test");
    // --loading-screen-test: a skirmish's load and its saved game's draw the
    // loading screen as they load.
    o.loading_screen_test = parse_flag(argc, argv, "--loading-screen-test");
    // --campaign-flow-test: the campaign through retail's screens (M209b).
    o.campaign_flow_test = parse_flag(argc, argv, "--campaign-flow-test");
    // --tutorial-flow-test: the same screens to the tutorial, played a while.
    o.tutorial_flow_test = parse_flag(argc, argv, "--tutorial-flow-test");
    // --outro-flow-test: the campaign's end, its outro movies and credits.
    o.outro_flow_test = parse_flag(argc, argv, "--outro-flow-test");
    o.campaign_flow_test = o.campaign_flow_test || o.tutorial_flow_test || o.outro_flow_test;
    o.mods_flow_lobby = parse_flag(argc, argv, "--mods-flow-lobby"); // (M221c)
    // --click <label>, --click-at <x>,<y>, repeatable: where a player
    // clicks, in order
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--click") == 0) {
            o.clicks.push_back({argv[++i]});
        } else if (std::strcmp(argv[i], "--click-at") == 0) {
            const auto at = parse_point(argv[++i]);
            if (!at) {
                spdlog::error("--click-at {}: give a point as <x>,<y>", argv[i]);
                return std::nullopt;
            }
            o.clicks.push_back(*at);
        } else if (std::strcmp(argv[i], "--mouse") == 0) {
            auto step = parse_mouse_step(argv[++i]);
            if (!step) {
                spdlog::error("--mouse '{}': give a step as '<frame>|t<tick> move "
                              "<x>,<y>|w<x>,<z>' or '<frame>|t<tick> press|release "
                              "left|right|middle|shift|ctrl|alt'",
                              argv[i]);
                return std::nullopt;
            }
            o.mouse.push_back(std::move(*step));
        }
    }
    // --lan-game-host / --lan-game-join <address> (--mp-port <port>): two
    // processes play retail's LAN lobby to a game.
    o.lan_game_host = parse_flag(argc, argv, "--lan-game-host");
    o.lan_game_join = parse_string_arg(argc, argv, "--lan-game-join", "");
    if (const auto port = parse_string_arg(argc, argv, "--mp-port", "");
        !port.empty() && port.size() <= 5 &&
        port.find_first_not_of("0123456789") == std::string::npos)
        o.lan_game_port = static_cast<u16>(std::clamp(std::stoi(port), 1, 65535));
    o.lan_game_save = parse_string_arg(argc, argv, "--lan-game-save", "");
    o.lan_game_resume = parse_string_arg(argc, argv, "--lan-game-resume", "");
    if (o.load_by_replay && !o.lan_game_resume.empty()) {
        // A network game resumes only from each player's own restored copy
        // (OE-128), never caught up alone: its load can't honour the flag
        spdlog::error("--load-by-replay: --lan-game-resume's network game resumes only from "
                      "each player's restored copy");
        return std::nullopt;
    }
    o.sim_thread = !parse_flag(argc, argv, "--no-sim-thread");
    o.workers = !parse_flag(argc, argv, "--no-workers");
    o.play_for = std::strtod(parse_string_arg(argc, argv, "--play-for", "0").c_str(), nullptr);
    {
        const std::string rate = parse_string_arg(argc, argv, "--play-rate", "0");
        std::from_chars(rate.data(), rate.data() + rate.size(), o.play_rate);
        const std::string until = parse_string_arg(argc, argv, "--play-until-tick", "0");
        std::from_chars(until.data(), until.data() + until.size(), o.play_until_tick);
    }

    // --lan-game-quit-at <tick>: the joiner leaves the game then (M218e)
    if (const auto quit = parse_string_arg(argc, argv, "--lan-game-quit-at", "");
        !quit.empty() && quit.size() <= 6 &&
        quit.find_first_not_of("0123456789") == std::string::npos)
        o.lan_game_quit_at = static_cast<u32>(std::stoi(quit));
    // --lan-game-self-destruct-at <tick>: the joiner self-destructs its commander then
    if (const auto at = parse_string_arg(argc, argv, "--lan-game-self-destruct-at", "");
        !at.empty() && at.size() <= 6 && at.find_first_not_of("0123456789") == std::string::npos)
        o.lan_game_self_destruct_at = static_cast<u32>(std::stoi(at));
    // /hostgame and /joingame (Moho's): a lobby at once
    o.host_game = arg_option_values(argc, argv, "/hostgame", 5);
    o.join_game = arg_option_values(argc, argv, "/joingame", 3);
    // /gpgnet host:port (Moho's spelling, as FAF's client passes it)
    o.gpgnet_endpoint = parse_string_arg(argc, argv, "/gpgnet", "");
    if (o.gpgnet_endpoint.empty()) o.gpgnet_endpoint = parse_string_arg(argc, argv, "--gpgnet", "");
    o.gpgnet_scripted = !o.gpgnet_endpoint.empty() && parse_flag(argc, argv, "--gpgnet-scripted");
    o.scripted_window = request.windowed || o.replay_flow_test || o.load_flow_test ||
                        o.mods_flow_test || o.self_destruct_flow_test || o.restart_flow_test ||
                        o.campaign_flow_test || o.loading_screen_test || !o.clicks.empty() ||
                        !o.mouse.empty() || o.lan_game_test() || o.gpgnet_scripted;
    o.no_fog = parse_flag(argc, argv, "--no-fog");
    o.legacy_hud = parse_flag(argc, argv, "--legacy-hud");
    o.no_decals = parse_flag(argc, argv, "--no-decals");
    o.ultra_visuals = parse_flag(argc, argv, "--ultra-visuals");
    if (!o.ultra_visuals) {
        if (const char* env = std::getenv("OSC_ULTRA_VISUALS")) {
            o.ultra_visuals =
                (env[0] == '1' || env[0] == 't' || env[0] == 'T' || env[0] == 'y' || env[0] == 'Y');
        }
    }
    o.profile_enabled = parse_flag(argc, argv, "--profile");
    o.profile_frames = parse_flag(argc, argv, "--profile-frames");
    if (o.profile_frames) o.profile_enabled = true;
    o.ai_skirmish = parse_flag(argc, argv, "--ai-skirmish");
    o.civilians = parse_flag(argc, argv, "--civilians");
    o.instrument = parse_flag(argc, argv, "--instrument");
    o.builder_debug = parse_flag(argc, argv, "--builder-debug");
    o.ai_personality = parse_string_arg(argc, argv, "--ai-personality", "adaptive");
    // --ai-armies <n>: how many of the scenario's armies play (all AI).
    if (const auto n = parse_string_arg(argc, argv, "--ai-armies", ""); !n.empty()) {
        o.ai_army_count = static_cast<size_t>(std::max(1, std::atoi(n.c_str())));
    }

    // The command line, for HasCommandLineArg (M147d) and GetCommandLineArg
    for (int i = 1; i < argc; ++i) o.cmdline_args.emplace_back(argv[i]);

    // A checked run: headless, and its exit code is the checks' result (a
    // test mode, or an AI game whose script errors count).
    o.any_test = request.headless || o.ai_skirmish;
    o.headless = (o.tick_count > 0) || o.any_test || o.replay_to_play.has_value();

    o.match_telemetry_path = parse_string_arg(argc, argv, "--match-telemetry", "");
    // --fast-match <ticks>: a player's game, offscreen and as fast as it goes
    o.fast_match_ticks = static_cast<osc::u32>(
        std::strtoul(parse_string_arg(argc, argv, "--fast-match", "0").c_str(), nullptr, 10));
    o.silent_capture = !parse_string_arg(argc, argv, "--screenshot", "").empty() ||
                       !parse_string_arg(argc, argv, "--golden", "").empty() || o.scripted_window ||
                       o.fast_match_ticks > 0;
    // --seed N: the game's random seed (weapon spread, scripts' Random and
    // math.random). Runs that must repeat default to a fixed one.
    o.seed_arg = parse_string_arg(argc, argv, "--seed", "");
    o.reproducible_run = o.headless || o.scripted_window || o.silent_capture;
    o.interactive = !o.headless && parse_string_arg(argc, argv, "--screenshot", "").empty() &&
                    parse_string_arg(argc, argv, "--golden", "").empty() && o.fast_match_ticks == 0;
    // --load <file>: a saved game. A headless run (--ticks, --ai-skirmish)
    // catches it up and plays on; else the window opens it.
    o.load_path = parse_string_arg(argc, argv, "--load", "");
    if (!o.load_path.empty() && o.headless) {
        sim::SavedGame save;
        if (lua::read_saved_game(o.load_path, save) != sim::SaveLoadError::None)
            return std::nullopt;
        o.map_path = save.game.setup.scenario;
        o.save_to_load = std::move(save);
        o.load_path.clear();
    }
    o.post_load_at = static_cast<u32>(
        std::strtoul(parse_string_arg(argc, argv, "--post-load-at", "0").c_str(), nullptr, 10));
    // --save <file> --save-at <tick>: save the game after that tick.
    o.save_path = parse_string_arg(argc, argv, "--save", "");
    {
        const std::string at = parse_string_arg(argc, argv, "--save-at", "0");
        for (size_t from = 0; from <= at.size();) {
            const size_t comma = std::min(at.find(',', from), at.size());
            const auto tick =
                static_cast<u32>(std::strtoul(at.substr(from, comma - from).c_str(), nullptr, 10));
            if (tick > 0) o.save_ticks.push_back(tick);
            from = comma + 1;
        }
        std::sort(o.save_ticks.begin(), o.save_ticks.end());
        o.save_at = o.save_ticks.empty() ? 0 : o.save_ticks.front();
    }
    // --mod <uid or path>, repeatable: the mods a new game --map starts
    // plays with, in place of the player's selection. Anywhere else a mod on
    // disk is only mounted -- the lobby's mod manager lists it, a recording
    // made with it finds it -- and a uid, which would pick nothing, is refused.
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--mod") == 0) o.mods.push_back(lua::mod_arg(argv[++i]));
    }
    if (const std::string wrong = lua::check_mod_args(o.mods); !wrong.empty()) {
        spdlog::error("{}", wrong);
        return std::nullopt;
    }
    const bool recorded =
        o.replay_to_play || o.save_to_load || !o.watch_path.empty() || !o.load_path.empty();
    o.mods_picked = !o.mods.empty() && !o.map_path.empty() && !recorded;
    for (const auto& mod : o.mods) {
        if (o.mods_picked || !mod.path.empty()) continue;
        if (recorded) {
            spdlog::error("--mod {}: a replay or saved game plays with the mods it was recorded "
                          "with; --mod can only mount a mod's folder or archive for it",
                          mod.given);
        } else {
            spdlog::error("--mod {}: a uid picks the mods of a game --map starts; the front end "
                          "and its lobby play with the player's selected mods",
                          mod.given);
        }
        return std::nullopt;
    }
    const bool windowed_run = o.fast_match_ticks > 0 || o.play_for > 0;
    if (!o.save_path.empty() && (o.save_at == 0 || (!o.headless && !windowed_run))) {
        // A headless run saves after a tick: its checks run after each one.
        spdlog::error("--save needs --save-at <tick> (1 or more), and --ticks, --ai-skirmish, "
                      "--fast-match or --play-for");
        return std::nullopt;
    }
    return o;
}

std::vector<std::string> check_mods_names(int argc, char* argv[]) {
    std::vector<std::string> names;
    bool after = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (std::find(std::begin(kValueOptions), std::end(kValueOptions), arg) !=
            std::end(kValueOptions)) {
            ++i; // its value
        } else if (arg == "--check-mods") {
            after = true;
        } else if (after && !arg.starts_with("--")) {
            names.emplace_back(arg);
        }
    }
    return names;
}

/// A test mode's flag given to the game (the integration runner has them),
/// or null.
const char* test_mode_flag(int argc, char* argv[]) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const bool test = arg.size() > 7 && arg.starts_with("--") && arg.ends_with("-test") &&
                          arg != "--replay-flow-test" && arg != "--load-flow-test" &&
                          arg != "--mods-flow-test" && arg != "--self-destruct-flow-test" &&
                          arg != "--restart-flow-test" && arg != "--campaign-flow-test" &&
                          arg != "--tutorial-flow-test" && arg != "--outro-flow-test" &&
                          arg != "--loading-screen-test";
        if (test || arg == "--render-dump" || arg == "--mp-host" || arg == "--mp-join")
            return argv[i];
    }
    return nullptr;
}

} // namespace osc::app
