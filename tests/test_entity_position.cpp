#include <catch2/catch_test_macros.hpp>

#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "sim/entity.hpp"
#include "sim/sim_state.hpp"

extern "C" {
#include <lua.h>
}

#include <memory>
#include <string>

using namespace osc;

namespace {

sim::Entity& add_entity(lua::LuaState& lua, sim::SimState& sim, const char* name,
                        const sim::Vector3& at) {
    auto owned = std::make_unique<sim::Entity>();
    sim::Entity& entity = *owned;
    sim.entity_registry().register_entity(std::move(owned));
    entity.set_position(at);
    entity.place_now();
    lua_State* L = lua.raw();
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, &entity);
    lua_rawset(L, -3);
    lua_setglobal(L, name);
    return entity;
}

} // namespace

TEST_CASE("GetPosition refills one table per entity, as Moho's position cache", "[lua]") {
    lua::LuaState lua;
    sim::SimState sim(lua.raw(), nullptr);
    lua::register_moho_bindings(lua, sim);
    sim::Entity& a = add_entity(lua, sim, "a", {10, 5, 20});
    add_entity(lua, sim, "b", {30, 6, 40});
    const auto check = [&](const std::string& code) {
        const auto r = lua.do_string(code);
        INFO(code);
        CHECK(r.ok());
    };

    check("p = moho.entity_methods.GetPosition(a) p[2] = p[2] - 2 edited = p[2] "
          "q = moho.entity_methods.GetPosition(a)");
    check("assert(rawequal(p, q))");
    check("assert(edited == 3 and p[2] == 5 and p.y == 5)");
    check("other = moho.entity_methods.GetPosition(b) "
          "assert(not rawequal(p, other) and other[1] == 30 and p[1] == 10)");

    a.set_position({11, 5, 21});
    a.place_now();
    check(
        "assert(p[1] == 10) moho.entity_methods.GetPosition(a) assert(p[1] == 11 and p[3] == 21)");
}

TEST_CASE("dirty_coords_ converges transforms in two advances and survives paused unregistration",
          "[entity][coords]") {
    sim::EntityRegistry reg;
    reg.init_spatial_grid(128, 128);

    auto make = [&](sim::Vector3 p) -> sim::Entity& {
        auto e = std::make_unique<sim::Entity>();
        e->set_position(p);
        const sim::EntityId id = reg.register_entity(std::move(e));
        return *reg.find(id);
    };

    sim::Entity& a = make({10.0f, 0.0f, 10.0f});
    sim::Entity& b = make({20.0f, 0.0f, 20.0f});

    // First advance places both entities; second confirms idle convergence.
    reg.advance_coords();
    CHECK(a.position().x == 10.0f);
    CHECK(a.last_position().x == 10.0f);
    CHECK_FALSE(a.needs_coord_advance());

    // Setting an identical finite orientation/position leaves idle entities out of dirty_coords_.
    a.set_position({10.0f, 0.0f, 10.0f});
    a.set_orientation(a.orientation());
    CHECK_FALSE(a.in_dirty_coords());

    // Moving `a` requires two advances: tick 1 commits position (last_position != position),
    // tick 2 converges last_position == position and drops `a` from dirty_coords_.
    a.set_position({15.0f, 0.0f, 10.0f});
    CHECK(a.in_dirty_coords());
    reg.advance_coords();
    CHECK(a.position().x == 15.0f);
    CHECK(a.last_position().x == 10.0f);
    CHECK(a.in_dirty_coords());

    reg.advance_coords();
    CHECK(a.position().x == 15.0f);
    CHECK(a.last_position().x == 15.0f);
    CHECK_FALSE(a.in_dirty_coords());

    // Unregistering and garbage-collecting a dirty entity before the next advance_coords()
    // (as happens on a paused beat) must not leave a dangling pointer in dirty_coords_.
    b.set_position({25.0f, 0.0f, 20.0f});
    CHECK(b.in_dirty_coords());
    reg.unregister_entity(b.entity_id());
    reg.collect_garbage();
    a.set_position({18.0f, 0.0f, 10.0f});
    reg.advance_coords();
    CHECK(a.position().x == 18.0f);
    CHECK(a.last_position().x == 15.0f);
}
