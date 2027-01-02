#include "lua/special_files.hpp"

#include "lua/arg_count.hpp"
#include "lua/enum_args.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/mp_net_state.hpp"
#include "lua/selection_sets.hpp"
#include "platform/executable.hpp"
#include "platform/paths.hpp"
#include "platform/secrets.hpp"
#include "sim/build_info.hpp"
#include "sim/lua_bytes.hpp"
#include "sim/replay.hpp"
#include "sim/saved_game.hpp"
#include "sim/lua_sim.hpp"
#include "sim/sim_state.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <ctime>
#include <fstream>
#include <iterator>
#include <string_view>
#include <system_error>

namespace osc::lua {

namespace fs = std::filesystem;

namespace {

constexpr const char* kRegistryKey = "__osc_special_files";

constexpr SpecialFiles::Type kTypes[] = {
    {"Replay", "replays", "oscreplay"},
    {"SaveGame", "savegames", "oscsave"},
    // A campaign's saves sit with the others, under their own extension, as
    // Moho keeps them (its save-game folder, USER_GetCampaignSaveExt).
    {"CampaignSave", "savegames", "osccampaignsave"},
};

const SpecialFiles::Type* check_type(lua_State* L, int idx) {
    const auto* type = SpecialFiles::find_type(luaL_checkstring(L, idx));
    if (!type) luaL_error(L, "unknown special file type '%s'", lua_tostring(L, idx));
    return type;
}

/// The file a (profile, base name, type) triple names, or empty when the
/// names aren't plain or there is no SpecialFiles.
fs::path file_of(lua_State* L, int first) {
    auto* files = get_special_files(L);
    const char* profile = luaL_checkstring(L, first);
    const char* base = luaL_checkstring(L, first + 1);
    const auto* type = check_type(L, first + 2);
    return files ? files->path(*type, profile, base) : fs::path();
}

void set_field(lua_State* L, const char* key, double value) {
    lua_pushstring(L, key);
    lua_pushnumber(L, value);
    lua_rawset(L, -3);
}

/// GetSpecialFiles(type) -> {directory = ".../replays/", extension =
/// "oscreplay", files = {[profile] = {base names}}}
int l_GetSpecialFiles(lua_State* L) {
    const auto* type = check_type(L, 1);
    auto* files = get_special_files(L);
    lua_newtable(L);
    lua_pushstring(L, "directory");
    std::string dir = files ? files->directory(*type).generic_string() : std::string();
    if (!dir.empty() && dir.back() != '/') dir += '/';
    lua_pushstring(L, dir.c_str());
    lua_rawset(L, -3);
    lua_pushstring(L, "extension");
    lua_pushstring(L, type->extension);
    lua_rawset(L, -3);
    lua_pushstring(L, "files");
    lua_newtable(L);
    if (files) {
        for (const auto& [profile, names] : files->list(*type)) {
            lua_pushstring(L, profile.c_str());
            lua_newtable(L);
            int i = 1;
            for (const auto& name : names) {
                lua_pushstring(L, name.c_str());
                lua_rawseti(L, -2, i++);
            }
            lua_rawset(L, -3);
        }
    }
    lua_rawset(L, -3);
    return 1;
}

/// A number as gpg's ParseNum reads one: a sign, then 0x for hex or a leading
/// 0 for octal.
bool parse_type_number(std::string_view text, int& value) {
    const bool negative = text.starts_with('-');
    if (negative) {
        text.remove_prefix(1);
    }
    u32 base = 10;
    if (text.starts_with("0x")) {
        base = 16;
        text.remove_prefix(2);
    } else if (text.starts_with('0')) {
        base = 8;
    }
    if (text.empty()) {
        return false;
    }
    u32 number = 0;
    for (const char c : text) {
        const u32 digit = c >= '0' && c <= '9'   ? static_cast<u32>(c - '0')
                          : c >= 'a' && c <= 'z' ? static_cast<u32>(c - 'a' + 10)
                                                 : base;
        if (digit >= base) {
            return false;
        }
        number = number * base + digit;
    }
    value = static_cast<int>(negative ? 0u - number : number);
    return true;
}

/// ESpecialFileType's lexical form as gpg's REnumType::SetLexical reads it:
/// names or numbers joined by | and or'ed. Screenshot has no name.
bool parse_special_file_type(std::string_view text, int& type) {
    static constexpr std::array<std::string_view, 3> kNames{"SaveGame", "Replay", "CampaignSave"};
    static constexpr std::array<int, 3> kValues{0, 1, 3};
    type = 0;
    for (;;) {
        const std::size_t bar = text.find('|');
        std::string_view token = text.substr(0, bar);
        if (token.starts_with("SFT_")) {
            token.remove_prefix(4);
        }
        int value = 0;
        if (const int name = parse_enum(token, "", kNames); name >= 0) {
            value = kValues[name];
        } else if (!parse_type_number(token, value)) {
            return false;
        }
        type |= value;
        if (bar == std::string_view::npos) {
            return true;
        }
        text.remove_prefix(bar + 1);
    }
}

/// GetSpecialFolder(type) -> the folder a special file type's profiles sit
/// in, as GetSpecialFiles' `directory` gives it (Moho's USER_Get*Dir: with
/// a trailing separator). Screenshot is Moho's fourth type: its folder is
/// made as it is asked for, as Moho's USER_GetScreenshotDir does; the engine
/// writes no screenshots there.
int l_GetSpecialFolder(lua_State* L) {
    if (lua_gettop(L) != 1) {
        return arg_count_error(L, "string GetSpecialFolder(string type)", 1, lua_gettop(L));
    }
    const char* name = lua_tostring(L, 1);
    if (!name) {
        return arg_type_error(L, 1, "string");
    }
    int which = 0;
    if (!parse_special_file_type(name, which)) {
        return luaL_error(L, "Invalid special file type %s", name);
    }
    static constexpr std::array<std::string_view, 4> kNames{"SaveGame", "Replay", "Screenshot",
                                                            "CampaignSave"};
    if (which < 0 || which >= static_cast<int>(kNames.size())) {
        return luaL_error(L, "Invalid special file type %d", which);
    }
    auto* files = get_special_files(L);
    std::string dir;
    if (files) {
        static constexpr SpecialFiles::Type kScreenshot{"Screenshot", "screenshots", "bmp"};
        const auto* type = which == 2 ? &kScreenshot : SpecialFiles::find_type(kNames[which]);
        const fs::path folder = files->directory(*type);
        if (type == &kScreenshot) {
            std::error_code ec;
            fs::create_directories(folder, ec);
        }
        dir = folder.generic_string();
        if (!dir.empty() && dir.back() != '/') dir += '/';
    }
    lua_pushstring(L, dir.c_str());
    return 1;
}

/// GetSpecialFilePath(profile, base, type) -> the file's path
int l_GetSpecialFilePath(lua_State* L) {
    const fs::path path = file_of(L, 1);
    lua_pushstring(L, path.generic_string().c_str());
    return 1;
}

/// GetSpecialFileInfo(profile, base, type) -> {TimeStamp, WriteTime = {year,
/// month, mday, hour, minute, second}}, or nil when there is no such file.
int l_GetSpecialFileInfo(lua_State* L) {
    const fs::path path = file_of(L, 1);
    std::error_code ec;
    const auto when = path.empty() ? fs::file_time_type{} : fs::last_write_time(path, ec);
    if (path.empty() || ec) {
        lua_pushnil(L);
        return 1;
    }
    // libc++ has no clock_cast, but its file_clock::to_sys is the same exact
    // conversion; MSVC's file_clock has only to_utc.
#if defined(__cpp_lib_chrono) && __cpp_lib_chrono >= 201907L
    const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(when);
#else
    const auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        fs::file_time_type::clock::to_sys(when));
#endif
    const std::time_t t = std::chrono::system_clock::to_time_t(sys);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &t);
#else
    localtime_r(&t, &local);
#endif
    lua_newtable(L);
    set_field(L, "TimeStamp", static_cast<double>(t));
    lua_pushstring(L, "WriteTime");
    lua_newtable(L);
    set_field(L, "year", local.tm_year + 1900);
    set_field(L, "month", local.tm_mon + 1);
    set_field(L, "mday", local.tm_mday);
    set_field(L, "hour", local.tm_hour);
    set_field(L, "minute", local.tm_min);
    set_field(L, "second", local.tm_sec);
    lua_rawset(L, -3);
    return 1;
}

