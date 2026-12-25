#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/lua_state.hpp"
#include "sim/bone_cache.hpp"
#include "sim/manipulator.hpp"
#include "sim/pose.hpp"
#include "sim/sca_parser.hpp"
#include "sim/scm_parser.hpp"
#include "sim/unit.hpp"
#include "support/memory_mount.hpp"
#include "vfs/virtual_file_system.hpp"

extern "C" {
#include <lua.h>
}

#include <array>
#include <bit>

#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct Writer {
    std::vector<char> bytes;
    void raw(const void* p, size_t n) {
        const auto* c = static_cast<const char*>(p);
        bytes.insert(bytes.end(), c, c + n);
    }
    void u32(unsigned v) { raw(&v, 4); }
    void i32(int v) { raw(&v, 4); }
    void f32(float v) { raw(&v, 4); }
    void pad_to(size_t n) { bytes.resize(n, static_cast<char>(0xC5)); }
};

struct TestBone {
    const char* name;
    float px, py, pz;
    float qw, qx, qy, qz; // as SCM stores it: w first
    int parent;
    /// The bind pose's inverse as SCM stores it: Direct3D's row-major
    /// matrix for row vectors, the translation in floats 12-14.
    std::array<float, 16> inverse_bind = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
};

/// An SCM v5 file holding just a skeleton: header, NAME block, SKEL block.
std::vector<char> scm_with(const std::vector<TestBone>& bones) {
    constexpr unsigned kBoneOffset = 96;
    Writer w;
    w.raw("MODL", 4);
    w.u32(5);
    w.u32(kBoneOffset);
    w.u32(static_cast<unsigned>(bones.size())); // weighted bones
    for (int i = 0; i < 7; ++i) w.u32(0);
    w.u32(static_cast<unsigned>(bones.size())); // total bones
    w.raw("NAME", 4);
    std::vector<unsigned> name_offsets;
    for (const auto& b : bones) {
        name_offsets.push_back(static_cast<unsigned>(w.bytes.size()));
        w.raw(b.name, std::strlen(b.name) + 1);
    }
    w.pad_to(kBoneOffset - 4);
    w.raw("SKEL", 4);
    for (size_t i = 0; i < bones.size(); ++i) {
        const auto& b = bones[i];
        for (const float v : b.inverse_bind) w.f32(v);
        w.f32(b.px);
        w.f32(b.py);
        w.f32(b.pz);
        w.f32(b.qw);
        w.f32(b.qx);
        w.f32(b.qy);
        w.f32(b.qz);
        w.u32(name_offsets[i]);
        w.i32(b.parent);
        w.i32(0);
        w.i32(0);
    }
    return w.bytes;
}

} // namespace

TEST_CASE("SCM bones: rotation is stored w first, then the name offset, then the parent", "[scm]") {
    const float h = 0.70710678f; // 90 degrees about Y
    const auto data = scm_with({
        {"root", 0, 0, 0, 1, 0, 0, 0, -1},
        {"child", 0, 0, 2, h, 0, h, 0, 0},
        {"tip", 0, 0, 1, 1, 0, 0, 0, 1},
    });
    const auto parsed = osc::sim::parse_scm_bones(data);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->bones.size() == 3);
    const auto& bones = parsed->bones;

    CHECK(bones[0].name == "root");
    CHECK(bones[2].name == "tip");
    CHECK(bones[0].parent_index == -1);
    CHECK(bones[1].parent_index == 0);
    CHECK(bones[2].parent_index == 1);

    CHECK(bones[0].local_rotation.w == Catch::Approx(1.0f));
    CHECK(bones[0].local_rotation.x == Catch::Approx(0.0f));
    CHECK(bones[1].local_rotation.y == Catch::Approx(h));
    CHECK(bones[1].local_rotation.w == Catch::Approx(h));

    // The tip sits one unit ahead of the child, which is turned to face +X.
    CHECK(bones[2].world_position.x == Catch::Approx(1.0f).margin(1e-5));
    CHECK(bones[2].world_position.y == Catch::Approx(0.0f).margin(1e-5));
    CHECK(bones[2].world_position.z == Catch::Approx(2.0f).margin(1e-5));
}

