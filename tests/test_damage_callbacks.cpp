#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "sim/projectile.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

extern "C" {
#include <lua.h>
}

#include <memory>
#include <string>

namespace {

struct CallbackWorld {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    CallbackWorld() {
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.entity_registry().init_spatial_grid(512, 512);
        lua_State* L = state.raw();
        REQUIRE(state
                    .do_string("return {BlueprintId = 'tank', Categories = {'LAND'},"
                               " Defense = {MaxHealth = 1000}}")
                    .ok());
        store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
        lua_pop(L, 1);
        REQUIRE(state
                    .do_string("return {BlueprintId = 'truck', Categories = {'LAND'},"
                               " Defense = {MaxHealth = 164}}")
                    .ok());
        store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
        lua_pop(L, 1);
        store.expose_to_lua(L);
        REQUIRE(state
                    .do_string(R"(
            heard = {}
            vectors = {}
            Tank = setmetatable({
                OnDamageBy = function(self, army)
                    table.insert(heard, self.name .. ' by ' .. army)
                end,
                OnDamage = function(self, instigator, amount, vector)
                    table.insert(heard, self.name .. ' ' .. amount)
                    vectors[self.name] = vector
                end,
                OnExtraDamageDealt = function(self, type)
                    table.insert(heard, self.name .. ' extra ' .. type)
                end,
            }, {__index = moho.unit_methods})
            Tank.__index = Tank
            Truck = setmetatable({
                OnDamage = function(self, instigator, amount)
                    moho.entity_methods.AdjustHealth(self, instigator, -amount)
                    if moho.entity_methods.GetHealth(self) <= 0 then
                        table.insert(heard, self.name .. ' killed')
                    end
                end,
                OnHealthChanged = function(self, new, old)
                    table.insert(heard, self.name .. ' ' .. old .. '>' .. new)
                end,
            }, {__index = Tank})
            Truck.__index = Truck
            ShieldClass = setmetatable({
                OnGetDamageAbsorption = function(self, instigator, amount)
                    return math.min(self:GetHealth(), amount)
                end,
                OnDamage = function(self, instigator, amount)
                    table.insert(heard, 'shield ' .. amount)
                end,
            }, {__index = function(_, k) return moho.shield_methods[k] or moho.entity_methods[k] end})
            ShieldClass.__index = ShieldClass
            function tank(name, army, x, y)
                local u = CreateUnit('tank', army, x, y or 0, 100)
                u.name = name
                return u
            end
            function truck(name, army, x)
                local u = CreateUnit('truck', army, x, 0, 100)
                u.name = name
                return u
            end
            function heard_as_text()
                return table.concat(heard, ', ')
            end
        )")
                    .ok());
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        lua_pushstring(L, "tank");
        lua_getglobal(L, "Tank");
        lua_rawset(L, -3);
        lua_pushstring(L, "truck");
        lua_getglobal(L, "Truck");
        lua_rawset(L, -3);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }

    bool check(const std::string& code) {
        auto r = state.do_string(code);
        UNSCOPED_INFO((r.ok() ? std::string() : r.error().message));
        return r.ok();
    }
};

} // namespace

TEST_CASE("A unit hears OnDamageBy with its attacker's army before OnDamage", "[damage]") {
    const int army = GENERATE(1, 2);
    const bool area = GENERATE(false, true);
    CAPTURE(army, area);
    CallbackWorld w;
    REQUIRE(w.check("attacker = tank('attacker', " + std::to_string(army) +
                    ", 90) victim = tank('victim', 2, 100)"));
    REQUIRE(w.check(area ? "DamageArea(attacker, {100, 0, 100}, 2, 10, 'Normal', true)"
                         : "Damage(attacker, {90, 0, 100}, victim, 10, 'Normal')"));
    const std::string expected = "victim by " + std::to_string(army) + ", victim 10";
    CHECK(w.check("assert(heard_as_text() == '" + expected + "', heard_as_text())"));
}