/// RemoveSpecialFile(profile, base, type)
int l_RemoveSpecialFile(lua_State* L) {
    const fs::path path = file_of(L, 1);
    std::error_code ec;
    if (!path.empty()) fs::remove(path, ec);
    return 0;
}

/// RemoveProfileDirectories(profile): Moho recycles the profile's replay and
/// save folders; FA's own files share them, so only ours go, then the
/// folders if that empties them.
int l_RemoveProfileDirectories(lua_State* L) {
    const std::string_view profile = luaL_checkstring(L, 1);
    auto* files = get_special_files(L);
    if (!files || !SpecialFiles::plain_name(profile)) {
        return 0;
    }
    for (const auto& type : kTypes) {
        const fs::path folder = files->directory(type) / fs::path(std::string(profile));
        std::error_code ec;
        std::vector<fs::path> ours;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            if (files->holds(type, it->path())) {
                ours.push_back(it->path());
            }
        }
        for (const fs::path& file : ours) {
            fs::remove(file, ec);
        }
        fs::remove(folder, ec);
    }
    return 0;
}

/// Ask the game loop to launch a game (see the launch request in
/// window.cpp): `key`, if given, names the file it plays from.
void request_launch(lua_State* L, const char* key, const char* file, const std::string& scenario) {
    lua_pushstring(L, key);
    lua_pushstring(L, file);
    lua_rawset(L, LUA_REGISTRYINDEX);
    lua_pushstring(L, "__osc_launch_scenario");
    lua_pushstring(L, scenario.c_str());
    lua_rawset(L, LUA_REGISTRYINDEX);
    lua_pushstring(L, "__osc_launch_requested");
    lua_pushboolean(L, 1);
    lua_rawset(L, LUA_REGISTRYINDEX);
}

} // namespace