TEST_CASE("SCM bones: the inverse bind reads as stored and undoes the bind pose", "[scm]") {
    // A root raised 3 units, and a child 2 ahead of it turned 90 degrees
    // about Y (+Z to +X): in world space at (0, 3, 2). Each bone's inverse
    // bind, as the file stores it, maps it back to the origin.
    const float h = 0.70710678f;
    const auto data = scm_with({
        {"root", 0, 3, 0, 1, 0, 0, 0, -1, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, -3, 0, 1}},
        {"child", 0, 0, 2, h, 0, h, 0, 0, {0, 0, 1, 0, 0, 1, 0, 0, -1, 0, 0, 0, 2, -3, 0, 1}},
    });
    const auto parsed = osc::sim::parse_scm_bones(data);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->bones.size() == 2);
    // Its translation stays in the last column (a transposed read put it in
    // the bottom row: every posed vertex then got a w of its own).
    CHECK(parsed->bones[0].inverse_bind_pose[13] == Catch::Approx(-3.0f));
    CHECK(parsed->bones[0].inverse_bind_pose[7] == Catch::Approx(0.0f));
    for (const auto& bone : parsed->bones) {
        // In the bind pose every bone's skinning matrix is the identity.
        std::array<float, 16> posed{};
        std::array<float, 16> skin{};
        osc::sim::pose_to_mat4(posed.data(), {bone.world_position, bone.world_rotation});
        osc::sim::mat4_multiply(skin.data(), posed.data(), bone.inverse_bind_pose.data());
        for (int i = 0; i < 16; ++i)
            CHECK(skin[static_cast<size_t>(i)] ==
                  Catch::Approx(i % 5 == 0 ? 1.0f : 0.0f).margin(1e-5));
    }
}

TEST_CASE("SCM bones: the model's bounds are its vertices' box", "[scm]") {
    auto data = scm_with({{"root", 0, 0, 0, 1, 0, 0, 0, -1}});
    const auto vert_offset = static_cast<unsigned>(data.size());
    const std::vector<std::array<float, 3>> positions = {{-2.5f, 0.0f, 1.0f}, {2.0f, 5.5f, -3.0f}};
    for (const auto& p : positions) {
        std::array<char, 68> vertex{};
        std::memcpy(vertex.data(), p.data(), sizeof(p));
        data.insert(data.end(), vertex.begin(), vertex.end());
    }
    const auto count = static_cast<unsigned>(positions.size());
    std::memcpy(data.data() + 16, &vert_offset, 4);
    std::memcpy(data.data() + 24, &count, 4);

    const auto parsed = osc::sim::parse_scm_bones(data);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->mesh_bounds.has_value());
    CHECK(parsed->mesh_bounds->lo.x == -2.5f);
    CHECK(parsed->mesh_bounds->lo.y == 0.0f);
    CHECK(parsed->mesh_bounds->lo.z == -3.0f);
    CHECK(parsed->mesh_bounds->hi.x == 2.0f);
    CHECK(parsed->mesh_bounds->hi.y == 5.5f);
    CHECK(parsed->mesh_bounds->hi.z == 1.0f);
    CHECK_FALSE(osc::sim::parse_scm_bones(scm_with({{"root", 0, 0, 0, 1, 0, 0, 0, -1}}))
                    ->mesh_bounds.has_value());
}

TEST_CASE("SCM bones: a bone's rest transform and box are CAniSkel's", "[scm]") {
    // Pine06_Big_GroupA's bone 3 in its SCM, three of its vertices, and what Moho makes of them.
    const auto f = [](unsigned b) { return std::bit_cast<float>(b); };
    TestBone pine{"Pine06_Big_V1_s3_01", 0, 0, 0, 1, 0, 0, 0, 0};
    const std::array<unsigned, 16> matrix = {0x3f2e5e44u, 0x3f3b6f40u, 0x313ab606u, 0x00000000u,
                                             0xb0353ec1u, 0xb1a61f58u, 0x3f800000u, 0x00000000u,
                                             0x3f3b6f40u, 0xbf2e5e45u, 0x3148b3c9u, 0x00000000u,
                                             0xc1c23097u, 0x41e15b03u, 0xb3cfef8au, 0x3f800000u};
    for (size_t i = 0; i < matrix.size(); ++i) {
        pine.inverse_bind[i] = f(matrix[i]);
    }
    auto data = scm_with({{"Group01", 0, 0, 0, 1, 0, 0, 0, -1}, pine});
    const auto vert_offset = static_cast<unsigned>(data.size());
    const std::vector<std::array<unsigned, 3>> positions = {
        {0xc0870f62u, 0x3c7698ccu, 0x422886a6u},
        {0xc075f49fu, 0x3c7698ccu, 0x41fd69c8u},
        {0xc075f496u, 0x415bba2du, 0x41fd69c8u}};
    for (const auto& p : positions) {
        std::array<char, 68> vertex{};
        std::memcpy(vertex.data(), p.data(), sizeof(p));
        vertex[64] = 1;
        data.insert(data.end(), vertex.begin(), vertex.end());
    }
    const auto count = static_cast<unsigned>(positions.size());
    std::memcpy(data.data() + 16, &vert_offset, 4);
    std::memcpy(data.data() + 24, &count, 4);

    const auto parsed = osc::sim::parse_scm_bones(data);
    REQUIRE(parsed.has_value());
    const auto& rest = parsed->bones[1].inverse_bind;
    CHECK(std::bit_cast<unsigned>(rest.position.x) == 0xc1c23097u);
    CHECK(std::bit_cast<unsigned>(rest.position.y) == 0x41e15b03u);
    CHECK(std::bit_cast<unsigned>(rest.position.z) == 0xb3cfef8au);
    CHECK(std::bit_cast<unsigned>(rest.rotation.w) == 0x3f25f669u);
    CHECK(std::bit_cast<unsigned>(rest.rotation.x) == 0x3f25f669u);
    CHECK(std::bit_cast<unsigned>(rest.rotation.y) == 0x3e908f7cu);
    CHECK(std::bit_cast<unsigned>(rest.rotation.z) == 0x3e908f7cu);
    const auto& box = parsed->bones[1].box;
    CHECK(std::bit_cast<unsigned>(box.lo.x) == 0xc06cb868u);
    CHECK(std::bit_cast<unsigned>(box.lo.y) == 0xc06786e8u);
    CHECK(std::bit_cast<unsigned>(box.lo.z) == 0u);
    CHECK(std::bit_cast<unsigned>(box.hi.x) == 0x406cb868u);
    CHECK(std::bit_cast<unsigned>(box.hi.y) == 0x4071e9e8u);
    CHECK(std::bit_cast<unsigned>(box.hi.z) == 0x415bba2eu);
    const auto& root_box = parsed->bones[0].box;
    CHECK(root_box.lo.x == 0.0f);
    CHECK(root_box.hi.y == 0.0f);
}