TEST_CASE("A blast deals a shield it meets what passes it, as it does the units, then what it "
          "absorbs",
          "[damage]") {
    const bool ring = GENERATE(false, true);
    CAPTURE(ring);
    CallbackWorld w;
    REQUIRE(w.check(R"(
        attacker = tank('attacker', 1, 150)
        local gen = tank('gen', 2, 100)
        shield = setmetatable({}, ShieldClass)
        _c_CreateShield(shield, {Owner = gen, Size = 20, ShieldMaxHealth = 1000})
        shield:SetCollisionShape('Sphere', 0, 0, 0, 10)
        shield:SetHealth(shield, 30)
        tank('outside', 2, 114)
    )"));
    REQUIRE(w.check(ring ? "DamageRing(attacker, {112, 0, 100}, 0.1, 5, 100, 'Normal', false)"
                         : "DamageArea(attacker, {112, 0, 100}, 5, 100, 'Normal', false)"));
    const char* expected = ring ? "shield 70, outside by 1, outside 100"
                                : "shield 70, outside by 1, outside 100, shield 30";
    CHECK(w.check(std::string("assert(heard_as_text() == '") + expected + "', heard_as_text())"));
}

TEST_CASE("A blast just under a sphere shield's surface is stopped by it, one deeper is not",
          "[damage]") {
    const bool deep = GENERATE(false, true);
    CAPTURE(deep);
    CallbackWorld w;
    REQUIRE(w.check(R"(
        attacker = tank('attacker', 1, 150)
        local gen = tank('gen', 2, 100)
        shield = setmetatable({}, ShieldClass)
        _c_CreateShield(shield, {Owner = gen, Size = 20, ShieldMaxHealth = 1000})
        shield:SetCollisionShape('Sphere', 0, 0, 0, 10)
        shield:SetHealth(shield, 30)
        tank('under', 2, 109)
    )"));
    REQUIRE(w.check(std::string("DamageArea(attacker, {") + (deep ? "109.8" : "109.95") +
                    ", 0.5, 100}, 1, 100, 'Normal', false)"));
    const char* expected = deep ? "under 100" : "under 70";
    CHECK(w.check(std::string("assert(string.find(heard_as_text(), '") + expected +
                  "', 1, true), heard_as_text())"));
}

TEST_CASE("A blast inside a box shield is stopped by it, and what stands on its face is under it",
          "[damage]") {
    CallbackWorld w;
    REQUIRE(w.check(R"(
        attacker = tank('attacker', 1, 150)
        local gen = tank('gen', 2, 100)
        shield = setmetatable({}, ShieldClass)
        _c_CreateShield(shield, {Owner = gen, Size = 20, ShieldMaxHealth = 1000})
        shield:SetCollisionShape('Box', 0, 0, 0, 5, 5, 5)
        shield:SetHealth(shield, 30)
        tank('inside', 2, 103)
        tank('face', 2, 105)
        DamageArea(attacker, {103, 0.5, 100}, 3, 100, 'Normal', false)
    )"));
    CHECK(w.check(R"(
        local text = heard_as_text()
        assert(string.find(text, 'inside 70', 1, true), text)
        assert(string.find(text, 'face 70', 1, true), text)
        assert(string.find(text, 'shield 30$'), text)
    )"));
}

TEST_CASE("A shield has no blueprint", "[damage]") {
    CallbackWorld w;
    REQUIRE(w.check(R"(
        shield = setmetatable({}, ShieldClass)
        _c_CreateShield(shield, {Owner = tank('gen', 2, 100), Size = 20, ShieldMaxHealth = 1000})
        assert(shield:GetBlueprint() == nil)
    )"));
    int shields = 0;
    w.sim.entity_registry().for_each([&](const osc::sim::Entity& e) {
        if (e.is_shield()) {
            ++shields;
            CHECK(e.blueprint_id().empty());
        }
    });
    CHECK(shields == 1);
}

TEST_CASE("A blast's vector runs from its centre to what it hits, height and all", "[damage]") {
    const bool ring = GENERATE(false, true);
    CAPTURE(ring);
    CallbackWorld w;
    REQUIRE(w.check("attacker = tank('attacker', 1, 150) victim = tank('victim', 2, 103, 1)"));
    REQUIRE(w.check(ring ? "DamageRing(attacker, {100, 5, 100}, 0.1, 8, 10, 'Normal', false)"
                         : "DamageArea(attacker, {100, 5, 100}, 8, 10, 'Normal', false)"));
    CHECK(w.check(R"(
        local v = vectors.victim
        assert(v, 'no vector: ' .. heard_as_text())
        local p = moho.entity_methods.GetPosition(victim)
        local want = {p[1] - 100, p[2] - 5, p[3] - 100}
        for i = 1, 3 do
            assert(math.abs(v[i] - want[i]) < 1e-4,
                string.format('%g,%g,%g, not %g,%g,%g', v[1], v[2], v[3], want[1], want[2], want[3]))
        end
    )"));
}

TEST_CASE(
    "A unit hears OnHealthChanged as its health enters another quarter, at once, the quarters "
    "as Moho rounds them",
    "[damage]") {
    CallbackWorld w;
    REQUIRE(w.check("attacker = tank('attacker', 1, 90) victim = truck('truck', 2, 100)"));
    CHECK(w.check(R"(
        Damage(attacker, {90, 0, 100}, victim, 100, 'Normal')
        assert(heard_as_text() == 'truck by 1, truck 0.75>0.25', heard_as_text())
        heard = {}
        moho.entity_methods.SetHealth(victim, nil, 92)
        moho.entity_methods.AdjustHealth(victim, nil, 31)
        assert(heard_as_text() == 'truck 0.25>0.5, truck 0.5>0.75', heard_as_text())
    )"));
}

TEST_CASE("A unit hears OnHealthChanged unfinished, and on the hit that kills it before it dies",
          "[damage]") {
    const bool unfinished = GENERATE(false, true);
    CAPTURE(unfinished);
    CallbackWorld w;
    REQUIRE(w.check("attacker = tank('attacker', 1, 90) victim = truck('truck', 2, 100)"));
    w.sim.entity_registry().for_each([&](osc::sim::Entity& e) {
        if (e.is_unit() && e.blueprint_id() == "truck") {
            static_cast<osc::sim::Unit&>(e).set_is_being_built(unfinished);
        }
    });
    CHECK(w.check(R"(
        Damage(attacker, {90, 0, 100}, victim, 200, 'Normal')
        assert(heard_as_text() == 'truck by 1, truck 0.75>0, truck killed', heard_as_text())
    )"));
}

TEST_CASE(
    "A hit spares its instigator, or the launcher of a shot that instigates it, unless it may "
    "hurt itself",
    "[damage]") {
    const bool area = GENERATE(false, true);
    const bool shot = GENERATE(false, true);
    CAPTURE(area, shot);
    CallbackWorld w;
    REQUIRE(w.check("victim = tank('victim', 1, 100) other = tank('other', 2, 101)"));
    if (shot) {
        osc::sim::EntityId launcher;
        w.sim.entity_registry().for_each([&](osc::sim::Entity& e) {
            if (e.is_unit() && e.position().x == 100.0f) {
                launcher = e.entity_id();
            }
        });
        auto owned = std::make_unique<osc::sim::Projectile>();
        owned->launcher_id = launcher;
        owned->set_army(0);
        osc::sim::Projectile& p = *owned;
        w.sim.entity_registry().register_entity(std::move(owned));
        lua_State* L = w.state.raw();
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, &p);
        lua_rawset(L, -3);
        lua_setglobal(L, "instigator");
    } else {
        REQUIRE(w.check("instigator = victim"));
    }
    if (area) {
        REQUIRE(w.check("DamageArea(instigator, {100, 0, 100}, 3, 10, 'Normal', true, false)"));
        CHECK(w.check("assert(heard_as_text() == 'other by 1, other 10', heard_as_text())"));
        REQUIRE(w.check("heard = {} DamageArea(instigator, {100, 0, 100}, 3, 10, 'Normal', true, "
                        "true)"));
        CHECK(w.check("assert(heard_as_text() == 'victim by 1, victim 10, other by 1, other 10' or "
                      "heard_as_text() == 'other by 1, other 10, victim by 1, victim 10', "
                      "heard_as_text())"));
    } else {
        REQUIRE(w.check("Damage(instigator, {100, 0, 100}, victim, 10, 'Normal')"));
        REQUIRE(w.check("Damage(instigator, {100, 0, 100}, other, 10, 'Normal')"));
        CHECK(w.check("assert(heard_as_text() == 'other by 1, other 10', heard_as_text())"));
    }
}

TEST_CASE("A blast that may hurt its instigator still spares it as an ally", "[damage]") {
    CallbackWorld w;
    REQUIRE(w.check("attacker = tank('attacker', 1, 100) tank('other', 2, 101)"));
    REQUIRE(w.check("DamageArea(attacker, {100, 0, 100}, 3, 10, 'Normal', false, true)"));
    CHECK(w.check("assert(heard_as_text() == 'other by 1, other 10', heard_as_text())"));
}

TEST_CASE("A unit its armour lets take at least double hears OnExtraDamageDealt before OnDamage",
          "[damage]") {
    const bool area = GENERATE(false, true);
    const bool doubled = GENERATE(false, true);
    CAPTURE(area, doubled);
    CallbackWorld w;
    REQUIRE(w.check("attacker = tank('attacker', 1, 90) victim = tank('victim', 2, 100)"));
    REQUIRE(w.check(std::string("victim:AlterArmor('Searing', ") + (doubled ? "2" : "1.5") + ")"));
    REQUIRE(w.check(area ? "DamageArea(attacker, {100, 0, 100}, 2, 10, 'Searing', false)"
                         : "Damage(attacker, {90, 0, 100}, victim, 10, 'Searing')"));
    const std::string expected =
        doubled ? "victim by 1, victim extra Searing, victim 20" : "victim by 1, victim 15";
    CHECK(w.check("assert(heard_as_text() == '" + expected + "', heard_as_text())"));
}