std::string current_profile(lua_State* L) {
    static const char kProfile[] = "return import('/lua/user/prefs.lua').GetCurrentProfile().Name";
    const int top = lua_gettop(L);
    std::string out;
    if (luaL_loadbuffer(L, kProfile, sizeof(kProfile) - 1, "=profile") == 0) {
        if (lua_pcall(L, 0, 1, 0) != 0) {
            const char* err = lua_tostring(L, -1);
            spdlog::warn("Error running '/lua/user/prefs.lua:GetCurrentProfile': {}",
                         err ? err : "(unknown error)");
        } else if (lua_type(L, -1) == LUA_TSTRING) {
            out = lua_tostring(L, -1);
        }
    }
    lua_settop(L, top);
    return out;
}

fs::path network_save_path(lua_State* L, const std::string& name) {
    const SpecialFiles* files = get_special_files(L);
    return files ? network_save_path(*files, current_profile(L), name) : fs::path();
}

fs::path network_save_path(const SpecialFiles& files, std::string profile,
                           const std::string& name) {
    const SpecialFiles::Type* type = SpecialFiles::find_type("SaveGame");
    if (!type || !SpecialFiles::plain_name(name)) return {};
    if (!SpecialFiles::plain_name(profile)) profile = "multiplayer";
    return files.path(*type, profile, name);
}

std::string check_network_save(lua_State* L, const std::string& name, u32 beat,
                               sim::SavedGame& out) {
    const fs::path path = network_save_path(L, name);
    if (path.empty()) return "'" + name + "' isn't a saved game's name";
    if (read_saved_game(path, out) != sim::SaveLoadError::None)
        return "this player has no saved game '" + name + "' (" + path.string() + ")";
    if (out.beat != beat)
        return "this player's '" + name + "' was saved at beat " + std::to_string(out.beat) +
               ", not " + std::to_string(beat);
    return {};
}

void launch_network_save(lua_State* L, const std::string& name, const std::string& scenario) {
    request_launch(L, "__osc_launch_save", network_save_path(L, name).string().c_str(), scenario);
}