TEST_CASE("A name finds the bone of exactly its spelling, and nothing in another case", "[scm]") {
    // The order of XEL0209_lod0.scm's bones 9 and 10, and its reverse
    const std::array<std::array<const char*, 2>, 2> orders{
        {{"Attachpoint", "AttachPoint"}, {"AttachPoint", "Attachpoint"}}};
    for (const auto& [first, second] : orders) {
        INFO(first << " before " << second);
        osc::sim::BoneData by_hand;
        std::vector<TestBone> file;
        for (const char* name : {"Root", first, second}) {
            osc::sim::BoneInfo bone;
            bone.name = name;
            by_hand.bones.push_back(bone);
            file.push_back({name, 0, 0, 0, 1, 0, 0, 0, file.empty() ? -1 : 0});
        }
        by_hand.index_names();
        const auto read = osc::sim::parse_scm_bones(scm_with(file));
        REQUIRE(read.has_value());
        for (const osc::sim::BoneData& made : {by_hand, *read}) {
            const osc::sim::BoneData bones = made;
            CHECK(bones.find_bone(first) == 1);
            CHECK(bones.find_bone(second) == 2);
            CHECK(bones.find_bone("Root") == 0);
            for (const char* absent : {"ATTACHPOINT", "attachpoint", "root", "Attach", ""}) {
                CHECK(bones.find_bone(absent) == -1);
            }
            CHECK(bones.find_bone(std::string_view("xxAttachPointyy").substr(2, 11)) ==
                  bones.find_bone("AttachPoint"));
        }
    }
    CHECK(osc::sim::BoneData{}.find_bone("Root") == -1);
}

TEST_CASE("Of bones with the same name, the one Moho's search meets first is found", "[scm]") {
    struct Layout {
        std::vector<TestBone> bones;
        int found;
    };
    const auto bone = [](const char* name) { return TestBone{name, 0, 0, 0, 1, 0, 0, 0, -1}; };
    // CAniSkel::FindBoneIndex halves the bones sorted by strcmp, then index: (low + high) >> 1.
    const std::vector<Layout> layouts = {
        {{bone("base"), bone("pod"), bone("pod")}, 1}, // base, pod 1, pod 2
        {{bone("root"), bone("pod"), bone("pod")}, 2}, // pod 1, pod 2, root
        {{bone("Root"), bone("pod"), bone("tail"), bone("pod"), bone("arm")}, 1},
        {{bone("base"), bone("arm"), bone("leg"), bone("pod"), bone("pod")}, 4},
    };
    for (const Layout& layout : layouts) {
        const auto read = osc::sim::parse_scm_bones(scm_with(layout.bones));
        REQUIRE(read.has_value());
        CHECK(read->find_bone("pod") == layout.found);
    }
}

