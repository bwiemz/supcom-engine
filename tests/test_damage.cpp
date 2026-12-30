#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"

extern "C" {
#include <lua.h>
}

#include <cmath>
#include <cstdio>
#include <string>

namespace {

struct DamageWorld {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    DamageWorld() {
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        lua_State* L = state.raw();
        REQUIRE(state
                    .do_string("return {BlueprintId = 'tank', Categories = {'LAND', 'MOBILE'},"
                               " Defense = {MaxHealth = 100}}")
                    .ok());
        store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
        lua_pop(L, 1);
        store.expose_to_lua(L);
        REQUIRE(run(R"(
            Tank = setmetatable({
                OnDamage = function(self, instigator, amount)
                    self.hits = (self.hits or 0) + 1
                end,
                OnKilled = function(self) end,
            }, {__index = moho.unit_methods})
            Tank.__index = Tank
        )"));
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        lua_pushstring(L, "tank");
        lua_getglobal(L, "Tank");
        lua_rawset(L, -3);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }

    bool run(const char* code) {
        auto r = state.do_string(code);
        UNSCOPED_INFO((r.ok() ? std::string() : r.error().message));
        return r.ok();
    }

    void register_boxed_crate() {
        sim.entity_registry().init_spatial_grid(512, 512);
        lua_State* L = state.raw();
        REQUIRE(
            state
                .do_string("return {BlueprintId = 'crate', Categories = {'LAND'},"
                           " Defense = {MaxHealth = 100}, SizeX = 0.5, SizeY = 0.5, SizeZ = 0.5}")
                .ok());
        store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
        lua_pop(L, 1);
        store.expose_to_lua(L);
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_rawget(L, LUA_REGISTRYINDEX);
        lua_pushstring(L, "crate");
        lua_getglobal(L, "Tank");
        lua_rawset(L, -3);
        lua_pop(L, 1);
    }
};

} // namespace

TEST_CASE("Damage passes over a dying unit and DamageArea still reaches it", "[damage]") {
    for (const bool dying : {false, true}) {
        CAPTURE(dying);
        DamageWorld w;
        REQUIRE(w.run(R"(
            shooter = CreateUnit('tank', 1, 0, 0, 0)
            victim = CreateUnit('tank', 2, 5, 0, 0)
        )"));
        if (dying) {
            REQUIRE(w.run("victim:Kill()"));
        }
        REQUIRE(w.run(R"(
            Damage(shooter, {0, 0, 0}, victim, 10, 'Normal')
            point = victim.hits or 0
            DamageArea(shooter, {5, 0, 0}, 2, 10, 'Normal', false)
            area = (victim.hits or 0) - point
        )"));
        CHECK(w.run(dying ? "assert(point == 0, point)" : "assert(point == 1, point)"));
        CHECK(w.run("assert(area == 1, area)"));
    }
}

TEST_CASE("A blast reaches units in its collision cells' order, not by id", "[damage]") {
    DamageWorld w;
    w.register_boxed_crate();
    REQUIRE(w.run(R"(
        order = {}
        Tank.OnDamage = function(self) table.insert(order, self.tag) end
        local function crate(tag, x, z)
            local u = CreateUnit('crate', 2, x, 0, z)
            u.tag = tag
        end
        crate('below', 10, 14)
        crate('first', 10, 10)
        crate('second', 10.5, 10.5)
        crate('along', 14, 10)
        DamageArea(nil, {12, 0, 12}, 6, 1, 'Normal', true, true)
        area = table.concat(order, ' ')
        order = {}
        DamageRing(nil, {12, 0, 12}, 0.1, 6, 1, 'Normal', true, true)
        ring = table.concat(order, ' ')
    )"));
    CHECK(w.run("assert(area == 'second first along below', area)"));
    CHECK(w.run("assert(ring == area, ring)"));
}

TEST_CASE("A blast calls OnDamage on a destroyed unit and on one that can't take damage",
          "[damage]") {
    DamageWorld w;
    w.register_boxed_crate();
    REQUIRE(w.run(R"(
        guarded = CreateUnit('crate', 2, 10, 0, 10)
        guarded.CanTakeDamage = false
        gone = CreateUnit('crate', 2, 11, 0, 10)
        moho.entity_methods.Destroy(gone)
        DamageArea(nil, {10.5, 0, 10}, 3, 1, 'Normal', true, true)
    )"));
    CHECK(w.run("assert(guarded.hits == 1, tostring(guarded.hits))"));
    CHECK(w.run("assert(gone.hits == 1, tostring(gone.hits))"));
}

TEST_CASE("A blast reaches a shape that reaches into its radius, not one that touches it, and "
          "nothing without a shape",
          "[damage]") {
    const int shape = GENERATE(0, 1, 2);
    const osc::f32 radius = GENERATE(2.0f, 4.0f);
    const int step = GENERATE(-1, 0, 1);
    CAPTURE(shape, radius, step);
    DamageWorld w;
    w.register_boxed_crate();
    REQUIRE(w.run("crate = CreateUnit('crate', 2, 10, 0, 10)"));
    if (shape == 1) {
        REQUIRE(w.run("crate:SetCollisionShape('Sphere', 0, 0.25, 0, 0.25)"));
    } else if (shape == 2) {
        REQUIRE(w.run("crate:SetCollisionShape('None')"));
    }
    const osc::f32 r = step == 0 ? radius : std::nextafter(radius, step > 0 ? 10.0f : 0.0f);
    const osc::f32 x = shape == 2 ? 10.0f : 10.25f + radius;
    char blast[160];
    std::snprintf(blast, sizeof blast,
                  "DamageArea(nil, {%.17g, 0.25, 10}, %.17g, 1, 'Normal', true, true)",
                  static_cast<double>(x), static_cast<double>(r));
    REQUIRE(w.run(blast));
    const bool reached = shape != 2 && step > 0;
    CHECK(w.run(reached ? "assert(crate.hits == 1, tostring(crate.hits))"
                        : "assert(crate.hits == nil, tostring(crate.hits))"));
}

TEST_CASE("Rings that share a radius strike what touches it once", "[damage]") {
    DamageWorld w;
    w.register_boxed_crate();
    REQUIRE(w.run(R"(
        near = CreateUnit('crate', 2, 22.25, 0, 20)
        far = CreateUnit('crate', 2, 20, 0, 24.25)
        DamageArea(nil, {20, 0.25, 20}, 2, 1, 'Normal', true, true)
        DamageRing(nil, {20, 0.25, 20}, 2, 4, 1, 'Normal', true, true)
        DamageRing(nil, {20, 0.25, 20}, 4, 6, 1, 'Normal', true, true)
    )"));
    CHECK(w.run("assert(near.hits == 1, tostring(near.hits))"));
    CHECK(w.run("assert(far.hits == 1, tostring(far.hits))"));
}

TEST_CASE("A blueprint's shape is a box of 1 without sizes, a point with zero sizes, and its "
          "CollisionShape's sphere or none",
          "[damage]") {
    const int kind = GENERATE(0, 1, 2, 3);
    const bool past = GENERATE(false, true);
    CAPTURE(kind, past);
    const char* fields = "";
    if (kind == 1) {
        fields = ", SizeX = 0, SizeY = 0, SizeZ = 0";
    } else if (kind == 2) {
        fields = ", CollisionShape = 'Sphere'";
    } else if (kind == 3) {
        fields = ", CollisionShape = 'None'";
    }
    std::string bp = "return {BlueprintId = 'flat', Categories = {'LAND'}";
    bp += ", Defense = {MaxHealth = 100}";
    bp += fields;
    bp += "}";
    DamageWorld w;
    w.sim.entity_registry().init_spatial_grid(512, 512);
    lua_State* L = w.state.raw();
    REQUIRE(w.state.do_string(bp).ok());
    w.store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
    lua_pop(L, 1);
    w.store.expose_to_lua(L);
    lua_pushstring(L, "__osc_unit_script_classes");
    lua_rawget(L, LUA_REGISTRYINDEX);
    lua_pushstring(L, "flat");
    lua_getglobal(L, "Tank");
    lua_rawset(L, -3);
    lua_pop(L, 1);
    REQUIRE(w.run("flat = CreateUnit('flat', 2, 10, 0, 10)"));
    char blast[160];
    std::snprintf(blast, sizeof blast, "DamageArea(nil, {%s, 10}, %.17g, 1, 'Normal', true, true)",
                  kind == 1 ? "11, 0" : "11.5, 0.5",
                  static_cast<double>(past ? std::nextafter(1.0f, 2.0f) : 1.0f));
    REQUIRE(w.run(blast));
    const bool hit = past && kind != 3;
    CHECK(w.run(hit ? "assert(flat.hits == 1, tostring(flat.hits))"
                    : "assert(flat.hits == nil, tostring(flat.hits))"));
}

TEST_CASE("A blast asks the shields in its reach to absorb in id order, as they come, move and go",
          "[damage]") {
    DamageWorld w;
    w.sim.entity_registry().init_spatial_grid(512, 512);
    REQUIRE(w.run(R"(
        asked = {}
        ShieldClass = setmetatable({
            OnGetDamageAbsorption = function(self)
                table.insert(asked, self.tag)
                return 0
            end,
        }, {__index = function(_, k) return moho.shield_methods[k] or moho.entity_methods[k] end})
        ShieldClass.__index = ShieldClass
        owners = {CreateUnit('tank', 1, 400, 0, 400), CreateUnit('tank', 2, 400, 0, 400)}
        shields = {}
        function shield(tag, army, x, z, radius)
            local s = setmetatable({tag = tag}, ShieldClass)
            _c_CreateShield(s, {Owner = owners[army], Size = 2 * radius, ShieldMaxHealth = 1000})
            s:SetCollisionShape('Sphere', 0, 0, 0, radius)
            s:SetPosition({x, 0, z}, true)
            shields[tag] = s
        end
        function blast()
            asked = {}
            DamageArea(nil, {100, 0, 100}, 3, 10, 'Normal', true, true)
            return table.concat(asked, ' ')
        end
        shield('a', 2, 110, 100, 8)
        shield('b', 1, 100, 111, 9)
        shield('far', 1, 300, 300, 20)
        shield('c', 2, 135, 100, 33)
        shield('d', 1, 90, 90, 12)
        shield('short', 1, 112, 100, 8)
    )"));
    // Army 1's ids are all below army 2's.
    CHECK(w.run("local got = blast() assert(got == 'b d a c', got)"));
    REQUIRE(w.run(R"(
        shields.d:Destroy()
        shield('e', 1, 100, 92, 6)
        shields.a:SetPosition({200, 0, 200}, true)
        shields.far:SetPosition({70, 0, 100}, true)
        shields.far:SetCollisionShape('Sphere', 0, 0, 0, 28)
        shields.short:SetCollisionShape('Sphere', 0, 0, 0, 10)
    )"));
    CHECK(w.run("local got = blast() assert(got == 'b far short e c', got)"));
    REQUIRE(w.run("shields.a:SetPosition({110, 0, 100}, true)"
                  " shields.c:SetCollisionShape('Sphere', 0, 0, 0, 2)"));
    CHECK(w.run("local got = blast() assert(got == 'b far short e a', got)"));
}

TEST_CASE("Whether a unit can take damage is its script's to say: a hit always calls its OnDamage",
          "[damage]") {
    DamageWorld w;
    REQUIRE(w.run(R"(
        shooter = CreateUnit('tank', 1, 0, 0, 0)
        victim = CreateUnit('tank', 2, 5, 0, 0)
        victim.CanTakeDamage = false
    )"));
    CHECK(w.run("assert(moho.unit_methods.SetCanTakeDamage == nil)"));
    lua_State* L = w.state.raw();
    lua_getglobal(L, "victim");
    lua_pushstring(L, "_c_object");
    lua_rawget(L, -2);
    static_cast<osc::sim::Unit*>(lua_touserdata(L, -1))->set_can_take_damage(false);
    lua_pop(L, 2);

    SECTION("a script's Damage") {
        REQUIRE(w.run("Damage(shooter, {0, 0, 0}, victim, 10, 'Normal')"));
        CHECK(w.run("assert(victim.hits == 1, tostring(victim.hits))"));
    }
    SECTION("a weapon's DoInstaHit") {
        osc::sim::Weapon weapon;
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, &weapon);
        lua_rawset(L, -3);
        lua_setglobal(L, "gun");
        REQUIRE(w.run("moho.weapon_methods.DoInstaHit(gun, 0, victim, 10)"));
        CHECK(w.run("assert(victim.hits == 1, tostring(victim.hits))"));
    }
}
