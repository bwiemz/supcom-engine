// Moho's coordinate list (Sim::mCoordEntities): the order AdvanceCoords commits moves in, seen
// through a collision cell, which gives the entity relinked last first.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "sim/collision_cells.hpp"
#include "sim/entity_registry.hpp"
#include "sim/manipulator.hpp"
#include "sim/projectile.hpp"
#include "sim/prop.hpp"
#include "sim/sim_state.hpp"
#include "sim/state_io.hpp"
#include "sim/unit.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <memory>
#include <string>
#include <vector>

using osc::f32;
using osc::i32;
using osc::sim::CollisionCells;
using osc::sim::CollisionShape;
using osc::sim::CollisionShapeType;
using osc::sim::Entity;
using osc::sim::EntityId;
using osc::sim::EntityRegistry;
using osc::sim::Projectile;
using osc::sim::Prop;
using osc::sim::SimState;
using osc::sim::Unit;

namespace {

CollisionShape box() {
    CollisionShape s;
    s.type = CollisionShapeType::BOX;
    s.sx = 0.5f;
    s.sy = 0.5f;
    s.sz = 0.5f;
    return s;
}

struct World {
    osc::lua::LuaState lua;
    SimState sim{lua.raw(), nullptr};

    World() {
        osc::lua::register_sim_bindings(lua, sim);
        osc::lua::register_moho_bindings(lua, sim);
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.entity_registry().init_spatial_grid(512, 512);
    }

    EntityRegistry& reg() { return sim.entity_registry(); }

    EntityId add(std::unique_ptr<Entity> e, const char* name, const char* methods, f32 z) {
        e->set_position({10, 0, z});
        e->set_default_collision_shape(box());
        e->set_max_health(100);
        e->set_health(100);
        Entity* raw = e.get();
        const EntityId id = reg().register_entity(std::move(e));
        lua_State* L = lua.raw();
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, raw);
        lua_rawset(L, -3);
        lua_pushvalue(L, -1);
        lua_setglobal(L, name);
        raw->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        REQUIRE(lua.do_string(std::string("setmetatable(") + name +
                              ", {__index = function(_, k) return moho." + methods +
                              "[k] or moho.entity_methods[k] end})")
                    .ok());
        return id;
    }

    EntityId unit(const char* name, i32 army, f32 z) {
        auto u = std::make_unique<Unit>();
        u->set_army(army);
        return add(std::move(u), name, "unit_methods", z);
    }

    void east(EntityId id) {
        Entity& e = *reg().find(id);
        e.set_position({e.position().x + 4, 0, e.position().z});
    }

    std::vector<EntityId> cell(f32 x, bool units, bool props, bool others) {
        std::vector<EntityId> ids;
        for (const Entity* e : reg().collision_cells().gather(
                 CollisionCells::query_rect(x - 1.5f, 8.5f, x + 1.5f, 11.5f), units, props,
                 others)) {
            ids.push_back(e->entity_id());
        }
        return ids;
    }
};

struct Call {
    const char* lua;
    i32 old_army;
    i32 new_army;
    bool old_first;
};

} // namespace

TEST_CASE("These calls move an entity to the coordinate list's tail, so it relinks after the "
          "others of its tick; the rest leave it in place",
          "[coord_list]") {
    const Call call = GENERATE(
        Call{"", 0, 0, false}, Call{"old:SetHealth(nil, 99)", 0, 0, true},
        Call{"new:SetHealth(nil, 99)", 0, 0, false}, Call{"old:SetHealth(nil, 100)", 0, 0, false},
        Call{"old:SetHealth(nil, 99) new:SetHealth(nil, 99)", 0, 0, false},
        Call{"new:SetHealth(nil, 99) old:SetHealth(nil, 99)", 0, 0, true},
        Call{"old:SetScale(1)", 0, 0, true}, Call{"old:SetDrawScale(1)", 0, 0, true},
        Call{"old:InitIntel('ARMY_1', 'Radar', 10)", 0, 0, true},
        Call{"old:SetIntelRadius('Vision', 2)", 0, 0, true},
        Call{"old:EnableIntel('Vision')", 0, 0, true},
        Call{"old:DisableIntel('Vision')", 0, 0, true},
        Call{"old:SetVizToAllies('Intel')", 0, 0, false},
        Call{"old:SetStrategicUnderlay('icon_land_generic')", 0, 0, true},
        Call{"old:SetStrategicUnderlay('')", 0, 0, false},
        Call{"old:SetStrategicUnderlay('/textures/icon')", 0, 0, false},
        Call{"old:Destroy()", 0, 0, true},
        Call{"SetAllianceOneWay('ARMY_1', 'ARMY_2', 'Enemy')", 0, 1, true},
        Call{"SetAllianceOneWay('ARMY_1', 'ARMY_2', 'Enemy')", 1, 0, false},
        Call{"SetAlliance('ARMY_1', 'ARMY_2', 'Enemy')", 0, 1, false},
        Call{"SetAlliance('ARMY_2', 'ARMY_1', 'Enemy')", 0, 1, true},
        Call{"old:SetHealth(nil, 99) SetAllianceOneWay('ARMY_1', 'ARMY_2', 'Enemy')", 0, 0, false},
        Call{"old:SetHealth(nil, 99) SetAllianceOneWay('ARMY_2', 'ARMY_1', 'Enemy')", 0, 0, true});
    CAPTURE(call.lua, call.old_army, call.new_army);
    World w;
    const EntityId old_id = w.unit("old", call.old_army, 9.0f);
    const EntityId new_id = w.unit("new", call.new_army, 11.0f);
    REQUIRE(w.lua.do_string(call.lua).ok());
    w.east(old_id);
    w.east(new_id);
    w.reg().advance_coords();
    const std::vector<EntityId> expected = call.old_first ? std::vector<EntityId>{old_id, new_id}
                                                          : std::vector<EntityId>{new_id, old_id};
    CHECK(w.cell(14, true, false, false) == expected);
}