namespace {

/// CopyCurrentReplay(profile, base) -- save the game being played, as
/// recorded so far, under that name.
int l_CopyCurrentReplay(lua_State* L) {
    const char* profile = luaL_checkstring(L, 1);
    const char* base = luaL_checkstring(L, 2);
    auto* files = get_special_files(L);
    const auto* sim = sim::get_sim(L);
    if (!files || !sim || !sim->recording()) return 0;
    const auto path = files->path(*SpecialFiles::find_type("Replay"), profile, base);
    if (!path.empty()) write_replay_file(sim->recorded_replay(), path);
    return 0;
}

/// LaunchReplaySession(file) -> true if the file is a replay that can start
/// its game; the game loop then launches it (see the launch request in
/// main.cpp).
int l_LaunchReplaySession(lua_State* L) {
    const char* file = luaL_checkstring(L, 1);
    auto replay = read_replay_file(file);
    if (!replay) {
        lua_pushboolean(L, 0);
        return 1;
    }
    request_launch(L, "__osc_launch_replay", file, replay->setup.scenario);
    lua_pushboolean(L, 1);
    return 1;
}

/// InternalSaveGame(file, name, callback) -- save the game being played as
/// `file`, then callback(worked, errmsg). Moho calls back once its sim
/// reaches the end of a tick; the UI runs between ticks, so the engine
/// saves at once. Only into the SaveGame folder (the file GetSpecialFiles'
/// folder names). A network game (OE-128) is saved by every player, each
/// their own copy under the file's base name, after the tick every player
/// runs the save on (kSaveGameCallback): the callback says it is under way.
/// With no game, Moho's error, and no callback: Moho raises it on finding
/// no sim driver, and hands the callback only to the save it queues (faf-re
/// cfunc_InternalSaveGameL @ 0x00881B30).
int l_InternalSaveGame(lua_State* L) {
    const char* file = luaL_checkstring(L, 1);
    auto* sim = sim::get_sim(L); // a save's snapshot walks its Lua state
    if (!sim || !session_active(L)) return luaL_error(L, "No session to save!");
    const char* name = luaL_checkstring(L, 2);
    const auto* files = get_special_files(L);
    // The engine's own refusals: a game it doesn't record (a headless run
    // without --save) has no history to save, one catching up isn't there
    // yet, and a replay isn't saved. (Moho's driver saves whatever its sim
    // plays.)
    const char* refused = nullptr;
    if (!sim->recording()) refused = "No session to save!";
    else if (sim->resuming()) refused = "The game is still loading.";
    else if (sim->playback()) refused = "A replay can't be saved.";
    else if (!files || (!files->holds(*SpecialFiles::find_type("SaveGame"), file) &&
                        !files->holds(*SpecialFiles::find_type("CampaignSave"), file)))
        refused = "Games are saved only in the savegames folder.";
    bool worked = false;
    const char* errmsg = refused;
    if (refused) {
        spdlog::warn("InternalSaveGame({}): {}", file, refused);
    } else if (mp_net_state().active()) {
        sim::SimCallbackEntry save;
        save.func_name = sim::kSaveGameCallback;
        save.args["Name"] = fs::path(file).stem().string();
        sim->submit_callback(std::move(save));
        worked = true;
        errmsg = name;
        spdlog::info("InternalSaveGame: every player saves '{}' at the next tick",
                     fs::path(file).stem().string());
    } else {
        sim::SavedGame save = sim::save_game(*sim, name);
        save.selection_sets = selection_sets(L)->saved(sim->entity_registry());
        (void)files->sign_snapshot(save);
        worked = write_saved_game(save, file);
        errmsg = worked ? name : "nowrite"; // retail's dialog words "nowrite"
    }
    lua_pushvalue(L, 3);
    lua_pushboolean(L, worked ? 1 : 0);
    lua_pushstring(L, errmsg);
    if (lua_pcall(L, 2, 0, 0) != 0) { // as Moho: the save stands
        spdlog::warn("InternalSaveGame: its callback failed: {}", lua_tostring(L, -1));
        lua_pop(L, 1);
    }
    return 0;
}

/// LoadSavedGame(file) -> worked, error, detail. `error` is how retail's
/// Load dialog words a failure: 'CantOpen', 'InvalidFormat', 'WrongVersion'
/// or 'InternalError' (with `detail`). On success the game loop loads it,
/// as it launches a replay; a divergence while it catches up is reported
/// there.
int l_LoadSavedGame(lua_State* L) {
    const char* file = luaL_checkstring(L, 1);
    sim::SavedGame save;
    sim::SaveLoadError error = read_saved_game(file, save);
    const char* detail = "";
    if (error == sim::SaveLoadError::None && mp_net_state().active()) {
        error = sim::SaveLoadError::InternalError;
        detail = "A multiplayer game can't load a saved game.";
    }
    if (error != sim::SaveLoadError::None) {
        lua_pushboolean(L, 0);
        lua_pushstring(L, sim::save_load_error_name(error));
        lua_pushstring(L, detail);
        return 3;
    }
    request_launch(L, "__osc_launch_save", file, save.game.setup.scenario);
    lua_pushboolean(L, 1);
    return 1;
}

} // namespace

