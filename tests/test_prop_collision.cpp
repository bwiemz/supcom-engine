#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "lua/lua_state.hpp"
#include "sim/collision.hpp"
#include "sim/entity_registry.hpp"
#include "sim/manipulator.hpp"
#include "sim/prop.hpp"
#include "sim/sim_random.hpp"
#include "sim/sim_state.hpp"
#include "sim/steering.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <memory>
#include <string>
#include <vector>

using namespace osc;
using namespace osc::sim;
using Catch::Matchers::WithinAbs;

namespace {

const Quaternion kUpright{0, 0, 0, 1};

struct Scene {
    lua::LuaState lua;
    EntityRegistry registry;
    SimRandom random;
    Unit* unit = nullptr;
    Prop* tree = nullptr;

    Scene(f32 size_x, f32 size_z) {
        lua_State* L = lua.raw();
        auto u = std::make_unique<Unit>();
        u->set_size_xz(size_x, size_z);
        u->set_size_y(0.5f);
        lua_newtable(L);
        u->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        unit = u.get();
        registry.register_entity(std::move(u));
        unit->set_velocity({2, 0, 0});

        auto p = std::make_unique<Prop>();
        p->set_position({0.9f, 0, 0});
        CollisionShape shape;
        shape.type = CollisionShapeType::BOX;
        shape.cy = 1;
        shape.sx = 0.5f;
        shape.sy = 1;
        shape.sz = 0.5f;
        p->set_default_collision_shape(shape);
        REQUIRE(lua.do_string("calls = {} "
                              "tree = {OnCollision = function(self, other, nx, ny, nz, depth) "
                              "table.insert(calls, {other = other, nx = nx, ny = ny, nz = nz, "
                              "depth = depth}) end}")
                    .ok());
        lua_getglobal(L, "tree");
        p->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        tree = p.get();
        registry.register_entity(std::move(p));
        lua_rawgeti(L, LUA_REGISTRYINDEX, unit->lua_table_ref());
        lua_setglobal(L, "unit");
    }

    int calls_after(u32 first_tick, u32 ticks, bool moho = false) {
        for (u32 t = first_tick; t < first_tick + ticks; ++t) {
            collide_surface(registry, lua.raw(), random, *unit, t, moho);
        }
        lua_State* L = lua.raw();
        lua_getglobal(L, "calls");
        const int n = luaL_getn(L, -1);
        lua_pop(L, 1);
        return n;
    }
};

CollisionShape box_shape(f32 sx, f32 sy, f32 sz) {
    CollisionShape shape;
    shape.type = CollisionShapeType::BOX;
    shape.sx = sx;
    shape.sy = sy;
    shape.sz = sz;
    return shape;
}

struct Cells {
    lua::LuaState lua;
    SimState sim{lua.raw(), nullptr};

    Cells() {
        sim.entity_registry().init_spatial_grid(64, 64);
        REQUIRE(lua.do_string("met = {}").ok());
    }

    void prop(const std::string& name, f32 x, f32 z) {
        lua_State* L = lua.raw();
        auto p = std::make_unique<Prop>();
        p->set_position({x, 0, z});
        p->set_default_collision_shape(box_shape(0.4f, 0.5f, 0.4f));
        const std::string script =
            "prop = {OnCollision = function() table.insert(met, '" + name + "') end}";
        REQUIRE(lua.do_string(script).ok());
        lua_getglobal(L, "prop");
        p->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        sim.entity_registry().register_entity(std::move(p));
    }

    Unit& unit(const Vector3& at, f32 sx, f32 sy, f32 sz, u32 order = 0, f32 density = 0.49f,
               const char* motion = "RULEUMT_Land", const char* layer = "Land") {
        auto u = std::make_unique<Unit>();
        u->set_army(0);
        u->set_position(at);
        u->set_size_xz(sx, sz);
        u->set_size_y(sy);
        u->set_default_collision_shape(box_shape(sx * 0.5f, sy * 0.5f, sz * 0.5f));
        u->set_average_density(density);
        u->set_max_speed(100.0f);
        u->set_motion_type(motion);
        u->set_layer(layer);
        if (order != 0) {
            UnitCommand cmd;
            cmd.type = CommandType::Move;
            cmd.command_id = order;
            u->push_command(cmd, true);
        }
        Unit& made = *u;
        sim.entity_registry().register_entity(std::move(u));
        return made;
    }