TEST_CASE("A prop joins the coordinate list's tail as it moves and leaves it once still; any "
          "other entity leaves it every beat",
          "[coord_list]") {
    const bool prop = GENERATE(true, false);
    CAPTURE(prop);
    World w;
    const auto make = [&](const char* name) {
        return prop ? w.add(std::make_unique<Prop>(), name, "prop_methods", 10.0f)
                    : w.add(std::make_unique<Entity>(), name, "entity_methods", 10.0f);
    };
    const EntityId a = make("a");
    const EntityId b = make("b");
    const std::vector<EntityId> a_first{a, b};
    const std::vector<EntityId> b_first{b, a};
    const auto cell = [&](f32 x) { return w.cell(x, false, true, true); };

    w.east(b);
    w.east(a);
    w.sim.tick();
    CHECK(cell(14) == b_first);

    w.sim.tick();
    w.east(b);
    w.east(a);
    w.sim.tick();
    CHECK(cell(18) == a_first);

    w.east(a);
    w.east(b);
    w.sim.tick();
    CHECK(cell(22) == (prop ? a_first : b_first));

    w.sim.tick();
    w.east(a);
    w.east(b);
    w.sim.tick();
    CHECK(cell(26) == b_first);
}

TEST_CASE("A projectile's motion tick moves it to the coordinate list's tail", "[coord_list]") {
    World w;
    REQUIRE(w.lua.do_string("__blueprints = {shell = {Physics = {}}}").ok());
    const auto shot = [&](const char* name) {
        auto p = std::make_unique<Projectile>();
        p->set_blueprint_id("shell");
        p->velocity = {40, 0, 0};
        return w.add(std::move(p), name, "projectile_methods", 10.0f);
    };
    const EntityId first = shot("first");
    const EntityId second = shot("second");
    for (const EntityId id : {second, first}) {
        static_cast<Projectile*>(w.reg().find(id))->update(0.1, w.reg(), w.lua.raw(), nullptr, 1);
    }
    w.reg().advance_coords();
    CHECK(w.cell(14, false, false, true) == std::vector<EntityId>{first, second});
}

TEST_CASE("A loaded game keeps the coordinate list's order", "[coord_list][save]") {
    World played;
    const EntityId old_id = played.unit("old", 0, 9.0f);
    const EntityId new_id = played.unit("new", 0, 11.0f);
    REQUIRE(played.lua.do_string("old:SetHealth(nil, 99)").ok());
    lua_settop(played.lua.raw(), 0);
    const std::vector<osc::u8> bytes = osc::sim::save_sim_state(played.sim);

    World loaded;
    REQUIRE(osc::sim::load_sim_state(loaded.sim, bytes).empty());
    loaded.east(old_id);
    loaded.east(new_id);
    loaded.reg().advance_coords();
    CHECK(loaded.cell(14, true, false, false) == std::vector<EntityId>{old_id, new_id});
}

TEST_CASE("SetStrategicUnderlay with an absolute path keeps the underlay the unit had",
          "[coord_list]") {
    World w;
    const EntityId id = w.unit("u", 0, 9.0f);
    REQUIRE(w.lua.do_string("u:SetStrategicUnderlay('icon_land_generic')").ok());
    REQUIRE(w.lua.do_string("u:SetStrategicUnderlay('/textures/icon')").ok());
    CHECK(w.reg().find(id)->strategic_underlay() == "icon_land_generic");
    REQUIRE(w.lua.do_string("u:SetStrategicUnderlay('c:\\\\icon')").ok());
    CHECK(w.reg().find(id)->strategic_underlay() == "icon_land_generic");
    REQUIRE(w.lua.do_string("u:SetStrategicUnderlay('')").ok());
    CHECK(w.reg().find(id)->strategic_underlay().empty());
}
