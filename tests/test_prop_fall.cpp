#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/bone_data.hpp"
#include "sim/prop.hpp"
#include "sim/sim_state.hpp"

extern "C" {
#include <lua.h>
}

#include <memory>
#include <vector>

using namespace osc;
using namespace osc::sim;
using Catch::Matchers::WithinAbs;

namespace {

Vector3 up_of(const Prop& p) {
    return quat_rotate(p.orientation(), {0, 1, 0});
}

constexpr f32 kGround = 10.0f;

struct TreeOnGround {
    lua::LuaState lua;
    SimState sim{lua.raw(), nullptr};
    Prop* tree = nullptr;

    TreeOnGround() {
        lua::register_sim_bindings(lua, sim);
        lua::register_moho_bindings(lua, sim);
        std::vector<u16> heights(17 * 17, static_cast<u16>(kGround * 128.0f));
        sim.set_terrain(std::make_unique<map::Terrain>(
            map::Heightmap(16, 16, 1.0f / 128.0f, std::move(heights)), 0.0f, false));
        auto owned = std::make_unique<Prop>();
        tree = owned.get();
        tree->set_position({8.0f, kGround, 8.0f});
        sim.entity_registry().register_entity(std::move(owned));
        lua_State* L = lua.raw();
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, tree);
        lua_rawset(L, -3);
        lua_setglobal(L, "tree");
        run("tree.Blueprint = {SizeX = 1}");
    }

    void run(const char* code) {
        const auto result = lua.do_string(code);
        INFO((result.ok() ? std::string() : result.error().message));
        REQUIRE(result.ok());
    }

    f32 height_after(int ticks) {
        for (int i = 0; i < ticks; ++i) {
            sim.tick();
        }
        return tree->pending_position().y;
    }
};

const char* const kSink = "moho.prop_methods.SinkAway(tree, -0.1)";
const char* const kFall = "moho.prop_methods.FallDown(tree):Whack(1, 0, 0, 0.1, true)";

} // namespace

TEST_CASE("A whacked tree falls over tick by tick toward the whack", "[prop]") {
    Prop tree;
    tree.fall_down(1.0f);
    tree.whack(1, 0, 0.25f, true);

    tree.step_fall(nullptr);
    CHECK_THAT(tree.fall_angle, WithinAbs(0.25, 1e-6));
    CHECK_THAT(up_of(tree).x, WithinAbs(std::sin(0.25), 1e-5));
    CHECK_THAT(up_of(tree).y, WithinAbs(std::cos(0.25), 1e-5));

    tree.step_fall(nullptr);
    CHECK_THAT(tree.fall_angle, WithinAbs(0.525, 1e-6));

    int ticks = 2;
    while (tree.fall_angle < 1.5707963f && ticks < 50) {
        tree.step_fall(nullptr);
        ++ticks;
    }
    CHECK(ticks == 5);
    CHECK_THAT(up_of(tree).x, WithinAbs(1.0, 1e-5));
    CHECK_THAT(up_of(tree).y, WithinAbs(0.0, 1e-5));
    CHECK(tree.fall_speed == 0.0f);
}

TEST_CASE("A tree whacked without breaking sways back upright", "[prop]") {
    Prop tree;
    tree.fall_down(1.0f);
    tree.whack(0, -1, 0.05f, false);
    f32 most = 0;
    for (int i = 0; i < 40; ++i) {
        tree.step_fall(nullptr);
        most = std::max(most, std::fabs(up_of(tree).z));
    }
    CHECK(most > 0.04f);
    CHECK_THAT(up_of(tree).y, WithinAbs(1.0, 1e-3));
}

TEST_CASE("A whacked tree turns as the original game's, to the bit", "[prop]") {
    struct Turn {
        int tick;
        Quaternion q;
    };
    struct Case {
        const char* name;
        f32 nx, nz, force;
        bool breaks;
        std::vector<Turn> turns;
    };
    // Retail's, probed (tree-fall): trees made at heading 0, whacked, their orientation each tick.
    const std::vector<Case> cases{
        {"b1",
         1,
         0,
         1,
         true,
         {{1, {-2.09563567e-008f, 0, -0.47942552f, 0.87758255f}},
          {2, {-3.09086197e-008f, -2.66453526e-015f, -0.707106769f, 0.707106829f}}}},
        {"b2",
         0.6f,
         0.8f,
         1,
         true,
         {{1, {0.383540422f, 0, -0.287655324f, 0.87758255f}},
          {2, {0.565685451f, 0, -0.424264133f, 0.707106829f}}}},
        {"b3",
         -0.3f,
         -0.954f,
         1,
         true,
         {{1, {-0.457345426f, 0, 0.143819377f, 0.87758255f}},
          {2, {-0.674540699f, 1.4901163e-008f, 0.212119818f, 0.707106769f}}}},
        {"w1",
         0,
         1,
         0.25f,
         true,
         {{1, {0.124674723f, 0, 0, 0.992197692f}},
          {2, {0.259495735f, 0, 0, 0.965744317f}},
          {3, {0.413459301f, 0, 0, 0.910522699f}},
          {4, {0.591263711f, 0, 0, 0.806478322f}},
          {5, {0.707106829f, 0, 0, 0.707106829f}}}},
        {"s1",
         0.8f,
         -0.6f,
         0.3f,
         false,
         {{1, {-0.0896629095f, 0, -0.119550526f, 0.9887712f}},
          {3, {-0.0449577682f, 1.86264493e-009f, -0.0599437021f, 0.997188807f}},
          {4, {7.33892769e-009f, 1.62981473e-009f, 1.4901163e-008f, 1}},
          {5, {0.0224947315f, 1.74375037e-009f, 0.0299929753f, 0.999297082f}},
          {7, {0.0112493271f, 1.86264493e-009f, 0.0149991093f, 0.999824226f}},
          {8, {-1.30105784e-008f, 1.84809323e-009f, -1.86264515e-008f, 1}}}},
        {"s2",
         -1,
         0,
         0.05f,
         false,
         {{1, {-1.09266884e-009f, 0, 0.0249973498f, 0.999687493f}},
          {4, {7.77156117e-016f, 0, -1.86264515e-008f, 1}}}},
    };
    for (const Case& c : cases) {
        INFO(c.name);
        Prop tree;
        tree.fall_down(1.0f);
        tree.whack(c.nx, c.nz, c.force, c.breaks);
        Quaternion want{0, 0, 0, 1};
        size_t next = 0;
        for (int t = 1; t <= 15; ++t) {
            tree.step_fall(nullptr);
            if (next < c.turns.size() && c.turns[next].tick == t) {
                want = c.turns[next++].q;
            }
            INFO("tick " << t);
            const Quaternion& q = tree.orientation();
            CHECK(q.x == want.x);
            CHECK(q.y == want.y);
            CHECK(q.z == want.z);
            CHECK(q.w == want.w);
        }
    }
}