fs::path SpecialFiles::default_root() {
    return platform::known_folder(platform::KnownFolder::Documents) / "My Games" /
           "Gas Powered Games" / "Supreme Commander Forged Alliance";
}

const SpecialFiles::Type* SpecialFiles::find_type(std::string_view name) {
    for (const auto& type : kTypes)
        if (name == type.name) return &type;
    return nullptr;
}

bool SpecialFiles::plain_name(std::string_view name) {
    return !name.empty() && name != "." && name != ".." &&
           name.find_first_of("/\\:") == std::string_view::npos;
}

fs::path SpecialFiles::path(const Type& type, std::string_view profile,
                            std::string_view base) const {
    if (!plain_name(profile) || !plain_name(base)) return {};
    return directory(type) / std::string(profile) / (std::string(base) + "." + type.extension);
}

std::map<std::string, std::vector<std::string>> SpecialFiles::list(const Type& type) const {
    std::map<std::string, std::vector<std::string>> out;
    std::error_code ec;
    const std::string ext = std::string(".") + type.extension;
    for (const auto& profile : fs::directory_iterator(directory(type), ec)) {
        if (!profile.is_directory()) continue;
        std::vector<std::string> names;
        for (const auto& file : fs::directory_iterator(profile.path(), ec)) {
            if (file.is_regular_file() && file.path().extension() == ext)
                names.push_back(file.path().stem().string());
        }
        if (names.empty()) continue; // e.g. a folder of FA's own replays
        std::sort(names.begin(), names.end());
        out[profile.path().filename().string()] = std::move(names);
    }
    return out;
}

bool SpecialFiles::holds(const Type& type, const fs::path& file) const {
    const fs::path f = file.lexically_normal();
    if (f.extension() != std::string(".") + type.extension) return false;
    const std::string profile = f.parent_path().filename().string();
    const std::string base = f.stem().string();
    const fs::path own = path(type, profile, base);
    return !own.empty() && own.lexically_normal() == f;
}

std::optional<sim::SnapshotKey> SpecialFiles::snapshot_key() const {
    const fs::path file = root_ / "opensupcom-snapshot.key";
    const auto read = [&]() -> std::optional<sim::SnapshotKey> {
        sim::SnapshotKey key{};
        std::ifstream in(file, std::ios::binary);
        if (!in.read(reinterpret_cast<char*>(key.data()), static_cast<std::streamsize>(key.size())))
            return std::nullopt;
        return key;
    };
    if (auto key = read()) return key;
    // None yet (a new installation, or a new folder): one from the OS's
    // random source, kept where only its owner reads it. Another process
    // making one meanwhile wins or loses the rename; what the file then
    // holds is the key.
    sim::SnapshotKey key{};
    if (!platform::secure_random(key.data(), key.size())) return std::nullopt;
    std::error_code ec;
    fs::create_directories(root_, ec);
    // (If another process is writing one this moment, ours may fail: its
    // key, once in place, is the one.)
    (void)platform::write_private_file(file, key.data(), key.size());
    return read();
}

std::optional<core::Sha256Digest> SpecialFiles::running_binary() {
    static const std::optional<core::Sha256Digest> identity =
        []() -> std::optional<core::Sha256Digest> {
        // The linker's build id is a digest of the binary already
        if (const std::vector<u8> id = platform::executable_build_id(); !id.empty()) {
            core::Sha256 h;
            h.update("build-id:", 9);
            h.update(id.data(), id.size());
            return h.finish();
        }
        // Else the file's own digest, read once
        std::ifstream in(platform::executable_path(), std::ios::binary);
        if (!in) {
            spdlog::warn("Saved games: this binary's identity can't be read; their snapshots "
                         "won't be signed or restored");
            return std::nullopt;
        }
        core::Sha256 h;
        h.update("file:", 5);
        std::vector<char> chunk(1 << 20);
        while (in.read(chunk.data(), static_cast<std::streamsize>(chunk.size())) || in.gcount() > 0)
            h.update(chunk.data(), static_cast<size_t>(in.gcount()));
        return h.finish();
    }();
    return identity;
}

bool SpecialFiles::sign_snapshot(sim::SavedGame& save) const {
    if (save.snapshot.empty()) return false;
    const auto key = snapshot_key();
    const auto binary = this->binary();
    if (!key || !binary) return false;
    sim::sign_snapshot(save, *key, *binary);
    return true;
}

