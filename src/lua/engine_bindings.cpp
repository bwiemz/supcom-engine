#include "lua/engine_bindings.hpp"
#include "lua/arg_count.hpp"
#include "lua/game_mods.hpp"
#include "sim/thread_manager.hpp"
#include "core/color.hpp"
#include "lua/lua_state.hpp"
#include "lua/script_loader.hpp"
#include "lua/sim_bindings.hpp"
#include "core/log.hpp"
#include "vfs/virtual_file_system.hpp"
#include "vfs/path_utils.hpp"
#include "platform/paths.hpp"
#include "video/movie_player.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#include <spdlog/spdlog.h>

extern "C" {
#include <lua.h>
#include <lualib.h>
#include <lauxlib.h>
}

namespace osc::lua {

namespace fs = std::filesystem;

// ============================================================================
// Init context bindings (real filesystem, no VFS)
// ============================================================================

/// io.dir(pattern) — returns a table of filenames matching a directory glob.
/// The pattern is like "C:/path/to/dir/*" or "C:\\path\\dir\\*.scd". Matching
/// is case-insensitive and results are sorted, so init scripts written for
/// Windows mount the same content in the same order on every platform.
static int l_io_dir(lua_State* L) {
    std::string pat = luaL_checkstring(L, 1);
    std::replace(pat.begin(), pat.end(), '\\', '/');

    lua_newtable(L);
    int idx = 1;
    for (const auto& entry : vfs::expand_glob(fs::path(pat))) {
        lua_pushnumber(L, idx++);
        lua_pushstring(L, entry.filename().string().c_str());
        lua_settable(L, -3);
    }
    return 1;
}

/// SHGetFolderPath(name) — FA's per-user folders, with a trailing '/'.
/// 'PERSONAL' is the Documents folder ("My Games/..." maps and mods live
/// under it); 'LOCAL_APPDATA' holds preferences and caches. Unknown names
/// return "" like the original engine's failed lookup.
static int l_SHGetFolderPath(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    std::string result;
    if (std::strcmp(name, "PERSONAL") == 0) {
        result = platform::known_folder(platform::KnownFolder::Documents).generic_string();
    } else if (std::strcmp(name, "LOCAL_APPDATA") == 0) {
        result = platform::known_folder(platform::KnownFolder::LocalAppData).generic_string();
    }
    if (!result.empty() && result.back() != '/') result += '/';
    lua_pushstring(L, result.c_str());
    return 1;
}

/// Stub: SetProcessPriority — returns true.
static int l_SetProcessPriority(lua_State* L) {
    lua_pushboolean(L, 1);
    return 1;
}

/// Stub: GetProcessAffinityMask — returns true, mask, mask.
static int l_GetProcessAffinityMask(lua_State* L) {
    lua_pushboolean(L, 1);
    lua_pushnumber(L, 255);
    lua_pushnumber(L, 255);
    return 3;
}

/// Stub: SetProcessAffinityMask — returns true.
static int l_SetProcessAffinityMask(lua_State* L) {
    lua_pushboolean(L, 1);
    return 1;
}

// ============================================================================
// Blueprint context bindings (VFS active)
// ============================================================================

/// doscript(path, env?) — run a VFS script (and its init hooks), optionally
/// inside the given environment table.
static int l_doscript(lua_State* L) {
    const char* path = luaL_checkstring(L, 1);
    const int env_index = lua_istable(L, 2) ? 2 : 0;
    auto result = run_vfs_script(L, path, env_index);
    if (!result) {
        lua_pushstring(L, result.error().message.c_str());
        return lua_error(L);
    }
    return 0;
}

/// DiskFindFiles(directory, pattern) — search VFS for matching files.
static int l_DiskFindFiles(lua_State* L) {
    const char* directory = luaL_checkstring(L, 1);
    const char* pattern = luaL_checkstring(L, 2);

    auto* vfs = LuaState::get_vfs(L);
    if (!vfs) {
        lua_newtable(L);
        return 1;
    }

    auto files = vfs->find_files(directory, pattern);

    lua_newtable(L);
    for (size_t i = 0; i < files.size(); i++) {
        lua_pushnumber(L, static_cast<double>(i + 1));
        lua_pushstring(L, files[i].c_str());
        lua_settable(L, -3);
    }

    return 1;
}

/// DiskGetFileInfo(filename) — returns file info table or false.
static int l_DiskGetFileInfo(lua_State* L) {
    const char* filename = luaL_checkstring(L, 1);

    auto* vfs = LuaState::get_vfs(L);
    if (!vfs) {
        lua_pushboolean(L, 0);
        return 1;
    }

    auto info = vfs->get_file_info(filename);
    if (!info) {
        lua_pushboolean(L, 0);
        return 1;
    }

    lua_newtable(L);
    lua_pushstring(L, "SizeBytes");
    lua_pushnumber(L, static_cast<double>(info->size_bytes));
    lua_settable(L, -3);
    lua_pushstring(L, "IsFolder");
    lua_pushboolean(L, info->is_folder ? 1 : 0);
    lua_settable(L, -3);

    return 1;
}

/// exists(name) — check if file exists in VFS.
static int l_exists(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    auto* vfs = LuaState::get_vfs(L);
    lua_pushboolean(L, (vfs && vfs->file_exists(name)) ? 1 : 0);
    return 1;
}

/// DiskToLocal(path) — identity for now.
static int l_DiskToLocal(lua_State* L) {
    lua_pushvalue(L, 1);
    return 1;
}

/// Basename(path, stripExtension?) — return last component of a path.
static int l_Basename(lua_State* L) {
    const char* path = luaL_checkstring(L, 1);
    bool strip_ext = lua_toboolean(L, 2) != 0;

    std::string p(path);
    auto last_sep = p.find_last_of("/\\");
    std::string basename =
        (last_sep != std::string::npos) ? p.substr(last_sep + 1) : p;

    if (strip_ext) {
        auto dot = basename.find_last_of('.');
        if (dot != std::string::npos) {
            basename = basename.substr(0, dot);
        }
    }

    lua_pushstring(L, basename.c_str());
    return 1;
}

/// Dirname(path) — return directory part of a path.
static int l_Dirname(lua_State* L) {
    const char* path = luaL_checkstring(L, 1);
    std::string p(path);
    auto last_sep = p.find_last_of("/\\");
    if (last_sep != std::string::npos) {
        lua_pushstring(L, p.substr(0, last_sep).c_str());
    } else {
        lua_pushstring(L, "");
    }
    return 1;
}

/// FileCollapsePath(fullPath) -> path, success: Moho's FILE_CollapsePath.
static int l_FileCollapsePath(lua_State* L) {
    if (lua_gettop(L) != 1) {
        return arg_count_error(L,
                               "path = FileCollapsePath(fullPath) -- collapse out any "
                               "intermediate /./ or /../ directory names from a path",
                               1, lua_gettop(L));
    }
    const char* path = lua_tostring(L, 1);
    if (!path) {
        return arg_type_error(L, 1, "string");
    }
    const size_t size = lua_strlen(L, 1);
    if (size == 0) {
        return luaL_error(L, "Moho::FILE_CollapsePath: Null argument.");
    }
    bool success = true;
    const std::string collapsed = vfs::collapse_path(std::string_view(path, size), success);
    lua_pushlstring(L, collapsed.data(), collapsed.size());
    lua_pushboolean(L, success ? 1 : 0);
    return 2;
}

/// Sound({Bank, Cue, ...}) — identity function, returns the table as-is.
static int l_Sound(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_pushvalue(L, 1);
    return 1;
}

/// ParseEntityCategory(cat) — return the string as-is for now.
static int l_ParseEntityCategory(lua_State* L) {
    lua_pushvalue(L, 1);
    return 1;
}

/// EntityCategoryContains — stub returning false.
static int l_EntityCategoryContains(lua_State* L) {
    lua_pushboolean(L, 0);
    return 1;
}

/// EntityCategoryEmpty — stub returning true.
static int l_EntityCategoryEmpty(lua_State* L) {
    lua_pushboolean(L, 1);
    return 1;
}

/// EntityCategoryFilterDown — stub returning empty table.
static int l_EntityCategoryFilterDown(lua_State* L) {
    lua_newtable(L);
    return 1;
}

/// EntityCategoryGetUnitList — stub returning empty table.
static int l_EntityCategoryGetUnitList(lua_State* L) {
    lua_newtable(L);
    return 1;
}

int l_GetVersion(lua_State* L) {
    if (const int n = lua_gettop(L); n != 0)
        return arg_count_error(L, "GetVersion() -> string", 0, n);
    lua_pushstring(L, kEngineVersion);
    return 1;
}

/// Random(min?, max?) — generate a random number.
static int l_Random(lua_State* L) {
    static std::mt19937 gen(std::random_device{}());
    int n = lua_gettop(L);
    if (n == 0) {
        std::uniform_real_distribution<double> dist(0.0, 1.0);
        lua_pushnumber(L, dist(gen));
    } else if (n == 1) {
        int max = static_cast<int>(luaL_checknumber(L, 1));
        std::uniform_int_distribution<int> dist(1, max);
        lua_pushnumber(L, dist(gen));
    } else {
        int min = static_cast<int>(luaL_checknumber(L, 1));
        int max = static_cast<int>(luaL_checknumber(L, 2));
        std::uniform_int_distribution<int> dist(min, max);
        lua_pushnumber(L, dist(gen));
    }
    return 1;
}

/// BlueprintLoaderUpdateProgress() — no-op.
static int l_BlueprintLoaderUpdateProgress(lua_State*) {
    return 0;
}

/// GetGameTimeSeconds() — return 0.
static int l_GetGameTimeSeconds(lua_State* L) {
    lua_pushnumber(L, 0);
    return 1;
}

/// GetFocusArmy() — return -1 (observer).
static int l_GetFocusArmy(lua_State* L) {
    lua_pushnumber(L, -1);
    return 1;
}

/// SessionIsReplay() — return false.
static int l_SessionIsReplay(lua_State* L) {
    lua_pushboolean(L, 0);
    return 1;
}

/// MATH_IRound(n) — round to nearest integer (banker's rounding).
static int l_MATH_IRound(lua_State* L) {
    double n = luaL_checknumber(L, 1);
    lua_pushnumber(L, std::nearbyint(n));
    return 1;
}

/// Rect(x0, y0, x1, y1) — return a table.
static int l_Rect(lua_State* L) {
    lua_newtable(L);
    lua_pushstring(L, "x0"); lua_pushvalue(L, 1); lua_settable(L, -3);
    lua_pushstring(L, "y0"); lua_pushvalue(L, 2); lua_settable(L, -3);
    lua_pushstring(L, "x1"); lua_pushvalue(L, 3); lua_settable(L, -3);
    lua_pushstring(L, "y1"); lua_pushvalue(L, 4); lua_settable(L, -3);
    return 1;
}

// Vector and Vector2 carry the one vector metatable every engine vector and
// quaternion carries (push_vector_metatable): FAF takes it from Vector2 to
// add vector arithmetic, which needs both operands to share it.

/// Vector(x, y, z) — return a table with shared metatable.
static int l_Vector(lua_State* L) {
    double x = luaL_checknumber(L, 1);
    double y = luaL_checknumber(L, 2);
    double z = luaL_checknumber(L, 3);
    lua_newtable(L);
    lua_pushnumber(L, 1); lua_pushnumber(L, x); lua_settable(L, -3);
    lua_pushnumber(L, 2); lua_pushnumber(L, y); lua_settable(L, -3);
    lua_pushnumber(L, 3); lua_pushnumber(L, z); lua_settable(L, -3);
    push_vector_metatable(L);
    lua_setmetatable(L, -2);
    return 1;
}

/// Vector2(x, y) — return a 2-component table with shared metatable.
static int l_Vector2(lua_State* L) {
    double x = luaL_checknumber(L, 1);
    double y = luaL_checknumber(L, 2);
    lua_newtable(L);
    lua_pushnumber(L, 1); lua_pushnumber(L, x); lua_settable(L, -3);
    lua_pushnumber(L, 2); lua_pushnumber(L, y); lua_settable(L, -3);
    push_vector_metatable(L);
    lua_setmetatable(L, -2);
    return 1;
}

/// Vector3(x, y, z) — alias for Vector.
static int l_Vector3(lua_State* L) {
    return l_Vector(L);
}

// Thread stubs
static int l_ForkThread(lua_State* L) { lua_pushnil(L); return 1; }
static int l_KillThread(lua_State*) { return 0; }
// WaitFor is now implemented in sim_bindings.cpp with real yield/resume

bool is_thread_stand_in(lua_CFunction f) {
    return f == l_ForkThread || f == l_KillThread;
}

// Misc stubs
static int l_Trace(lua_State*) { return 0; }
static int l_BeginLoggingStats(lua_State*) { return 0; }
static int l_EndLoggingStats(lua_State*) { return 0; }
// AITarget: a Core function both game states have (sim_bindings.cpp's
// register_core_bindings)
static int l_SecondsPerTick(lua_State* L) { lua_pushnumber(L, 0.1); return 1; }

/// STR_GetTokens(string, delimiter)
static int l_STR_GetTokens(lua_State* L) {
    const char* str = luaL_checkstring(L, 1);
    const char* delim = luaL_checkstring(L, 2);

    lua_newtable(L);
    int idx = 1;
    std::string s(str);
    std::string d(delim);
    if (d.empty()) {
        if (!s.empty()) {
            lua_pushnumber(L, 1);
            lua_pushstring(L, s.c_str());
            lua_settable(L, -3);
        }
        return 1;
    }

    size_t pos = 0;
    while (true) {
        auto found = s.find(d, pos);
        std::string token = s.substr(pos, found - pos);
        if (!token.empty()) {
            lua_pushnumber(L, idx++);
            lua_pushstring(L, token.c_str());
            lua_settable(L, -3);
        }
        if (found == std::string::npos) break;
        pos = found + d.size();
    }

    return 1;
}

/// STR_Utf8Len
static int l_STR_Utf8Len(lua_State* L) {
    const char* str = luaL_checkstring(L, 1);
    size_t len = 0;
    while (*str) {
        if ((*str & 0xC0) != 0x80) len++;
        str++;
    }
    lua_pushnumber(L, static_cast<double>(len));
    return 1;
}

int push_deposits_around_point(lua_State* L, std::span<const sim::ResourceDeposit> deposits) {
    const auto x = static_cast<f32>(lua_tonumber(L, 1));
    const auto z = static_cast<f32>(lua_tonumber(L, 2));
    auto radius = static_cast<f32>(lua_tonumber(L, 3));
    if (std::isnan(x + z + radius)) return 0;
    const auto type = static_cast<int>(lua_tonumber(L, 4));
    radius *= radius;
    const auto field = [L](const char* name, lua_Number value) {
        lua_pushstring(L, name);
        lua_pushnumber(L, value);
        lua_rawset(L, -3);
    };
    lua_newtable(L);
    int n = 1;
    for (const auto& d : deposits) {
        const int moho_type = d.type == sim::ResourceDeposit::Hydrocarbon ? 2 : 1;
        if (type != 0 && type != moho_type) continue;
        const sim::DepositRect r = sim::deposit_rect(d);
        const f32 dx = static_cast<f32>(r.x1 + r.x0) * 0.5f - x;
        const f32 dz = static_cast<f32>(r.z1 + r.z0) * 0.5f - z;
        const f32 dist = dx * dx + dz * dz;
        if (dist > radius) continue;
        lua_pushnumber(L, n++);
        lua_newtable(L);
        field("X1", r.x0);
        field("Z1", r.z0);
        field("X2", r.x1);
        field("Z2", r.z1);
        field("Type", moho_type);
        field("Dist", std::sqrt(dist));
        lua_settable(L, -3);
    }
    return 1;
}

std::string utf8_substring(std::string_view s, int start, int count) {
    const auto is_lead = [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; };
    const auto offset_of = [&](int n) {
        size_t i = 0;
        for (int seen = -1; i < s.size(); ++i) {
            if (is_lead(s[i]) && ++seen == n) {
                return i;
            }
        }
        return s.size();
    };
    if (count <= 0) {
        return {};
    }
    const int first = std::max(start, 1) - 1;
    const size_t begin = offset_of(first);
    const size_t end = offset_of(first + count);
    return std::string(s.substr(begin, end - begin));
}

/// STR_Utf8SubString
static int l_STR_Utf8SubString(lua_State* L) {
    const char* str = luaL_checkstring(L, 1);
    const int start = static_cast<int>(luaL_checknumber(L, 2));
    const int count = static_cast<int>(luaL_checknumber(L, 3));
    lua_pushstring(L, utf8_substring(str, start, count).c_str());
    return 1;
}

int l_STR_itox(lua_State* L) {
    if (lua_gettop(L) != 1) {
        return arg_count_error(
            L, "string STR_itox(int) - converts an integer into a hexidecimal string", 1,
            lua_gettop(L));
    }
    if (lua_type(L, 1) != LUA_TNUMBER) {
        return arg_type_error(L, 1, "integer");
    }
    // Moho's cast is _ftol2_sse: a NaN or a number past an int is INT32_MIN
    const double n = lua_tonumber(L, 1);
    const i32 value = n > -2147483649.0 && n < 2147483648.0 ? static_cast<i32>(n) : INT32_MIN;
    char buf[16];
    snprintf(buf, sizeof(buf), "%X", static_cast<u32>(value));
    lua_pushstring(L, buf);
    return 1;
}

/// gpg::STR_Xtoi
static i32 hex_to_int(std::string_view text) {
    u32 value = 0;
    for (const char c : text) {
        value *= 16;
        if (c >= '0' && c <= '9') {
            value += static_cast<u32>(c - '0');
        } else if (c >= 'A' && c <= 'F') {
            value += static_cast<u32>(c - 'A' + 10);
        } else if (c >= 'a' && c <= 'f') {
            value += static_cast<u32>(c - 'a' + 10);
        } else {
            break;
        }
    }
    return static_cast<i32>(value);
}

int l_STR_xtoi(lua_State* L) {
    if (lua_gettop(L) != 1) {
        return arg_count_error(L,
                               "int STR_xtoi(string) - converts a hexidecimal string to an integer",
                               1, lua_gettop(L));
    }
    const char* text = lua_tostring(L, 1);
    if (!text) {
        return arg_type_error(L, 1, "string");
    }
    lua_pushnumber(L, static_cast<lua_Number>(hex_to_int(text)));
    return 1;
}

/// GetMovieDuration(localFileName) — Moho's MOV_GetDuration: a movie's
/// length in seconds from its Sofdec header, 0 (with a warning) if the file
/// is missing or not an SFD. Scenario scripts fall back to AllyCom.sfd on 0.
static int l_GetMovieDuration(lua_State* L) {
    if (lua_gettop(L) != 1)
        return arg_count_error(L, "GetMovieDuration(localFileName)", 1, lua_gettop(L));
    const std::string path = luaL_checkstring(L, 1);
    auto* vfs = LuaState::get_vfs(L);
    auto file = vfs ? vfs->read_file(path) : std::nullopt;
    if (!file) {
        spdlog::warn("Movie file \"{}\" doesn't exist.", path);
        lua_pushnumber(L, 0);
        return 1;
    }
    const f32 seconds =
        video::sofdec_duration(reinterpret_cast<const u8*>(file->data()), file->size());
    if (seconds <= 0.0f) spdlog::warn("{} is not a valid SFD file.", path);
    lua_pushnumber(L, seconds);
    return 1;
}

/// EnumColorNames() — the colour names colours may be given by, in Moho's
/// order.
static int l_EnumColorNames(lua_State* L) {
    lua_newtable(L);
    int i = 1;
    for (const std::string_view name : color_names()) {
        lua_pushlstring(L, name.data(), name.size());
        lua_rawseti(L, -2, i++);
    }
    return 1;
}

/// IsDestroyed — return false.
static int l_IsDestroyed(lua_State* L) {
    lua_pushboolean(L, 0);
    return 1;
}

// ============================================================================
// Registration
// ============================================================================

void register_init_bindings(LuaState& state) {
    // Logging
    state.register_function("LOG", log::l_LOG);
    state.register_function("WARN", log::l_WARN);
    state.register_function("SPEW", log::l_SPEW);
    state.register_function("_ALERT", log::l_ALERT);

    // io.dir
    state.register_table_function("io", "dir", l_io_dir);

    // Windows special folders
    state.register_function("SHGetFolderPath", l_SHGetFolderPath);

    // Process management stubs (checked via rawget in init_faf.lua)
    state.register_function("SetProcessPriority", l_SetProcessPriority);
    state.register_function("GetProcessAffinityMask", l_GetProcessAffinityMask);
    state.register_function("SetProcessAffinityMask", l_SetProcessAffinityMask);
}

void register_blueprint_bindings(LuaState& state) {
    // VFS-backed file operations
    state.register_function("doscript", l_doscript);
    state.register_function("DiskFindFiles", l_DiskFindFiles);
    state.register_function("DiskGetFileInfo", l_DiskGetFileInfo);
    state.register_function("exists", l_exists);
    state.register_function("DiskToLocal", l_DiskToLocal);

    // Path utilities
    state.register_function("Basename", l_Basename);
    state.register_function("Dirname", l_Dirname);
    state.register_function("FileCollapsePath", l_FileCollapsePath);

    // Blueprint registration helpers
    state.register_function("Sound", l_Sound);
    state.register_function("ParseEntityCategory", l_ParseEntityCategory);
    state.register_function("EntityCategoryContains", l_EntityCategoryContains);
    state.register_function("EntityCategoryEmpty", l_EntityCategoryEmpty);
    state.register_function("EntityCategoryFilterDown", l_EntityCategoryFilterDown);
    state.register_function("EntityCategoryGetUnitList", l_EntityCategoryGetUnitList);
    state.register_function("BlueprintLoaderUpdateProgress", l_BlueprintLoaderUpdateProgress);
    state.register_function("GetVersion", l_GetVersion);
    state.register_function("Random", l_Random);

    // Math / Vector
    state.register_function("MATH_IRound", l_MATH_IRound);
    state.register_function("Rect", l_Rect);
    state.register_function("Vector", l_Vector);
    state.register_function("Vector2", l_Vector2);
    state.register_function("Vector3", l_Vector3);
    register_core_math_bindings(state);

    // Game state stubs
    state.register_function("GetGameTimeSeconds", l_GetGameTimeSeconds);
    state.register_function("GetFocusArmy", l_GetFocusArmy);
    state.register_function("SessionIsReplay", l_SessionIsReplay);
    state.register_function("SecondsPerTick", l_SecondsPerTick);
    state.register_function("IsDestroyed", l_IsDestroyed);

    // Thread stubs
    state.register_function("ForkThread", l_ForkThread);
    state.register_function("KillThread", l_KillThread);
    state.register_function("CurrentThread", sim::ThreadManager::lua_current_thread);
    state.register_function("SuspendCurrentThread", sim::ThreadManager::lua_suspend_current_thread);
    state.register_function("ResumeThread", sim::ThreadManager::lua_resume_thread);
    // WaitFor moved to sim_bindings.cpp (real implementation)

    // String utilities
    state.register_function("STR_GetTokens", l_STR_GetTokens);
    state.register_function("STR_Utf8Len", l_STR_Utf8Len);
    state.register_function("STR_Utf8SubString", l_STR_Utf8SubString);
    state.register_function("STR_itox", l_STR_itox);
    state.register_function("STR_xtoi", l_STR_xtoi);
    state.register_function("EnumColorNames", l_EnumColorNames);

    // Movies
    state.register_function("GetMovieDuration", l_GetMovieDuration);

    // Misc stubs
    state.register_function("Trace", l_Trace);
    state.register_function("BeginLoggingStats", l_BeginLoggingStats);
    state.register_function("EndLoggingStats", l_EndLoggingStats);

    // Pre-set globals expected by the Lua code
    state.set_global_table("__diskwatch");
    state.set_global_table("__modules");
    ensure_active_mods(state.raw()); // (a launch sets the game's first)
}

} // namespace osc::lua