    std::string collide(Unit& owner) {
        owner.set_motion_velocity({0.2f, 0, 0});
        const u32 tick = EntityRegistry::moho_id(owner.entity_id());
        collide_surface(sim.entity_registry(), lua.raw(), sim.random(), owner, tick, true);
        REQUIRE(lua.do_string("met_list = table.concat(met, ' ')").ok());
        lua_State* L = lua.raw();
        lua_getglobal(L, "met_list");
        const std::string met = lua_tostring(L, -1);
        lua_pop(L, 1);
        return met;
    }
};

} // namespace

TEST_CASE("Two boxes meet along their least overlap, the normal toward the shape", "[collision]") {
    const OrientedBox unit = oriented_box({0, 0, 0}, kUpright, {0.7f, 1, 0.7f});
    const auto east = box_contact(oriented_box({1, 0, 0}, kUpright, {0.5f, 0.5f, 0.5f}), unit);
    REQUIRE(east);
    CHECK_THAT(east->depth, WithinAbs(0.2, 1e-6));
    CHECK(east->normal.x == 1.0f);
    CHECK(east->normal.y == 0.0f);
    CHECK(east->normal.z == 0.0f);

    const auto west = box_contact(oriented_box({-1, 0, 0}, kUpright, {0.5f, 0.5f, 0.5f}), unit);
    REQUIRE(west);
    CHECK(west->normal.x == -1.0f);

    CHECK_FALSE(box_contact(oriented_box({1.3f, 0, 0}, kUpright, {0.5f, 0.5f, 0.5f}), unit));
}

TEST_CASE("A moving unit's box calls a prop's OnCollision on the ticks its id matches mod 5",
          "[collision][lua]") {
    Scene scene(1, 1);
    const u32 id = osc::sim::EntityRegistry::moho_id(scene.unit->entity_id());
    CHECK(scene.calls_after(id + 1, 4) == 0);
    CHECK(scene.calls_after(id + 5, 1) == 1);
    CHECK(scene.lua
              .do_string("local c = calls[1] "
                         "assert(c.other == unit, 'other') "
                         "assert(c.nx == 1 and c.ny == 0 and c.nz == 0, 'normal') "
                         "assert(math.abs(c.depth - 0.1) < 1e-5, 'depth ' .. c.depth)")
              .ok());
}

TEST_CASE("Only a unit over 0.2 in SizeX by SizeZ, and moving, runs into props",
          "[collision][lua]") {
    Scene small(0.4f, 0.5f);
    CHECK(small.calls_after(0, 10) == 0);

    Scene still(1, 1);
    still.unit->set_velocity({0.009f, 0, 0});
    CHECK(still.calls_after(0, 10) == 0);
}

TEST_CASE("With Moho pathing a unit made on a prop runs into it only if its motion type moves it",
          "[collision][lua]") {
    const auto [motion, calls] = GENERATE(table<const char*, int>(
        {{"RULEUMT_Land", 1}, {"RULEUMT_None", 0}, {"RULEUMT_Special", 0}}));
    Scene scene(1, 1);
    scene.unit->set_velocity({0, 0, 0});
    scene.unit->set_motion_type(motion);
    INFO(motion);
    CHECK(scene.calls_after(0, 5, true) == calls);
}

TEST_CASE("A unit queued for deletion runs into no prop", "[collision][lua]") {
    const auto [moho, queued, calls] = GENERATE(table<bool, bool, int>(
        {{false, false, 1}, {false, true, 0}, {true, false, 1}, {true, true, 0}}));
    Scene scene(1, 1);
    scene.unit->set_motion_type("RULEUMT_Land");
    if (queued) {
        scene.registry.destroy(*scene.unit);
    }
    INFO("moho pathing " << moho << ", queued " << queued);
    CHECK(scene.calls_after(0, 5, moho) == calls);
}

