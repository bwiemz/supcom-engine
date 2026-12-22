#include <catch2/catch_test_macros.hpp>
#include "vfs/virtual_file_system.hpp"
#include "vfs/directory_mount.hpp"
#include "support/temp_path.hpp"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace osc::vfs;

TEST_CASE("VFS path normalization", "[vfs]") {
    CHECK(VirtualFileSystem::normalize("/foo/bar") == "/foo/bar");
    CHECK(VirtualFileSystem::normalize("/foo//bar") == "/foo/bar");
    CHECK(VirtualFileSystem::normalize("/foo/./bar") == "/foo/bar");
    CHECK(VirtualFileSystem::normalize("/foo/../bar") == "/bar");
    CHECK(VirtualFileSystem::normalize("\\foo\\bar") == "/foo/bar");
    CHECK(VirtualFileSystem::normalize("/FOO/BAR") == "/foo/bar");
    CHECK(VirtualFileSystem::normalize("foo/bar") == "/foo/bar");
    CHECK(VirtualFileSystem::normalize("/") == "/");
}

TEST_CASE("VFS mount and read", "[vfs]") {
    // This test requires a temp directory — skip in CI if needed
    // For now, just test the VFS without actual mounts
    VirtualFileSystem vfs;
    CHECK(vfs.mount_count() == 0);
    CHECK_FALSE(vfs.file_exists("/nonexistent"));
    CHECK_FALSE(vfs.read_file("/nonexistent").has_value());
}

TEST_CASE("a directory mount never reads a directory as a file", "[vfs]") {
    // On Linux an ifstream opens a directory; its size query fails, and an
    // empty path (the mount root) once turned that into a SIZE_MAX alloc.
    namespace fs = std::filesystem;
    const fs::path root = osc::test::unique_temp_path("osc_vfs_dir_read_test");
    fs::create_directories(root / "sub");
    { std::ofstream(root / "sub" / "file.txt") << "abc"; }

    DirectoryMount mount(root);
    CHECK_FALSE(mount.read_file("").has_value());
    CHECK_FALSE(mount.read_file("/").has_value());
    CHECK_FALSE(mount.read_file("/sub").has_value());
    auto data = mount.read_file("/sub/file.txt");
    REQUIRE(data.has_value());
    CHECK(std::string(data->begin(), data->end()) == "abc");
    fs::remove_all(root);
}

TEST_CASE("a listed folder answers as the mounts do, and a new mount lists it again", "[vfs]") {
    // Script hooks look each mod's hook folder up in a listing taken once,
    // not with a check of every mount per script.
    namespace fs = std::filesystem;
    const fs::path a = osc::test::unique_temp_path("osc_vfs_listing_a");
    const fs::path b = osc::test::unique_temp_path("osc_vfs_listing_b");
    fs::create_directories(a / "hook" / "lua" / "sim");
    fs::create_directories(b / "hook" / "lua");
    { std::ofstream(a / "hook" / "lua" / "sim" / "Unit.lua") << "-- a"; }
    { std::ofstream(b / "hook" / "lua" / "aibrain.lua") << "-- b"; }

    VirtualFileSystem vfs;
    vfs.mount("/mods/a", std::make_unique<DirectoryMount>(a));
    // Any spelling: paths are normalised (lowercase, forward slashes).
    CHECK(vfs.listed_file_exists("/mods/a/hook", "/mods/a/hook/lua/sim/unit.lua"));
    CHECK(vfs.listed_file_exists("/MODS/A/hook/", "\\mods\\a\\hook\\lua\\sim\\Unit.lua"));
    CHECK_FALSE(vfs.listed_file_exists("/mods/a/hook", "/mods/a/hook/lua/sim/weapon.lua"));
    // A folder is no file
    CHECK_FALSE(vfs.listed_file_exists("/mods/a/hook", "/mods/a/hook/lua/sim"));
    CHECK_FALSE(vfs.listed_file_exists("/mods/b/hook", "/mods/b/hook/lua/aibrain.lua"));

    // Mounting b drops the listings: b's folder is listed anew.
    vfs.mount("/mods/b", std::make_unique<DirectoryMount>(b));
    CHECK(vfs.listed_file_exists("/mods/b/hook", "/mods/b/hook/lua/aibrain.lua"));
    CHECK(vfs.listed_file_exists("/mods/a/hook", "/mods/a/hook/lua/sim/unit.lua"));

    vfs.clear();
    CHECK_FALSE(vfs.listed_file_exists("/mods/a/hook", "/mods/a/hook/lua/sim/unit.lua"));
    fs::remove_all(a);
    fs::remove_all(b);
}

