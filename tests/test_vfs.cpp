#include <catch2/catch_test_macros.hpp>
#include "vfs/virtual_file_system.hpp"
#include "vfs/directory_mount.hpp"
#include "vfs/zip_mount.hpp"
#include "support/temp_path.hpp"

#include <atomic>
#include <cstdint>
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
    CHECK(VirtualFileSystem::normalize("/foo/bar/..") == "/foo");
    CHECK(VirtualFileSystem::normalize("/foo/.") == "/foo");
    CHECK(VirtualFileSystem::normalize("/foo/../../bar") == "/bar");
    CHECK(VirtualFileSystem::normalize("../bar") == "/bar");
}

TEST_CASE("A path whose .. climbs above the root names no file", "[vfs][security]") {
    namespace fs = std::filesystem;
    const fs::path base = osc::test::unique_temp_path("osc_vfs_above_root");
    const fs::path root = base / "game";
    fs::create_directories(root / "maps");
    { std::ofstream(base / "secret.txt") << "outside"; }
    { std::ofstream(root / "secret.txt") << "inside"; }

    VirtualFileSystem vfs;
    vfs.mount("/", std::make_unique<DirectoryMount>(root));
    for (const char* path : {"../secret.txt", "/../secret.txt", "\\..\\secret.txt",
                             "/maps/../../secret.txt", "maps/../../secret.txt"}) {
        INFO(path);
        CHECK_FALSE(vfs.file_exists(path));
        CHECK_FALSE(vfs.read_file(path).has_value());
        CHECK_FALSE(vfs.get_file_info(path).has_value());
        CHECK_FALSE(vfs.disk_path(path).has_value());
    }
    CHECK_FALSE(vfs.get_file_info("/..").has_value());
    CHECK(vfs.find_files("/..", "*").empty());
    CHECK_FALSE(vfs.listed_file_exists("/..", "../secret.txt"));

    const auto inside = vfs.read_file("/maps/../secret.txt");
    REQUIRE(inside.has_value());
    CHECK(std::string(inside->begin(), inside->end()) == "inside");
    const auto top = vfs.get_file_info("/maps/..");
    REQUIRE(top.has_value());
    CHECK(top->is_folder);
    fs::remove_all(base);
}