TEST_CASE("The prop grid finds a prop where it stands, after it moves, until it goes",
          "[collision]") {
    EntityRegistry registry;
    registry.init_spatial_grid(64, 64);
    auto p = std::make_unique<Prop>();
    p->set_position({10, 0, 10});
    CollisionShape shape;
    shape.type = CollisionShapeType::BOX;
    shape.sx = 0.5f;
    shape.sy = 0.5f;
    shape.sz = 0.5f;
    p->set_default_collision_shape(shape);
    Prop* prop = p.get();
    const EntityId id = registry.register_entity(std::move(p));
    std::vector<Entity*> near;

    registry.props_touching(10.6f, 10, 11, 10.2f, near);
    CHECK(near == std::vector<Entity*>{prop});
    registry.props_touching(30, 30, 31, 31, near);
    CHECK(near.empty());

    prop->set_position({30.5f, 0, 30.5f});
    registry.props_touching(30, 30, 31, 31, near);
    CHECK(near.empty());
    registry.advance_coords();
    registry.props_touching(30, 30, 31, 31, near);
    CHECK(near == std::vector<Entity*>{prop});
    registry.props_touching(10, 10, 11, 11, near);
    CHECK(near.empty());

    registry.unregister_entity(id);
    registry.props_touching(30, 30, 31, 31, near);
    CHECK(near.empty());
}

TEST_CASE("A unit's box meets props in the collision cells' order: along a row, row after row, "
          "the last linked first",
          "[collision][lua][surface_collision]") {
    Cells w;
    w.prop("r2", 6.5f, 10.0f);
    w.prop("x2", 10.0f, 6.5f);
    w.prop("a", 6.5f, 6.5f);
    w.prop("b", 6.0f, 6.0f);
    Unit& owner = w.unit({8, 0, 8}, 6, 1, 6);
    CHECK(w.collide(owner) == "b a x2 r2");
}

TEST_CASE("A unit on the owner's order ends its collisions, the props after it too",
          "[collision][lua][surface_collision]") {
    const auto [x, z, met] = GENERATE(table<f32, f32, const char*>(
        {{6.0f, 6.0f, ""}, {10.0f, 6.5f, "p"}, {10.0f, 10.0f, "p q"}}));
    Cells w;
    w.prop("p", 6.5f, 6.5f);
    w.prop("q", 6.5f, 10.0f);
    w.unit({x, 0, z}, 0.8f, 0.5f, 0.8f, 7);
    Unit& owner = w.unit({8, 0, 8}, 6, 1, 6, 7);
    INFO("the unit on its order at " << x << ", " << z);
    CHECK(w.collide(owner) == met);
}

TEST_CASE("Units in one collision cell meet the owner the last linked first",
          "[collision][surface_collision]") {
    const bool other_first = GENERATE(true, false);
    Cells w;
    Unit* other = nullptr;
    if (other_first) {
        other = &w.unit({6.5f, 0, 6.5f}, 0.8f, 0.5f, 0.8f, 3);
        w.unit({6.0f, 0, 6.0f}, 0.8f, 0.5f, 0.8f, 7);
    } else {
        w.unit({6.0f, 0, 6.0f}, 0.8f, 0.5f, 0.8f, 7);
        other = &w.unit({6.5f, 0, 6.5f}, 0.8f, 0.5f, 0.8f, 3);
    }
    Unit& owner = w.unit({8, 0, 8}, 6, 1, 6, 7);
    w.collide(owner);
    INFO("the other linked first: " << other_first);
    CHECK(other->pushed() == !other_first);
}

TEST_CASE("A push splits by Moho's masses along Wm3's normalized direction, to the bit",
          "[collision][surface_collision]") {
    Cells w;
    Unit& other = w.unit({32, 0, 32}, 0.6f, 0.4f, 0.9f, 0, 0.65f);
    Unit& owner = w.unit({32.3f, 0, 32.55f}, 2, 0.5f, 2);
    w.collide(owner);
    CHECK(other.motion_velocity().x == -0.502614737f);
    CHECK(other.motion_velocity().z == -0.921461403f);
}

TEST_CASE("A unit in the NAVAL category runs into nothing, one on water without it does",
          "[collision][surface_collision]") {
    const bool naval = GENERATE(true, false);
    Cells w;
    Unit& other = w.unit({8, 0, 8}, 0.8f, 0.5f, 0.8f, 0, 0.49f, "RULEUMT_Water", "Water");
    Unit& owner = w.unit({8.3f, 0, 8}, 2, 0.5f, 2, 0, 0.49f, "RULEUMT_Water", "Water");
    if (naval) {
        owner.add_category("NAVAL");
    }
    w.collide(owner);
    INFO("NAVAL: " << naval);
    CHECK(other.pushed() == !naval);
}