TEST_CASE("A blueprint's TargetBones are found by their exact names, else the unit's centre",
          "[scm][targetpoints]") {
    osc::lua::LuaState lua;
    lua_State* L = lua.raw();
    osc::blueprints::BlueprintStore store(L);
    REQUIRE(lua.do_string("return {BlueprintId = 'walker',"
                          " Display = {MeshBlueprint = '/walker_mesh'},"
                          " AI = {TargetBones = {'Head', 'head', 'HEAD', 'Tail'}}}")
                .ok());
    store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
    lua_pop(L, 1);
    REQUIRE(
        lua.do_string("__blueprints = {['/walker_mesh'] = {LODs = {{MeshName = '/w.scm'}}}}").ok());
    auto files = std::make_unique<osc::test::MemoryMount>();
    files->add("/w.scm", scm_with({{"Root", 0, 0, 0, 1, 0, 0, 0, -1},
                                   {"Head", 0, 8, 0, 1, 0, 0, 0, 0},
                                   {"head", 0, 3, 0, 1, 0, 0, 0, 0}}));
    osc::vfs::VirtualFileSystem vfs;
    vfs.mount("/", std::move(files));
    osc::sim::BoneCache cache(&vfs, &store);

    const osc::sim::BoneData* bones = cache.get("walker", L);
    REQUIRE(bones->bone_count() == 3);
    CHECK(bones->target_bones == std::vector<osc::i32>{1, 2, -1, -1});
    osc::sim::Unit unit;
    unit.set_size_y(2.0f);
    unit.set_bone_data(bones);
    CHECK(unit.target_point(0).y == 8.0f);
    CHECK(unit.target_point(1).y == 3.0f);
    CHECK(unit.target_point(2).y == 1.0f);
    CHECK(unit.target_point(3).y == 1.0f);
}

TEST_CASE("SCM and SCA parsers reject malformed indices, overflows, and break bone cycles",
          "[scm][security]") {
    // 1. SCM bone self-parent / cycle is broken to root (-1) instead of hanging walks
    auto cyclic = scm_with({{"a", 0, 0, 0, 1, 0, 0, 0, 1}, {"b", 0, 0, 0, 1, 0, 0, 0, 0}});
    const auto parsed_bones = osc::sim::parse_scm_bones(cyclic);
    REQUIRE(parsed_bones.has_value());
    REQUIRE(parsed_bones->bones.size() == 2);
    CHECK(parsed_bones->bones[0].parent_index == -1);

    // 2. SCM mesh rejects vertex indices >= vert_count
    auto mesh_data = scm_with({{"root", 0, 0, 0, 1, 0, 0, 0, -1}});
    const osc::u32 vert_offset = static_cast<osc::u32>(mesh_data.size());
    mesh_data.resize(mesh_data.size() + 68, 0); // 1 vertex
    const osc::u32 index_offset = static_cast<osc::u32>(mesh_data.size());
    const std::array<osc::u16, 3> bad_indices = {0, 0, 99}; // 99 >= vert_count (1)
    mesh_data.insert(mesh_data.end(), reinterpret_cast<const char*>(bad_indices.data()),
                     reinterpret_cast<const char*>(bad_indices.data()) + sizeof(bad_indices));
    const osc::u32 vert_count = 1;
    const osc::u32 index_count = 3;
    std::memcpy(mesh_data.data() + 16, &vert_offset, 4);
    std::memcpy(mesh_data.data() + 24, &vert_count, 4);
    std::memcpy(mesh_data.data() + 28, &index_offset, 4);
    std::memcpy(mesh_data.data() + 32, &index_count, 4);
    CHECK_FALSE(osc::sim::parse_scm_mesh(mesh_data).has_value());

    // 3. SCA rejects out-of-bounds link_offset / anim_offset and bone-count overflow
    std::vector<char> bad_sca(64, 0);
    std::memcpy(bad_sca.data(), "ANIM", 4);
    const osc::u32 ver = 5;
    const osc::u32 frames = 1;
    const osc::f32 dur = 1.0f;
    const osc::u32 bones = 1;
    const osc::u32 name_off = 36;
    const osc::u32 link_off = 999999; // past EOF
    const osc::u32 anim_off = 999999; // past EOF
    const osc::u32 frame_sz = 36;
    std::memcpy(bad_sca.data() + 4, &ver, 4);
    std::memcpy(bad_sca.data() + 8, &frames, 4);
    std::memcpy(bad_sca.data() + 12, &dur, 4);
    std::memcpy(bad_sca.data() + 16, &bones, 4);
    std::memcpy(bad_sca.data() + 20, &name_off, 4);
    std::memcpy(bad_sca.data() + 24, &link_off, 4);
    std::memcpy(bad_sca.data() + 28, &anim_off, 4);
    std::memcpy(bad_sca.data() + 32, &frame_sz, 4);
    CHECK_FALSE(osc::sim::parse_sca(bad_sca).has_value());
}