TEST_CASE("A folder names no file whose path has a colon", "[vfs][security]") {
    namespace fs = std::filesystem;
    const fs::path base = osc::test::unique_temp_path("osc_vfs_colon");
    const fs::path root = base / "game";
    fs::create_directories(root);
    { std::ofstream(base / "secret.txt") << "outside"; }
#ifdef _WIN32
    const std::string path = "/" + (base / "secret.txt").generic_string();
#else
    fs::create_directories(root / "c:");
    { std::ofstream(root / "c:" / "secret.txt") << "colon"; }
    const std::string path = "/c:/secret.txt";
#endif

    VirtualFileSystem vfs;
    vfs.mount("/", std::make_unique<DirectoryMount>(root));
    vfs.mount("/maps", std::make_unique<DirectoryMount>(root));
    for (const std::string& p : {path, "/maps" + path, path.substr(1)}) {
        INFO(p);
        CHECK_FALSE(vfs.file_exists(p));
        CHECK_FALSE(vfs.read_file(p).has_value());
        CHECK_FALSE(vfs.get_file_info(p).has_value());
    }
    fs::remove_all(base);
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
    CHECK(vfs.listed_file_exists("/mods/a/hook", "/mods/a/hook/lua/sim/unit.lua"));
    CHECK(vfs.listed_file_exists("/MODS/A/hook/", "/mods/a/hook\\lua\\sim\\Unit.lua"));
    CHECK(vfs.listed_file_exists("/mods/a/hook", "/mods/a/hook/lua/./sim/unit.lua"));
    CHECK_FALSE(vfs.listed_file_exists("/MODS/A/hook/", "\\mods\\a\\hook\\lua\\sim\\Unit.lua"));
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

TEST_CASE("ZipMount handles 512+ byte entry names and rejects oversized uncompressed claims",
          "[vfs][security]") {
    namespace fs = std::filesystem;
    auto push_u16 = [](std::vector<uint8_t>& out, uint16_t v) {
        const uint32_t u = v;
        out.push_back(static_cast<uint8_t>(u & 0xffu));
        out.push_back(static_cast<uint8_t>((u >> 8u) & 0xffu));
    };
    auto push_u32 = [](std::vector<uint8_t>& out, uint32_t v) {
        out.push_back(static_cast<uint8_t>(v & 0xffu));
        out.push_back(static_cast<uint8_t>((v >> 8u) & 0xffu));
        out.push_back(static_cast<uint8_t>((v >> 16u) & 0xffu));
        out.push_back(static_cast<uint8_t>((v >> 24u) & 0xffu));
    };
    auto make_zip = [&](const std::string& name, uint32_t claimed_uncomp_size) {
        std::vector<uint8_t> buf;
        const auto name_len = static_cast<uint16_t>(name.size());
        // Local file header
        push_u32(buf, 0x04034b50u);
        push_u16(buf, 20);
        push_u16(buf, 0);
        push_u16(buf, 0); // store
        push_u16(buf, 0);
        push_u16(buf, 0);
        push_u32(buf, 0); // crc32
        push_u32(buf, 0); // comp size
        push_u32(buf, claimed_uncomp_size);
        push_u16(buf, name_len);
        push_u16(buf, 0);
        buf.insert(buf.end(), name.begin(), name.end());

        const auto cd_offset = static_cast<uint32_t>(buf.size());
        // Central directory header
        push_u32(buf, 0x02014b50u);
        push_u16(buf, 20);
        push_u16(buf, 20);
        push_u16(buf, 0);
        push_u16(buf, 0); // store
        push_u16(buf, 0);
        push_u16(buf, 0);
        push_u32(buf, 0);
        push_u32(buf, 0);
        push_u32(buf, claimed_uncomp_size);
        push_u16(buf, name_len);
        push_u16(buf, 0);
        push_u16(buf, 0);
        push_u16(buf, 0);
        push_u16(buf, 0);
        push_u32(buf, 0);
        push_u32(buf, 0); // local header offset
        buf.insert(buf.end(), name.begin(), name.end());

        const auto cd_size = static_cast<uint32_t>(buf.size()) - cd_offset;
        // End of central directory
        push_u32(buf, 0x06054b50u);
        push_u16(buf, 0);
        push_u16(buf, 0);
        push_u16(buf, 1);
        push_u16(buf, 1);
        push_u32(buf, cd_size);
        push_u32(buf, cd_offset);
        push_u16(buf, 0);
        return buf;
    };

    const fs::path dir = osc::test::unique_temp_path("osc_zip_security_test");
    fs::create_directories(dir);

    // 1. Entry name >= 512 bytes (previously caused OOB read in stack 512-byte buffer)
    const std::string long_name = std::string(600, 'a') + ".txt";
    const fs::path long_zip = dir / "long_name.zip";
    {
        auto bytes = make_zip(long_name, 0);
        std::ofstream out(long_zip, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    {
        ZipMount mount(long_zip);
        CHECK(mount.file_exists("/" + long_name));
        auto content = mount.read_file("/" + long_name);
        REQUIRE(content.has_value());
        CHECK(content->empty());
    }

    // 2. Entry claiming 4 GB uncompressed size is rejected safely without OOM
    const fs::path bomb_zip = dir / "bomb.zip";
    {
        auto bytes = make_zip("bomb.bin", 0xFFFFFFFFu);
        std::ofstream out(bomb_zip, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    {
        ZipMount mount(bomb_zip);
        CHECK(mount.file_exists("/bomb.bin"));
        CHECK_FALSE(mount.read_file("/bomb.bin").has_value());
    }

    fs::remove_all(dir);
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