bool SpecialFiles::trusts_snapshot(const sim::SavedGame& save, std::string& why) const {
    if (save.snapshot.empty()) {
        why = "it has no snapshot";
        return false;
    }
    const auto key = snapshot_key();
    if (!key || !sim::snapshot_signed(save, *key)) {
        why = "its snapshot isn't this installation's";
        return false;
    }
    // Signed here, but by another binary of the same build id: its C
    // functions are elsewhere in this one
    if (const auto binary = this->binary(); !binary || save.snapshot_binary != *binary) {
        why = "its snapshot was taken by another binary of this build";
        return false;
    }
    return true;
}

SpecialFiles* get_special_files(lua_State* L) {
    lua_pushstring(L, kRegistryKey);
    lua_rawget(L, LUA_REGISTRYINDEX);
    auto* files = static_cast<SpecialFiles*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return files;
}

namespace {

bool replace_file(const fs::path& path, const std::vector<u8>& bytes) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    fs::path temp = path;
    temp += ".tmp";
    bool ok = false;
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
        out.close();
        ok = static_cast<bool>(out);
    }
    if (ok) {
        fs::rename(temp, path, ec);
        ok = !ec;
    }
    if (!ok) {
        fs::remove(temp, ec);
    }
    return ok;
}

} // namespace

bool write_replay_file(const sim::Replay& replay, const fs::path& path) {
    if (!replace_file(path, replay.serialize())) {
        spdlog::error("Replay: cannot write {}", path.string());
        return false;
    }
    spdlog::info("Replay: {} commands over {} beats written to {}", replay.commands.size(),
                 replay.final_beat, path.string());
    return true;
}

std::optional<sim::Replay> read_replay_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        spdlog::error("Replay: cannot read {}", path.string());
        return std::nullopt;
    }
    const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
    sim::Replay replay;
    if (!sim::Replay::deserialize(bytes, replay)) {
        spdlog::error("Replay: {} is not a replay, or is damaged", path.string());
        return std::nullopt;
    }
    if (!replay.has_setup) {
        spdlog::error("Replay: {} (format {}) has no game setup to start from", path.string(),
                      replay.version);
        return std::nullopt;
    }
    return replay;
}

bool write_saved_game(const sim::SavedGame& save, const fs::path& path) {
    if (!replace_file(path, save.serialize())) {
        spdlog::error("Saved game: cannot write {}", path.string());
        return false;
    }
    spdlog::info("Saved game '{}' at tick {}: {} commands, written to {}", save.name, save.beat,
                 save.game.commands.size(), path.string());
    return true;
}

sim::SaveLoadError read_saved_game(const fs::path& path, sim::SavedGame& out) {
    out = sim::SavedGame{};
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        spdlog::error("Saved game: cannot read {}", path.string());
        return sim::SaveLoadError::CantOpen;
    }
    const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
    const auto error = sim::SavedGame::deserialize(bytes, out);
    if (error == sim::SaveLoadError::WrongVersion) {
        spdlog::error("Saved game: {} was saved by another build (this is {}), which may not "
                      "replay it as it was played",
                      path.string(), sim::build_id());
    } else if (error != sim::SaveLoadError::None) {
        spdlog::error("Saved game: {} is not a saved game, or is damaged", path.string());
    }
    return error;
}

void register_special_file_bindings(LuaState& state, SpecialFiles* files) {
    lua_State* L = state.raw();
    lua_pushstring(L, kRegistryKey);
    lua_pushlightuserdata(L, files);
    lua_rawset(L, LUA_REGISTRYINDEX);
    state.register_function("GetSpecialFiles", l_GetSpecialFiles);
    state.register_function("GetSpecialFilePath", l_GetSpecialFilePath);
    state.register_function("GetSpecialFolder", l_GetSpecialFolder);
    state.register_function("GetSpecialFileInfo", l_GetSpecialFileInfo);
    state.register_function("RemoveSpecialFile", l_RemoveSpecialFile);
    state.register_function("RemoveProfileDirectories", l_RemoveProfileDirectories);
    state.register_function("CopyCurrentReplay", l_CopyCurrentReplay);
    state.register_function("LaunchReplaySession", l_LaunchReplaySession);
    state.register_function("InternalSaveGame", l_InternalSaveGame);
    state.register_function("LoadSavedGame", l_LoadSavedGame);
}

} // namespace osc::lua