TEST_CASE("MotorFallDown:Whack leaves the tree standing until its motor runs", "[prop][lua]") {
    lua::LuaState lua;
    SimState sim(lua.raw(), nullptr);
    lua::register_sim_bindings(lua, sim);
    lua::register_moho_bindings(lua, sim);
    auto owned = std::make_unique<Prop>();
    Prop& tree = *owned;
    sim.entity_registry().register_entity(std::move(owned));
    lua_State* L = lua.raw();
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, &tree);
    lua_rawset(L, -3);
    lua_setglobal(L, "tree");

    REQUIRE(lua.do_string("motor = moho.prop_methods.FallDown(tree) "
                          "whacked = motor:Whack(1, 0, 0, 0.25, true)")
                .ok());
    CHECK_THAT(up_of(tree).y, WithinAbs(1.0, 1e-6));
    CHECK(lua.do_string("assert(whacked == motor)").ok());
}

TEST_CASE("A tree told to sink goes down a tenth of its rate a tick", "[prop][lua]") {
    TreeOnGround w;
    w.run(kSink);
    CHECK_THAT(w.height_after(20), WithinAbs(kGround - 0.2, 1e-4));
    CHECK_THAT(w.height_after(20), WithinAbs(kGround - 0.4, 1e-4));
}

TEST_CASE("A sinking tree told to fall stops sinking and uproots", "[prop][lua]") {
    TreeOnGround w;
    w.run(kSink);
    const f32 sunk = w.height_after(20);
    REQUIRE_THAT(sunk, WithinAbs(kGround - 0.2, 1e-4));

    w.run(kFall);
    int held = 0;
    f32 height = w.height_after(1);
    while (w.tree->fall_angle <= 0.785398f && held < 50) {
        CHECK(height == sunk);
        ++held;
        height = w.height_after(1);
    }
    CHECK(held > 1);
    CHECK(height > sunk);
    CHECK_THAT(w.height_after(20), WithinAbs(kGround + 0.1, 1e-4));
    CHECK_THAT(w.height_after(20), WithinAbs(kGround + 0.1, 1e-4));
}

TEST_CASE("A falling tree told to sink stops falling and sinks", "[prop][lua]") {
    TreeOnGround w;
    w.run(kFall);
    REQUIRE(w.height_after(2) == kGround);
    const f32 angle = w.tree->fall_angle;
    const Vector3 up = up_of(*w.tree);
    REQUIRE(angle > 0.0f);

    w.run(kSink);
    CHECK_THAT(w.height_after(20), WithinAbs(kGround - 0.2, 1e-4));
    CHECK(w.tree->fall_angle == angle);
    CHECK_THAT(up_of(*w.tree).x, WithinAbs(up.x, 1e-6));
}

TEST_CASE("A script-made prop's blueprint id is in lower case with forward slashes",
          "[prop][lua]") {
    BoneData bones;
    bones.bones.emplace_back().name = "Pine06_Big_V1";
    bones.name_to_index["Pine06_Big_V1"] = 0;
    TreeOnGround w;
    w.tree->set_bone_data(&bones);
    lua_State* L = w.lua.raw();
    const auto made_id = [&](const std::string& call) {
        w.run(("made = " + call).c_str());
        lua_getglobal(L, "made");
        REQUIRE(lua_istable(L, -1));
        lua_pushstring(L, "_c_object");
        lua_rawget(L, -2);
        const auto* prop = static_cast<const Entity*>(lua_touserdata(L, -1));
        lua_pop(L, 2);
        REQUIRE(prop);
        return prop->blueprint_id();
    };
    const std::string want = "/env/evergreen/props/trees/pine06_big_v1_prop.bp";
    for (const std::string id : {
             "'/env/evergreen/props/trees/pine06_big_v1_prop.bp'",
             "'/env/Evergreen/Props/Trees/Pine06_Big_V1_prop.bp'",
             "'\\\\env\\\\evergreen\\\\props\\\\trees\\\\Pine06_Big_V1_prop.bp'",
         }) {
        INFO(id);
        CHECK(made_id("CreatePropHPR(" + id + ", 1, 2, 3, 0, 0, 0)") == want);
        CHECK(made_id("moho.prop_methods.CreatePropAtBone(tree, 'Pine06_Big_V1', " + id + ")") ==
              want);
    }
}
