#include <catch2/catch_test_macros.hpp>

#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "sim/bounded_props.hpp"
#include "sim/prop.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/state_io.hpp"
#include "sim/world_snapshot.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <memory>
#include <string>
#include <vector>

using osc::sim::BoundedProps;
using osc::sim::Prop;
using osc::sim::SimState;

namespace {

struct Wrecks {
    osc::lua::LuaState lua;
    SimState sim{lua.raw(), nullptr};
    std::vector<osc::sim::EntityId> ids;

    Wrecks() { osc::lua::register_moho_bindings(lua, sim); }

    osc::sim::EntityId add(double mass) {
        auto p = std::make_unique<Prop>();
        Prop* raw = p.get();
        const osc::sim::EntityId id = sim.entity_registry().register_entity(std::move(p));
        lua_State* L = lua.raw();
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, raw);
        lua_rawset(L, -3);
        lua_pushvalue(L, -1);
        lua_setglobal(L, "wreck");
        raw->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        REQUIRE(
            lua.do_string("moho.prop_methods.AddBoundedProp(wreck, " + std::to_string(mass) + ")")
                .ok());
        ids.push_back(id);
        return id;
    }

    bool alive(osc::sim::EntityId id) const {
        const osc::sim::Entity* e = sim.entity_registry().find(id);
        return e && !e->destroyed();
    }
};

} // namespace

TEST_CASE("Bounded props leave lowest priority first, then oldest", "[sim][props]") {
    BoundedProps bounded;
    std::vector<Prop> props(4);
    bounded.insert(50, 3, &props[0]);
    bounded.insert(20, 7, &props[1]);
    const osc::i32 old20 = bounded.insert(20, 2, &props[2]);
    bounded.insert(90, 1, &props[3]);

    CHECK(bounded.lowest() == &props[2]);
    bounded.remove(old20);
    CHECK(bounded.lowest() == &props[1]);
    bounded.pop_lowest();
    CHECK(bounded.lowest() == &props[0]);
    bounded.pop_lowest();
    CHECK(bounded.lowest() == &props[3]);
    CHECK(bounded.size() == 1);
}

TEST_CASE("AddBoundedProp destroys the cheapest wreck past 1000", "[sim][props][lua]") {
    Wrecks w;
    const osc::sim::EntityId cheap = w.add(10.4);
    for (int i = 0; i < 998; ++i) {
        w.add(500.0);
    }
    const osc::sim::EntityId twelve = w.add(12.0);
    REQUIRE(w.sim.bounded_props().size() == 1000);
    CHECK(w.alive(cheap));

    w.add(300.0);
    CHECK_FALSE(w.alive(cheap));
    CHECK(w.alive(twelve));
    CHECK(w.sim.bounded_props().size() == 1000);
}

TEST_CASE("A destroyed bounded prop leaves the count when freed", "[sim][props][lua]") {
    Wrecks w;
    w.add(5.0);
    REQUIRE(w.lua.do_string("first = wreck").ok());
    const osc::sim::EntityId second = w.add(6.0);
    REQUIRE(w.lua.do_string("moho.prop_methods.Destroy(first)").ok());
    CHECK(w.sim.bounded_props().size() == 2);
    w.sim.tick();
    CHECK(w.sim.bounded_props().size() == 1);
    CHECK(w.sim.bounded_props().lowest() == w.sim.entity_registry().find(second));
}

TEST_CASE("Bounded props survive a save and load", "[sim][props][save]") {
    Wrecks w;
    w.add(40.0);
    const osc::sim::EntityId cheap = w.add(7.0);
    const auto bytes = osc::sim::save_sim_state(w.sim);

    osc::lua::LuaState lua;
    SimState loaded(lua.raw(), nullptr);
    REQUIRE(osc::sim::load_sim_state(loaded, bytes).empty());
    CHECK(loaded.bounded_props().size() == 2);
    CHECK(loaded.bounded_props().lowest() == loaded.entity_registry().find(cheap));
}

TEST_CASE("After a load the wrecks past 1000 go in the order they would have gone",
          "[sim][props][save]") {
    Wrecks played;
    for (int i = 0; i < 1000; ++i) {
        played.add(i % 3 == 0 ? 400.0 : 500.0);
    }
    for (int i = 5; i < 1000; i += 90) {
        osc::sim::Entity* wreck = played.sim.entity_registry().find(played.ids[i]);
        REQUIRE(wreck);
        played.sim.entity_registry().destroy(*wreck);
    }
    played.sim.tick();
    REQUIRE(played.sim.bounded_props().size() == 988);
    for (int i = 0; i < 12; ++i) {
        played.add(400.0);
    }

    std::vector<osc::u8> snapshot;
    lua_settop(played.lua.raw(), 0);
    const std::string unsaved = osc::sim::save_snapshot(played.sim, snapshot);
    INFO(unsaved);
    REQUIRE(unsaved.empty());
    Wrecks restored;
    lua_settop(restored.lua.raw(), 0);
    const std::string err = osc::sim::load_snapshot(restored.sim, snapshot);
    INFO(err);
    REQUIRE(err.empty());
    REQUIRE(restored.sim.bounded_props().size() == 1000);

    for (int i = 0; i < 100; ++i) {
        INFO("wreck " << i << " past 1000");
        const osc::sim::EntityId goes = played.sim.bounded_props().lowest()->entity_id();
        CHECK(restored.sim.bounded_props().lowest()->entity_id() == goes);
        const osc::sim::EntityId added = played.add(900.0);
        CHECK(restored.add(900.0) == added);
        CHECK_FALSE(played.alive(goes));
        REQUIRE_FALSE(restored.alive(goes));
    }
    played.sim.tick();
    restored.sim.tick();
    CHECK(restored.sim.compute_sync_checksum() == played.sim.compute_sync_checksum());
}

TEST_CASE("Evicting a bounded prop past 1000 tombstones StaticPropTable and drops it",
          "[sim][props][snapshot]") {
    Wrecks w;
    const osc::sim::EntityId cheap = w.add(10.0);
    for (int i = 0; i < 999; ++i) {
        w.add(500.0);
    }
    osc::sim::WorldSnapshot before;
    osc::sim::capture_world(w.sim, before);
    REQUIRE(before.static_props != nullptr);
    REQUIRE(before.static_props->entities.size() == 1000);
    CHECK(before.find(cheap) != nullptr);

    const osc::sim::EntityId added = w.add(300.0);
    osc::sim::WorldSnapshot after;
    osc::sim::capture_world(w.sim, after);
    REQUIRE(after.static_props != nullptr);
    CHECK(after.static_props.get() == before.static_props.get());
    CHECK(after.static_prop_tombstones == std::vector<osc::sim::EntityId>{cheap});
    CHECK(after.total_entity_count() == 1000);
    CHECK(after.find(cheap) == nullptr);
    CHECK(after.find(added) != nullptr);
}
