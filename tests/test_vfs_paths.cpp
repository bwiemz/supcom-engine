#include <catch2/catch_test_macros.hpp>

#include "lua/engine_bindings.hpp"
#include "lua/lua_state.hpp"
#include "vfs/directory_mount.hpp"
#include "vfs/path_utils.hpp"
#include "vfs/virtual_file_system.hpp"
#include "vfs/zip_mount.hpp"

#include <minizip/zip.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

extern "C" {
#include <lua.h>
}

using namespace osc::vfs;
namespace fs = std::filesystem;

namespace {

/// Self-deleting scratch directory under the system temp dir.
struct TempDir {
    fs::path path;
    TempDir() {
        std::random_device rd;
        path = fs::temp_directory_path() /
               ("osc_vfs_test_" + std::to_string(rd()) + std::to_string(rd()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

void write_file(const fs::path& p, const std::string& contents) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << contents;
}

std::string to_string(const std::vector<char>& v) {
    return {v.begin(), v.end()};
}

void write_zip(const fs::path& archive, const std::string& name, const std::string& body) {
    zipFile zip = zipOpen64(archive.string().c_str(), 0);
    REQUIRE(zip);
    zip_fileinfo info{};
    REQUIRE(zipOpenNewFileInZip64(zip, name.c_str(), &info, nullptr, 0, nullptr, 0, nullptr,
                                  Z_DEFLATED, Z_DEFAULT_COMPRESSION, 0) == ZIP_OK);
    REQUIRE(zipWriteInFileInZip(zip, body.data(), static_cast<unsigned>(body.size())) == ZIP_OK);
    REQUIRE(zipCloseFileInZip(zip) == ZIP_OK);
    REQUIRE(zipClose(zip, nullptr) == ZIP_OK);
}

std::string global_string(lua_State* L, const char* name) {
    lua_getglobal(L, name);
    const char* s = lua_tostring(L, -1);
    std::string out = s ? s : "";
    lua_pop(L, 1);
    return out;
}

} // namespace

TEST_CASE("wildcard_match is case-insensitive with * and ?", "[vfs][paths]") {
    CHECK(wildcard_match("*.scd", "lua.scd"));
    CHECK(wildcard_match("*.scd", "LOC_US.SCD"));
    CHECK(wildcard_match("*", "anything"));
    CHECK(wildcard_match("*.*", "a.b"));
    CHECK(wildcard_match("*.*", "BlackOpsFAF-Unleashed"));
    CHECK(wildcard_match("a?c", "ABC"));
    CHECK(wildcard_match("*_unit.bp", "uel0001_unit.bp"));
    CHECK(wildcard_match("*mid*", "xxMIDyy"));
    CHECK_FALSE(wildcard_match("*.scd", "lua.scd.bak"));
    CHECK_FALSE(wildcard_match("a?c", "ac"));
    CHECK_FALSE(wildcard_match("", "x"));
    CHECK(wildcard_match("", ""));
}

TEST_CASE("has_wildcard detects glob characters", "[vfs][paths]") {
    CHECK(has_wildcard("*.scd"));
    CHECK(has_wildcard("a?c"));
    CHECK_FALSE(has_wildcard("lua.scd"));
}

TEST_CASE("resolve_case_insensitive finds real on-disk casing", "[vfs][paths]") {
    TempDir tmp;
    write_file(tmp.path / "Maps" / "SCMP_009" / "SCMP_009_scenario.lua", "x");

    auto resolved = resolve_case_insensitive(tmp.path / "maps" / "scmp_009" /
                                             "scmp_009_SCENARIO.lua");
    REQUIRE(resolved.has_value());
    // On case-sensitive filesystems the on-disk spelling comes back; on
    // Windows the lowercase path already exists and is returned as given.
    CHECK(fs::equivalent(*resolved,
                         tmp.path / "Maps" / "SCMP_009" / "SCMP_009_scenario.lua"));

    // Exact paths resolve to themselves.
    auto exact = resolve_case_insensitive(tmp.path / "Maps");
    REQUIRE(exact.has_value());
    CHECK(*exact == tmp.path / "Maps");

    // '..' components are honoured.
    auto dotdot = resolve_case_insensitive(tmp.path / "maps" / ".." / "MAPS");
    REQUIRE(dotdot.has_value());
    CHECK(fs::equivalent(*dotdot, tmp.path / "Maps"));

    CHECK_FALSE(resolve_case_insensitive(tmp.path / "nope" / "x.lua").has_value());
}

TEST_CASE("expand_glob lists matches sorted case-insensitively", "[vfs][paths]") {
    TempDir tmp;
    write_file(tmp.path / "GameData" / "units.scd", "u");
    write_file(tmp.path / "GameData" / "Lua.scd", "l");
    write_file(tmp.path / "GameData" / "effects.SCD", "e");
    write_file(tmp.path / "GameData" / "readme.txt", "r");
    fs::create_directories(tmp.path / "GameData" / "dir.scd"); // directories match too

    auto matches = expand_glob(tmp.path / "gamedata" / "*.scd");
    REQUIRE(matches.size() == 4);
    CHECK(matches[0].filename() == "dir.scd");
    CHECK(matches[1].filename() == "effects.SCD");
    CHECK(matches[2].filename() == "Lua.scd");
    CHECK(matches[3].filename() == "units.scd");

    CHECK(expand_glob(tmp.path / "missing" / "*.scd").empty());

    // Win32 "*.*" matches extensionless folders too (FAF init_faf.lua scans mods with "/*.*").
    fs::create_directories(tmp.path / "mods" / "BlackOpsFAF-Unleashed");
    fs::create_directories(tmp.path / "mods" / "TotalMayhem");
    auto mods = expand_glob(tmp.path / "mods" / "*.*");
    REQUIRE(mods.size() == 2);
    CHECK(mods[0].filename() == "BlackOpsFAF-Unleashed");
    CHECK(mods[1].filename() == "TotalMayhem");
}

TEST_CASE("DirectoryMount resolves virtual paths case-insensitively", "[vfs][paths]") {
    TempDir tmp;
    write_file(tmp.path / "Maps" / "SCMP_009" / "SCMP_009_scenario.lua", "scenario");
    write_file(tmp.path / "Sounds" / "Music.xwb", "music");

    DirectoryMount mount(tmp.path);

    // VirtualFileSystem lowercases paths before they reach the mount.
    auto data = mount.read_file("/maps/scmp_009/scmp_009_scenario.lua");
    REQUIRE(data.has_value());
    CHECK(to_string(*data) == "scenario");

    CHECK(mount.file_exists("/sounds/music.xwb"));
    CHECK(mount.file_exists("/SOUNDS/MUSIC.XWB"));
    CHECK_FALSE(mount.file_exists("/sounds/missing.xwb"));

    auto info = mount.get_file_info("/maps/scmp_009");
    REQUIRE(info.has_value());
    CHECK(info->is_folder);

    auto found = mount.find_files("/maps", "*.lua");
    REQUIRE(found.size() == 1);
    CHECK(found[0] == "/maps/scmp_009/scmp_009_scenario.lua");
}

TEST_CASE("DirectoryMount sees exact-spelled files created after indexing",
          "[vfs][paths]") {
    TempDir tmp;
    write_file(tmp.path / "a.txt", "a");
    DirectoryMount mount(tmp.path);
    REQUIRE(mount.file_exists("/a.txt")); // forces the index to build

    write_file(tmp.path / "later" / "b.txt", "b");
    auto data = mount.read_file("/later/b.txt");
    REQUIRE(data.has_value());
    CHECK(to_string(*data) == "b");
}

TEST_CASE("VFS reads through a mixed-case directory mount", "[vfs][paths]") {
    TempDir tmp;
    write_file(tmp.path / "Lua" / "System" / "Config.lua", "cfg");

    VirtualFileSystem vfs;
    vfs.mount("/", std::make_unique<DirectoryMount>(tmp.path));

    auto data = vfs.read_file("/lua/system/config.lua");
    REQUIRE(data.has_value());
    CHECK(to_string(*data) == "cfg");
}

TEST_CASE("find_files searches mounts below the directory too", "[vfs][paths]") {
    // Retail's init file mounts each of the player's mods at /mods/<name>
    // (and maps at /maps/<name>); DiskFindFiles('/mods', '*mod_info.lua')
    // must find them beside those an archive mounted at / holds.
    TempDir tmp;
    write_file(tmp.path / "base" / "mods" / "Shipped" / "mod_info.lua", "a");
    write_file(tmp.path / "user" / "MyMod" / "mod_info.lua", "b");
    write_file(tmp.path / "user" / "MyMod" / "hook" / "lua" / "x.lua", "c");
    write_file(tmp.path / "modsextra" / "mod_info.lua", "d");

    VirtualFileSystem vfs;
    vfs.mount("/", std::make_unique<DirectoryMount>(tmp.path / "base"));
    vfs.mount("/mods/mymod", std::make_unique<DirectoryMount>(tmp.path / "user" / "MyMod"));
    // Not below /mods: /modsextra only shares its first letters
    vfs.mount("/modsextra", std::make_unique<DirectoryMount>(tmp.path / "modsextra"));

    auto found = vfs.find_files("/mods", "*mod_info.lua");
    std::sort(found.begin(), found.end());
    CHECK(found ==
          std::vector<std::string>{"/mods/mymod/mod_info.lua", "/mods/shipped/mod_info.lua"});
    // ...and from the root, every mount
    auto all = vfs.find_files("/", "*.lua");
    std::sort(all.begin(), all.end());
    CHECK(all == std::vector<std::string>{"/mods/mymod/hook/lua/x.lua", "/mods/mymod/mod_info.lua",
                                          "/mods/shipped/mod_info.lua", "/modsextra/mod_info.lua"});
    // A directory inside the mount, as before
    CHECK(vfs.find_files("/mods/mymod/hook", "*.lua") ==
          std::vector<std::string>{"/mods/mymod/hook/lua/x.lua"});
}

TEST_CASE("ZipMount reads a file without searching the archive", "[vfs][zip]") {
    TempDir tmp;
    const fs::path archive = tmp.path / "many.scd";
    const int count = 500;
    zipFile zip = zipOpen64(archive.string().c_str(), 0);
    REQUIRE(zip);
    for (int i = 0; i < count; ++i) {
        const std::string name = "Textures/UI/file" + std::to_string(i) + ".dds";
        const std::string body = "contents of " + std::to_string(i);
        zip_fileinfo info{};
        REQUIRE(zipOpenNewFileInZip64(zip, name.c_str(), &info, nullptr, 0, nullptr, 0, nullptr,
                                      Z_DEFLATED, Z_DEFAULT_COMPRESSION, 0) == ZIP_OK);
        REQUIRE(zipWriteInFileInZip(zip, body.data(), static_cast<unsigned>(body.size())) ==
                ZIP_OK);
        REQUIRE(zipCloseFileInZip(zip) == ZIP_OK);
    }
    REQUIRE(zipClose(zip, nullptr) == ZIP_OK);

    ZipMount mount(archive);
    for (int i = 0; i < count; ++i) {
        const auto data = mount.read_file("/textures/ui/file" + std::to_string(i) + ".dds");
        REQUIRE(data);
        REQUIRE(std::string(data->begin(), data->end()) == "contents of " + std::to_string(i));
    }
    CHECK_FALSE(mount.read_file("/textures/ui/file" + std::to_string(count) + ".dds"));

    // Once the mount has indexed the archive, every central directory entry
    // but one loses its signature: a search through the directory fails.
    const int kept = count / 2;
    {
        std::fstream file(archive, std::ios::in | std::ios::out | std::ios::binary);
        REQUIRE(file);
        auto read_le = [&](std::streamoff at, int bytes) {
            unsigned char buf[4] = {};
            file.seekg(at);
            file.read(reinterpret_cast<char*>(buf), bytes);
            std::uint32_t value = 0;
            for (int b = bytes - 1; b >= 0; --b) {
                value = (value << 8) | buf[b];
            }
            return value;
        };
        file.seekg(0, std::ios::end);
        const std::streamoff end_of_dir = static_cast<std::streamoff>(file.tellg()) - 22;
        REQUIRE(read_le(end_of_dir, 4) == 0x06054b50);
        REQUIRE(read_le(end_of_dir + 10, 2) == static_cast<std::uint32_t>(count));
        std::streamoff at = read_le(end_of_dir + 16, 4);
        for (int i = 0; i < count; ++i) {
            REQUIRE(read_le(at, 4) == 0x02014b50);
            const std::streamoff next =
                at + 46 + read_le(at + 28, 2) + read_le(at + 30, 2) + read_le(at + 32, 2);
            if (i != kept) {
                file.seekp(at);
                file.write("\0\0\0\0", 4);
            }
            at = next;
        }
        REQUIRE(file.flush());
    }

    const auto data = mount.read_file("/textures/ui/file" + std::to_string(kept) + ".dds");
    REQUIRE(data);
    CHECK(std::string(data->begin(), data->end()) == "contents of " + std::to_string(kept));
    // The broken entries are what the mount sees
    CHECK_FALSE(mount.read_file("/textures/ui/file" + std::to_string(kept + 1) + ".dds"));
}

TEST_CASE("A path not from the root names no file", "[vfs][paths]") {
    TempDir tmp;
    write_file(tmp.path / "game" / "lua" / "a.lua", "a");
    write_zip(tmp.path / "lua.scd", "lua/b.lua", "b");

    VirtualFileSystem vfs;
    vfs.mount("/", std::make_unique<ZipMount>(tmp.path / "lua.scd"));
    vfs.mount("/", std::make_unique<DirectoryMount>(tmp.path / "game"));
    for (const char* path : {"lua/a.lua", "lua/b.lua", "\\lua\\a.lua", "\\lua\\b.lua", "", "."}) {
        INFO(path);
        CHECK_FALSE(vfs.file_exists(path));
        CHECK_FALSE(vfs.read_file(path).has_value());
        CHECK_FALSE(vfs.get_file_info(path).has_value());
    }
    CHECK(vfs.find_files("lua", "*").empty());
    CHECK(vfs.find_files("\\lua", "*").empty());
    std::vector<std::string> all = vfs.find_files("", "*.lua");
    std::sort(all.begin(), all.end());
    CHECK(all == std::vector<std::string>{"/lua/a.lua", "/lua/b.lua"});
}

TEST_CASE("An archive answers only its entries' names as written", "[vfs][zip]") {
    TempDir tmp;
    write_zip(tmp.path / "lua.scd", "Lua/System/Import.lua", "import");

    VirtualFileSystem vfs;
    vfs.mount("/", std::make_unique<ZipMount>(tmp.path / "lua.scd"));
    for (const char* path :
         {"/lua/system/import.lua", "/LUA/System/Import.lua", "/lua\\system\\import.lua"}) {
        INFO(path);
        const auto data = vfs.read_file(path);
        REQUIRE(data.has_value());
        CHECK(to_string(*data) == "import");
    }
    for (const char* path :
         {"/lua/system/../system/import.lua", "/lua/x/../system/import.lua",
          "/lua/./system/import.lua", "/./lua/system/import.lua", "//lua/system/import.lua",
          "/lua//system/import.lua", "/lua/system/import.lua/", "/lua/system/import.lua.",
          "/lua/system/import.lua ", "/lua./system/import.lua", "/lua/system/import.lua/.",
          "/lua/system", "/lua/system/"}) {
        INFO(path);
        CHECK_FALSE(vfs.file_exists(path));
        CHECK_FALSE(vfs.read_file(path).has_value());
        CHECK_FALSE(vfs.get_file_info(path).has_value());
    }

    const std::vector<std::string> import{"/lua/system/import.lua"};
    CHECK(vfs.find_files("/lua/system", "import.lua") == import);
    CHECK(vfs.find_files("/LUA/System/", "import.lua") == import);
    for (const char* dir : {"/lua/system/.", "/lua//system", "/lua\\system", "/lua/x/../system"}) {
        INFO(dir);
        CHECK(vfs.find_files(dir, "*").empty());
    }
}

TEST_CASE("A folder answers a path as Windows resolves it, inside the folder", "[vfs][paths]") {
    TempDir tmp;
    write_file(tmp.path / "game" / "rpvfs" / "a.lua", "a");
    write_file(tmp.path / "game" / "rpvfs" / "sub" / "b.lua", "b");
    write_file(tmp.path / "secret.lua", "outside");

    VirtualFileSystem vfs;
    vfs.mount("/", std::make_unique<DirectoryMount>(tmp.path / "game"));
    for (const char* path : {"/rpvfs/sub/../a.lua", "/rpvfs/nope/../a.lua", "/rpvfs/./a.lua",
                             "/./rpvfs/a.lua", "//rpvfs/a.lua", "/rpvfs//a.lua", "/rpvfs\\a.lua",
                             "/RPVFS/A.LUA", "/rpvfs/a.lua.", "/rpvfs/a.lua ", "/rpvfs/a.lua. .",
                             "/rpvfs/a.lua..", "/rpvfs./a.lua", "/rpvfs/a.lua/."}) {
        INFO(path);
        const auto data = vfs.read_file(path);
        REQUIRE(data.has_value());
        CHECK(to_string(*data) == "a");
        const auto info = vfs.get_file_info(path);
        REQUIRE(info.has_value());
        CHECK_FALSE(info->is_folder);
        CHECK(vfs.disk_path(path) == tmp.path / "game" / "rpvfs" / "a.lua");
    }
    CHECK(vfs.file_exists("/rpvfs/sub./b.lua"));
    for (const char* path :
         {"/rpvfs/a.lua/", "/rpvfs/a.lua/./", "/rpvfs../a.lua", "/rpvfs /a.lua",
          "/rpvfs/sub../b.lua", "/rpvfs/.../a.lua", "/../secret.lua", "/rpvfs/../../secret.lua"}) {
        INFO(path);
        CHECK_FALSE(vfs.file_exists(path));
        CHECK_FALSE(vfs.read_file(path).has_value());
        CHECK_FALSE(vfs.get_file_info(path).has_value());
        CHECK_FALSE(vfs.disk_path(path).has_value());
    }
    for (const char* path : {"/rpvfs/", "/rpvfs/.", "/rpvfs/sub/..", "/rpvfs/a.lua/..", "/rpvfs.",
                             "/rpvfs/ ", "/rpvfs/sub/./", "/rpvfs/sub/../"}) {
        INFO(path);
        const auto info = vfs.get_file_info(path);
        REQUIRE(info.has_value());
        CHECK(info->is_folder);
        CHECK(vfs.file_exists(path));
        CHECK_FALSE(vfs.read_file(path).has_value());
    }

    CHECK(vfs.find_files("/rpvfs/sub/..", "*.lua") ==
          std::vector<std::string>{"/rpvfs/sub/../a.lua", "/rpvfs/sub/../sub/b.lua"});
    CHECK(vfs.find_files("/rpvfs.", "*.lua") ==
          std::vector<std::string>{"/rpvfs./a.lua", "/rpvfs./sub/b.lua"});
    CHECK(vfs.find_files("/rpvfs\\sub", "*.lua") == std::vector<std::string>{"/rpvfs\\sub/b.lua"});
    CHECK(vfs.find_files("/rpvfs/", "*.LUA") ==
          std::vector<std::string>{"/rpvfs/a.lua", "/rpvfs/sub/b.lua"});
    CHECK(vfs.find_files("/rpvfs/a.lua", "*").empty());
    CHECK(vfs.find_files("/..", "*.lua").empty());
}

TEST_CASE("A mount answers the paths below its mount point and a '/'", "[vfs][paths]") {
    TempDir tmp;
    write_file(tmp.path / "runner" / "run.sh", "run");
    write_file(tmp.path / "runner" / "x" / "y.sh", "y");
    write_file(tmp.path / "init.lua", "outside");
    write_file(tmp.path / "hook" / "a.lua", "a");

    VirtualFileSystem vfs;
    vfs.mount("/rpm", std::make_unique<DirectoryMount>(tmp.path / "runner"));
    vfs.mount("/", std::make_unique<DirectoryMount>(tmp.path / "hook"));
    for (const char* path :
         {"/rpm/run.sh", "/RPM/Run.sh", "/rpm/./run.sh", "/rpm//run.sh", "/rpm/x/../run.sh"}) {
        INFO(path);
        const auto data = vfs.read_file(path);
        REQUIRE(data.has_value());
        CHECK(to_string(*data) == "run");
    }
    for (const char* path : {"/rpm", "/rpm\\run.sh", "//rpm/run.sh", "/./rpm/run.sh",
                             "/x/../rpm/run.sh", "/rpm/../init.lua", "/rpm/../hook/a.lua"}) {
        INFO(path);
        CHECK_FALSE(vfs.file_exists(path));
        CHECK_FALSE(vfs.get_file_info(path).has_value());
    }
    for (const char* path : {"/rpm/", "/rpm/."}) {
        INFO(path);
        const auto info = vfs.get_file_info(path);
        REQUIRE(info.has_value());
        CHECK(info->is_folder);
    }

    CHECK(vfs.find_files("/rpm", "*.sh") == std::vector<std::string>{"/rpm/run.sh", "/rpm/x/y.sh"});
    CHECK(vfs.find_files("/rpm/.", "run.sh") == std::vector<std::string>{"/rpm/./run.sh"});
    CHECK(vfs.find_files("/", "run.sh") == std::vector<std::string>{"/rpm/run.sh"});
    CHECK(vfs.find_files("/r", "run.sh").empty());
    CHECK(vfs.find_files("/rpm/..", "init.lua").empty());
}

TEST_CASE("collapse_path collapses a path as Moho's FILE_CollapsePath", "[vfs][paths]") {
    struct Case {
        const char* path;
        const char* collapsed;
        bool success;
    };
    for (const Case& c : {Case{"/../x", "/x", true},
                          Case{"../x", "../x", false},
                          Case{"/a/../../x", "/x", true},
                          Case{"a/../../x", "../x", false},
                          Case{"a\\..\\..\\B", "../B", false},
                          Case{"..", "..", false},
                          Case{"/A/./B", "/A/B", true},
                          Case{"A/B/../C", "A/C", true},
                          Case{"/a/", "/a", true},
                          Case{"/a/..", "/", true},
                          Case{"/a/./", "/a", true},
                          Case{"a/", "a", true},
                          Case{"\\a\\b", "/a/b", true},
                          Case{"//a//b", "//a/b", true},
                          Case{"//srv/a/../b", "//srv/b", true},
                          Case{"//", "//", true},
                          Case{"/..", "/", true},
                          Case{"/.", "/", true},
                          Case{".", "", true},
                          Case{"/", "/", true},
                          Case{"c:/a/../b", "c:/b", true},
                          Case{"c:/../b", "c:/b", true},
                          Case{"c:x/../y", "c:/y", true},
                          Case{"C:", "C:/", true}}) {
        INFO(c.path);
        bool success = !c.success;
        CHECK(collapse_path(c.path, success) == c.collapsed);
        CHECK(success == c.success);
    }
}

TEST_CASE("FileCollapsePath gives the path and whether it stayed below its start", "[vfs][lua]") {
    osc::lua::LuaState state;
    osc::lua::register_blueprint_bindings(state);
    lua_State* L = state.raw();
    REQUIRE(state.do_string("p, ok = FileCollapsePath('/Maps/X/../Y.lua')").ok());
    CHECK(global_string(L, "p") == "/Maps/Y.lua");
    lua_getglobal(L, "ok");
    CHECK(lua_toboolean(L, -1) == 1);
    lua_pop(L, 1);
    REQUIRE(state.do_string("p, ok = FileCollapsePath('a/../../x')").ok());
    CHECK(global_string(L, "p") == "../x");
    lua_getglobal(L, "ok");
    CHECK(lua_isboolean(L, -1));
    CHECK(lua_toboolean(L, -1) == 0);
    lua_pop(L, 1);

    REQUIRE(state.do_string("empty, empty_error = pcall(FileCollapsePath, '')").ok());
    CHECK(global_string(L, "empty_error").find("Moho::FILE_CollapsePath: Null argument.") !=
          std::string::npos);
    REQUIRE(state.do_string("two, two_error = pcall(FileCollapsePath, '/a', '/b')").ok());
    CHECK(global_string(L, "two_error").find("expected 1 args, but got 2") != std::string::npos);
    for (const char* flag : {"empty", "two"}) {
        lua_getglobal(L, flag);
        CHECK(lua_toboolean(L, -1) == 0);
        lua_pop(L, 1);
    }
}