TEST_CASE("The init file's mounts are taken again in their place, not added", "[vfs]") {
    namespace fs = std::filesystem;
    const fs::path root = osc::test::unique_temp_path("osc_vfs_init_mounts");
    const auto folder = [&](const char* name, const char* says) {
        fs::create_directories(root / name);
        std::ofstream(root / name / "who.txt") << says;
        return std::make_unique<DirectoryMount>(root / name);
    };
    const auto reads = [](const VirtualFileSystem& vfs, const char* path) {
        const auto data = vfs.read_file(path);
        return data ? std::string(data->begin(), data->end()) : std::string("none");
    };
    const auto init = [&](std::initializer_list<const char*> names) {
        std::vector<VirtualFileSystem::Mount> mounts;
        for (const char* name : names) mounts.push_back({"/", folder(name, name)});
        return mounts;
    };

    VirtualFileSystem vfs;
    vfs.mount("/first", folder("first", "first"));
    vfs.set_init_mounts(init({"patch", "game"}));
    vfs.mount("/", folder("last", "last"));
    vfs.mount("/prefs", folder("prefs", "prefs"));
    REQUIRE(vfs.mount_count() == 5);
    CHECK(reads(vfs, "/who.txt") == "patch");

    // Again, for each Lua state made: as many mounts, the same ones first
    for (int state = 0; state < 3; ++state) vfs.set_init_mounts(init({"patch", "game"}));
    CHECK(vfs.mount_count() == 5);
    CHECK(reads(vfs, "/who.txt") == "patch");
    CHECK(reads(vfs, "/first/who.txt") == "first");
    CHECK(reads(vfs, "/prefs/who.txt") == "prefs");

    // What it lists now is what there is, before what was mounted after it
    std::ofstream(root / "game" / "New.txt") << "new";
    vfs.set_init_mounts(init({"game"}));
    CHECK(vfs.mount_count() == 4);
    CHECK(reads(vfs, "/who.txt") == "game");
    CHECK(vfs.listed_file_exists("/", "/new.txt"));
    vfs.set_init_mounts({});
    CHECK(vfs.mount_count() == 3);
    CHECK(reads(vfs, "/who.txt") == "last");
    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST_CASE("Files are read as the mounts change under them", "[vfs][threads]") {
    namespace fs = std::filesystem;
    const fs::path root = osc::test::unique_temp_path("osc_vfs_swap");
    fs::create_directories(root);
    { std::ofstream(root / "a.txt") << "abc"; }
    VirtualFileSystem vfs;
    const auto remount = [&] {
        std::vector<VirtualFileSystem::Mount> mounts;
        mounts.push_back({"/", std::make_unique<DirectoryMount>(root)});
        vfs.set_init_mounts(std::move(mounts));
    };
    remount();
    std::atomic<bool> stop{false};
    std::atomic<int> read{0};
    std::atomic<int> missed{0};
    std::vector<std::thread> readers;
    readers.reserve(2);
    for (int i = 0; i < 2; ++i)
        readers.emplace_back([&] {
            while (!stop) {
                if (!vfs.read_file("/a.txt")) ++missed;
                ++read;
            }
        });
    for (int i = 0; i < 200 || read < 200; ++i) remount();
    stop = true;
    for (auto& t : readers) t.join();
    CHECK(missed == 0);
    CHECK(vfs.mount_count() == 1);
    std::error_code ec;
    fs::remove_all(root, ec);
}
