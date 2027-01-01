// A ground unit let go of in the air, as Moho's CUnitMotion has it (faf-re unit/CUnitMotion.cpp,
// NotifyDetached and CalcMoveBallistic): it falls from where it hung, at the speed it was carried,
// and alive where it lands it drives on, unless it can't stand there, is off the playable area or
// isn't upright.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/sim_state.hpp"
#include "sim/state_io.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"

#include <fmt/format.h>

extern "C" {
#include <lua.h>
}

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

using Catch::Approx;
using osc::f32;
using osc::sim::Unit;
using osc::sim::Vector3;

namespace {

/// A sim on flat ground at height 10, under water to 15 if `water`, with a tank, an aircraft that
/// can carry it, and a crane that hangs where it is put. Their script class records what it is
/// told.
struct World {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    explicit World(bool water = false) {
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 3;
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        std::vector<osc::u16> heights(static_cast<size_t>(257) * 257, 1280);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(
            std::make_unique<osc::map::Terrain>(std::move(hm), water ? 15.0f : 0.0f, water));
        sim.build_pathfinding_grid();
        sim.set_moho_pathing(true);
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_game_setup(game);
        lua_State* L = state.raw();
        for (const char* bp : {
                 "{BlueprintId = 'tank', Categories = {'LAND', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1, SizeY = 1, SizeZ = 1,"
                 " Footprint = {SizeX = 1, SizeZ = 1, OccupancyCaps = 1},"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 3, MaxAcceleration = 3,"
                 " TurnRate = 90}}",
                 "{BlueprintId = 'lifter', Categories = {'AIR', 'MOBILE', 'TRANSPORTATION'},"
                 " Defense = {MaxHealth = 100}, SizeX = 2, SizeY = 1, SizeZ = 2,"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Air = {CanFly = true, MaxAirspeed = 12, KMove = 0.8, KMoveDamping = 2,"
                 " StartTurnDistance = 5, AutoLandTime = 0},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 12, Elevation = 10}}",
                 "{BlueprintId = 'crane', Categories = {'AIR', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1, SizeY = 1, SizeZ = 1,"
                 " Footprint = {SizeX = 1, SizeZ = 1}, Air = {CanFly = true, MaxAirspeed = 1},"
                 " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 1, Elevation = 10}}",
             }) {
            REQUIRE(state.do_string(std::string("return ") + bp).ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        }
        store.expose_to_lua(L);
        REQUIRE(state
                    .do_string(R"(
                        told = {}
                        Told = setmetatable({}, {__index = function(_, name)
                            return moho.unit_methods[name] or moho.entity_methods[name]
                        end})
                        Told.__index = Told
                        function Told:OnKilled() end
                        function Told:OnLayerChange(new, old)
                            if self == tank then table.insert(told, 'layer ' .. new .. ' ' .. old) end
                        end
                        function Told:OnMotionStateChange(new, old)
                            if self == tank then table.insert(told, 'state ' .. new .. ' ' .. old) end
                        end
                        function Told:OnImpact(with) table.insert(told, 'impact ' .. with) end
                        function Told:OnTransportDetach(bone, unit)
                            table.insert(told, 'detached')
                        end
                    )")
                    .ok());
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        for (const char* id : {"tank", "lifter", "crane"}) {
            lua_pushstring(L, id);
            lua_getglobal(L, "Told");
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0);
    }

    /// Make a unit, a script global named as its blueprint.
    Unit& make(const std::string& bp, f32 x, f32 z) {
        REQUIRE(run(bp + " = CreateUnit('" + bp + "', 1, " + std::to_string(x) + ", 10, " +
                    std::to_string(z) + ")")
                    .empty());
        Unit* found = nullptr;
        sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
            auto& u = static_cast<Unit&>(e);
            if (u.blueprint_id() == bp && !u.is_dying()) found = &u;
        });
        REQUIRE(found);
        return *found;
    }

    /// Run `code`, answering its error (empty if none).
    std::string run(const std::string& code) {
        auto r = state.do_string(code);
        lua_settop(state.raw(), 0);
        return r.ok() ? std::string() : r.error().message;
    }

    /// What the scripts were told since it was last asked, in order, joined by ", ".
    std::string told() {
        REQUIRE(state.do_string("told_text = table.concat(told, ', ') told = {}").ok());
        lua_getglobal(state.raw(), "told_text");
        std::string out = lua_tostring(state.raw(), -1);
        lua_pop(state.raw(), 1);
        return out;
    }

    /// Tick until the tank is no longer falling; how many ticks that took.
    int land(const Unit& tank) {
        int ticks = 0;
        for (; ticks < 200 && tank.is_crashing(); ++ticks) sim.tick();
        return ticks;
    }
};

osc::sim::UnitCommand move_to(f32 x, f32 z) {
    osc::sim::UnitCommand move;
    move.type = osc::sim::CommandType::Move;
    move.target_pos = {x, 10.0f, z};
    return move;
}

/// A tank aboard an aircraft that flies east with it.
struct Carried : World {
    Unit& lifter;
    Unit& tank;

    explicit Carried(bool water = false)
        : World(water), lifter(make("lifter", 100.0f, 128.0f)), tank(make("tank", 100.0f, 130.0f)) {
        lifter.set_transport_capacity(4);
        tank.attach_to_transport(&lifter, sim.entity_registry(), state.raw());
        REQUIRE(tank.transport_id() == lifter.entity_id());
        lifter.push_command(move_to(230.0f, 128.0f), true);
        for (int i = 0; i < 25; ++i) sim.tick();
        REQUIRE(lifter.position().y > 16.0f);
        REQUIRE(tank.position().y == lifter.position().y);
        REQUIRE(lifter.velocity().x > 1.0f);
        REQUIRE(tank.layer() == "Air");
        told();
    }
};

/// A tank hung from a crane, `up` over the ground.
struct Hung : World {
    Unit& crane;
    Unit& tank;

    explicit Hung(f32 up, bool water = false, f32 x = 128.0f)
        : World(water), crane(make("crane", x, 128.0f)), tank(make("tank", x + 2.0f, 128.0f)) {
        const Vector3 at = crane.position();
        crane.set_position({at.x, 10.0f + up, at.z});
        crane.advance_coords();
        crane.set_layer("Air");
        crane.set_immobile(true);
        REQUIRE(run("tank:AttachTo(crane, -1)").empty());
        for (int i = 0; i < 3; ++i) sim.tick();
        REQUIRE(tank.position().y > 9.0f + up);
        told();
    }
};

} // namespace

TEST_CASE("A tank let go of in flight falls at the speed it was carried", "[release]") {
    Carried w;
    const Vector3 from = w.tank.position();
    const f32 carried = w.tank.position().x - w.tank.last_position().x;
    REQUIRE(carried > 0.1f);
    w.sim.transport_detach_unit(w.lifter, w.tank, w.sim.terrain());

    // Where it hung, on the Air layer, before its transport's script hears of it
    CHECK_FALSE(w.tank.transport_id());
    CHECK_FALSE(w.tank.has_unit_state("Attached"));
    CHECK(w.tank.motion_state() == Unit::MotionState::Ballistic);
    CHECK(w.told() == "state Ballistic Attached, detached");
    CHECK(w.tank.pending_position().y == from.y);

    // Down by gravity, 4.9 a second squared, and on as its transport flew
    f32 fell = 0.0f;
    f32 was = w.tank.position().y;
    for (int i = 0; i < 5; ++i) {
        w.sim.tick();
        const f32 step = was - w.tank.position().y;
        if (i > 0) {
            CHECK(step - fell == Approx(0.049f).margin(1e-4));
        }
        fell = step;
        was = w.tank.position().y;
        CHECK(w.tank.position().x - w.tank.last_position().x == Approx(carried).margin(1e-4));
    }
    CHECK(w.tank.is_crashing());

    // Down, it is a tank on the ground again
    CHECK(w.land(w.tank) > 5);
    CHECK_FALSE(w.tank.is_dying());
    CHECK(w.tank.motion_state() == Unit::MotionState::None);
    CHECK(w.tank.layer() == "Land");
    CHECK(w.tank.position().y == Approx(10.0f).margin(1e-3));
    CHECK(w.told() == "layer Land Air, state None Ballistic");
    CHECK(w.tank.velocity().x == 0.0f);
    const Vector3 at = w.tank.position();
    for (int i = 0; i < 5; ++i) w.sim.tick();
    CHECK(w.tank.position().x == at.x);
    CHECK(w.tank.health() == w.tank.max_health());
}

TEST_CASE("A falling tank's orders run, and it follows them from where it lands", "[release]") {
    Carried w;
    w.sim.transport_detach_unit(w.lifter, w.tank, w.sim.terrain());
    w.tank.push_command(move_to(150.0f, 160.0f), true);
    w.sim.tick();
    REQUIRE(w.tank.is_crashing());
    REQUIRE(w.tank.command_queue().size() == 1);
    CHECK(w.tank.command_queue().front().begun);
    w.land(w.tank);
    REQUIRE_FALSE(w.tank.is_dying());
    const f32 landed = w.tank.position().z;
    CHECK(landed == Approx(128.0f).margin(0.5));
    for (int i = 0; i < 30; ++i) w.sim.tick();
    CHECK(w.tank.position().z > landed + 2.0f);
    CHECK(w.tank.position().y == Approx(10.0f).margin(1e-3));
}

TEST_CASE("Units that hang from others fall when they are let go of, or skip that", "[release]") {
    {
        Hung w(6.0f);
        REQUIRE(w.run("answer = tank:DetachFrom()").empty());
        CHECK(w.told() == "state Ballistic Attached");
        CHECK(w.land(w.tank) > 5);
        CHECK(w.tank.position().y == Approx(10.0f).margin(1e-3));
        CHECK_FALSE(w.tank.is_dying());
    }
    {
        Hung w(6.0f);
        REQUIRE(w.run("crane:DetachAll(-1)").empty());
        CHECK(w.tank.is_crashing());
    }
    // DetachFrom(true) and DetachAll(bone, true): on the ground by the next tick
    for (const char* skip : {"tank:DetachFrom(true)", "crane:DetachAll(-1, true)"}) {
        CAPTURE(skip);
        Hung w(6.0f);
        w.crane.set_layer("Land");
        w.sim.tick();
        REQUIRE(w.tank.layer() == "Land");
        w.told();
        REQUIRE(w.run(skip).empty());
        CHECK_FALSE(w.tank.is_crashing());
        w.sim.tick();
        CHECK(w.told().empty());
        CHECK(w.tank.position().y == Approx(10.0f).margin(1e-3));
        CHECK(w.tank.layer() == "Land");
    }
    // What held it is destroyed
    {
        Hung w(6.0f);
        REQUIRE(w.run("crane:Destroy()").empty());
        w.sim.tick();
        w.sim.tick();
        CHECK(w.tank.is_crashing());
        CHECK_FALSE(w.tank.has_unit_state("Attached"));
        CHECK_FALSE(w.tank.parent_entity_id());
        w.land(w.tank);
        CHECK_FALSE(w.tank.is_dying());
        CHECK(w.tank.position().y == Approx(10.0f).margin(1e-3));
    }
}

TEST_CASE("A tank dropped where it can't stand is killed by its landing", "[release]") {
    // Into the sea
    {
        Hung w(12.0f, true);
        REQUIRE(w.run("tank:DetachFrom()").empty());
        w.land(w.tank);
        CHECK(w.tank.is_dying());
        CHECK(w.tank.motion_state() == Unit::MotionState::Crashed);
        CHECK(w.tank.position().y == Approx(15.0f).margin(1e-3));
        CHECK(w.told() == "state Ballistic Attached, layer Water Air, impact Water, "
                          "state Crashed Ballistic");
    }
    // Off the playable area
    {
        Hung w(6.0f);
        w.sim.set_playable_rect(0.0f, 0.0f, 100.0f, 100.0f);
        REQUIRE(w.run("tank:DetachFrom()").empty());
        w.land(w.tank);
        CHECK(w.tank.is_dying());
        CHECK(w.tank.motion_state() == Unit::MotionState::Crashed);
    }
    // On its side: past 48 degrees or so
    for (const f32 degrees : {40.0f, 60.0f}) {
        CAPTURE(degrees);
        Hung w(6.0f);
        const f32 half = degrees * 3.14159265f / 360.0f;
        REQUIRE(w.run("tank:DetachFrom()").empty());
        w.tank.set_orientation({0.0f, 0.0f, std::sin(half), std::cos(half)});
        w.land(w.tank);
        CHECK(w.tank.is_dying() == (degrees > 48.0f));
    }
}

TEST_CASE("A tank killed aboard falls dead from its transport", "[release]") {
    Carried w;
    REQUIRE(w.run("tank:Kill()").empty());
    CHECK(w.tank.is_dying());
    CHECK_FALSE(w.tank.transport_id());
    CHECK(w.tank.is_crashing());
    CHECK(w.land(w.tank) > 5);
    CHECK(w.tank.motion_state() == Unit::MotionState::Crashed);
    CHECK(w.told() == "state Ballistic Attached, detached, layer Land Air, impact Terrain, "
                      "state Crashed Ballistic");
    CHECK_FALSE(w.tank.destroyed());
}

TEST_CASE("A dead tank with no OnImpact is left to its script where it falls", "[release]") {
    Carried w;
    REQUIRE(w.run("Told.OnImpact = nil tank:Kill()").empty());
    w.land(w.tank);
    CHECK(w.tank.motion_state() == Unit::MotionState::Crashed);
    CHECK_FALSE(w.tank.destroyed());
}

TEST_CASE("A game saved while a tank falls goes on as it would have", "[release][save]") {
    Carried w;
    w.sim.transport_detach_unit(w.lifter, w.tank, w.sim.terrain());
    for (int i = 0; i < 4; ++i) w.sim.tick();
    REQUIRE(w.tank.is_crashing());
    const auto bytes = osc::sim::save_sim_state(w.sim);
    World loaded;
    REQUIRE(osc::sim::load_sim_state(loaded.sim, bytes).empty());
    auto* twin = static_cast<Unit*>(loaded.sim.entity_registry().find(w.tank.entity_id()));
    REQUIRE(twin != nullptr);
    loaded.sim.entity_registry().for_each_unit(
        [](osc::sim::Entity& e) { e.set_lua_table_ref(-1); }); // the snapshot has no Lua heap
    for (int i = 0; i < 40; ++i) {
        w.sim.tick();
        loaded.sim.tick();
        CAPTURE(i);
        REQUIRE(twin->position().x == w.tank.position().x);
        REQUIRE(twin->position().y == w.tank.position().y);
        REQUIRE(twin->motion_state() == w.tank.motion_state());
    }
    CHECK_FALSE(w.tank.is_crashing());
}

TEST_CASE("MetaImpact throws up what is near it, by less further out", "[release][metaimpact]") {
    World w;
    Unit& near = w.make("tank", 130.0f, 128.0f);
    REQUIRE(w.run("near = tank").empty());
    Unit& far = w.make("tank", 128.0f, 134.0f);
    Unit& out = w.make("tank", 128.0f, 145.0f);
    for (int i = 0; i < 3; ++i) w.sim.tick();
    w.told();
    const Vector3 was = near.position();
    REQUIRE(w.run("MetaImpact(nil, {128, 10, 128}, 8, 10, 'LAND')").empty());

    // 2 off, of 8: along (2, 6, 0), by 10 less a sixteenth; a tick of it moved at once
    CHECK(near.motion_state() == Unit::MotionState::Ballistic);
    CHECK(near.layer() == "Air");
    CHECK_FALSE(near.is_air_unit());
    const f32 by = 0.9375f / std::sqrt(40.0f);
    CHECK(near.position().x - was.x == Approx(2.0f * by).margin(1e-4));
    CHECK(near.position().y - was.y == Approx(6.0f * by).margin(1e-4));
    CHECK(near.position().z == was.z);
    const Vector3 torque = near.tumble_torque();
    CHECK(torque.x * torque.x + torque.y * torque.y + torque.z * torque.z > 0.0f);
    // 6 off, up by less than it is thrown out
    CHECK(far.is_crashing());
    CHECK(far.velocity().z > far.velocity().y);
    CHECK(far.velocity().y > 0.0f);
    CHECK_FALSE(out.is_crashing());

    // Up, then down under gravity; no damage from being thrown
    f32 top = near.position().y;
    int ticks = 0;
    for (; ticks < 200 && near.is_crashing(); ++ticks) {
        CHECK(near.health() == near.max_health());
        w.sim.tick();
        top = std::max(top, near.position().y);
    }
    CHECK(ticks > 10);
    CHECK(top > was.y + 5.0f);
    CHECK(near.layer() == "Land");
    CHECK(near.motion_state() ==
          (near.is_dying() ? Unit::MotionState::Crashed : Unit::MotionState::None));
}

TEST_CASE("MetaImpact leaves alone what Moho's does", "[release][metaimpact]") {
    const auto thrown = [](const std::string& setup, const std::string& call) {
        World w;
        Unit& tank = w.make("tank", 130.0f, 128.0f);
        for (int i = 0; i < 3; ++i) w.sim.tick();
        REQUIRE(w.run(setup).empty());
        REQUIRE(w.run(call).empty());
        return tank.is_crashing();
    };
    const std::string by_none = "MetaImpact(nil, {128, 10, 128}, 8, 10, ";
    CHECK(thrown("", by_none + "'ALLUNITS')"));
    CHECK_FALSE(thrown("", by_none + "'NAVAL')"));
    CHECK_FALSE(thrown("tank:Kill()", by_none + "'LAND')"));
    // Its instigator's own side, unless friendly
    const std::string by_own = "MetaImpact(tank, {128, 10, 128}, 8, 10, 'LAND'";
    CHECK_FALSE(thrown("", by_own + ")"));
    CHECK_FALSE(thrown("", by_own + ", false)"));
    CHECK(thrown("", by_own + ", true)"));
    // Under a shield it meets from outside, if that would take any of it
    const std::string shield = R"(
        post = CreateUnit('tank', 1, 134, 10, 128)
        shield = setmetatable({}, {__index = function(_, name)
            return moho.shield_methods[name] or moho.entity_methods[name]
        end})
        _c_CreateShield(shield, {Owner = post, Size = 10, ShieldMaxHealth = 100})
        shield:SetCollisionShape('Sphere', 0, 0, 0, 6)
        shield:SetHealth(shield, )";
    const std::string from_afar = "MetaImpact(nil, {122, 10, 128}, 10, 10, 'LAND')";
    CHECK(thrown("", from_afar));
    CHECK_FALSE(thrown(shield + "30)", from_afar));
    CHECK(thrown(shield + "0)", from_afar));
}

TEST_CASE("MetaImpact throws a unit whose shape reaches into its radius, not one that touches it",
          "[release][metaimpact]") {
    const bool past = GENERATE(false, true);
    CAPTURE(past);
    World w;
    Unit& tank = w.make("tank", 130.0f, 128.0f);
    for (int i = 0; i < 3; ++i) {
        w.sim.tick();
    }
    const f32 r = past ? std::nextafter(1.5f, 2.0f) : 1.5f;
    char call[96];
    std::snprintf(call, sizeof call, "MetaImpact(nil, {130, 12.5, 128}, %.17g, 10, 'LAND')",
                  static_cast<double>(r));
    REQUIRE(w.run(call).empty());
    CHECK(tank.is_crashing() == past);
}

TEST_CASE("MetaImpact inside a box shield spares what is under it", "[release][metaimpact]") {
    const bool shielded = GENERATE(false, true);
    CAPTURE(shielded);
    World w;
    Unit& tank = w.make("tank", 130.0f, 128.0f);
    for (int i = 0; i < 3; ++i) {
        w.sim.tick();
    }
    if (shielded) {
        REQUIRE(w.run(R"(
            post = CreateUnit('tank', 1, 134, 10, 128)
            shield = setmetatable({}, {__index = function(_, name)
                return moho.shield_methods[name] or moho.entity_methods[name]
            end})
            _c_CreateShield(shield, {Owner = post, Size = 10, ShieldMaxHealth = 100})
            shield:SetCollisionShape('Box', 0, 0, 0, 5, 5, 5)
            shield:SetHealth(shield, 30)
        )")
                    .empty());
    }
    REQUIRE(w.run("MetaImpact(nil, {131, 10, 128}, 8, 10, 'LAND')").empty());
    CHECK(tank.is_crashing() != shielded);
}

TEST_CASE("An aircraft MetaImpact reaches is pushed in its flight", "[release][metaimpact]") {
    World w;
    Unit& lifter = w.make("lifter", 128.0f, 128.0f);
    for (int i = 0; i < 5; ++i) w.sim.tick();
    const Vector3 at = lifter.position();
    REQUIRE(
        w.run("MetaImpact(nil, {127, " + std::to_string(at.y) + ", 128}, 8, 10, 'AIR')").empty());
    CHECK_FALSE(lifter.is_crashing());
    CHECK(lifter.position().x == at.x);
    w.sim.tick();
    w.sim.tick();
    CHECK(lifter.position().x > at.x);
    CHECK(lifter.position().y > at.y);
}

TEST_CASE("MetaImpact raises Moho's errors", "[release][metaimpact]") {
    World w;
    const auto error = [&](const char* call, const char* says) {
        CAPTURE(call);
        CHECK(w.run(call).find(says) != std::string::npos);
    };
    error("MetaImpact(nil, {1, 1, 1}, 2, 3)", "expected between 5 and 6 args, but got 4");
    error("MetaImpact(nil, {1, 1, 1}, 0, 3, 'LAND')", "Radius given is invalid. It must be > 0");
    error("MetaImpact(nil, {1, 1, 1}, 2, -3, 'LAND')", "Amount given is invalid. It must be > 0");
    error("MetaImpact(nil, {1, 1, 1}, 'x', 3, 'LAND')", "attempt to use as number a string value");
    error("MetaImpact(nil, {1, 1, 1}, 2, 3, nil)", "attempt to use as string a nil value");
}

namespace {

/// The generator as the next cargo's draws find it.
struct Draws {
    osc::sim::SimState* sim = nullptr;
    osc::sim::SimRandom before{};
    bool taken = false;
};

/// A lifter carrying `attached`, a digit a passenger ('1' the lowest id), in that order. Its
/// passengers are the script globals p1, p2, ...; `killed` lists their deaths, `hurt` their damage.
struct Loaded : World {
    Unit& lifter;
    std::vector<Unit*> passengers;
    Draws draws;

    Loaded(bool water, const std::string& attached, const char* bp = "tank")
        : World(water), lifter(make("lifter", 100.0f, 128.0f)) {
        lua_State* L = state.raw();
        REQUIRE(state
                    .do_string("return {BlueprintId = 'acu', Categories = {'LAND', 'MOBILE',"
                               " 'COMMAND'}, Defense = {MaxHealth = 100}, SizeX = 1, SizeY = 1,"
                               " SizeZ = 1, Footprint = {SizeX = 1, SizeZ = 1, OccupancyCaps = 1},"
                               " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 3}}")
                    .ok());
        store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
        store.expose_to_lua(L);
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_rawget(L, LUA_REGISTRYINDEX);
        lua_pushstring(L, "acu");
        lua_getglobal(L, "Told");
        lua_rawset(L, -3);
        lua_settop(L, 0);
        draws.sim = &sim;
        lua_pushlightuserdata(L, &draws);
        lua_pushcclosure(L, &pick_draws, 1);
        lua_setglobal(L, "PickDraws");
        REQUIRE(run(R"(
            killed, hurt, spared = '', '', {}
            function Told:CheckCanBeKilled() return not spared[self.tag] end
            function Told:CheckCanTakeDamage() return true end
            function Told:OnKilled(by, kind, ratio)
                killed = killed .. (self.tag or 'lifter') .. ' ' .. (by and by.tag or 'nobody') ..
                         ' ' .. kind .. ' ' .. ratio .. '; '
            end
            function Told:OnDamage(by, amount, _, kind)
                hurt = hurt .. self.tag .. ' ' .. by.tag .. ' ' .. amount .. ' ' .. kind .. '; '
            end
            lifter.tag = 'lifter'
        )")
                    .empty());
        for (size_t i = 0; i < attached.size(); ++i) {
            passengers.push_back(&make(bp, 100.0f, 130.0f + 2.0f * static_cast<f32>(i)));
            const std::string tag = "p" + std::to_string(i + 1);
            REQUIRE(run(fmt::format("{0} = {1} {0}.tag = '{0}'", tag, bp)).empty());
            REQUIRE((i == 0 || passengers[i - 1]->entity_id() < passengers[i]->entity_id()));
        }
        lifter.set_transport_capacity(4);
        for (const char digit : attached) {
            passengers[static_cast<size_t>(digit - '1')]->attach_to_transport(
                &lifter, sim.entity_registry(), L);
        }
        for (int i = 0; i < 25; ++i) {
            sim.tick();
        }
        REQUIRE(lifter.position().y > 16.0f);
        REQUIRE(lifter.cargo_ids().size() == attached.size());
    }

    /// Run by a script just before the cargo's end: the next draw is made one that spares its
    /// passenger, and the two after it ones that don't.
    static int pick_draws(lua_State* L) {
        auto& draws = *static_cast<Draws*>(lua_touserdata(L, lua_upvalueindex(1)));
        for (;;) {
            osc::sim::SimRandom next = draws.sim->random();
            const bool first = next.range(0.0f, 1.0f) >= 0.99f;
            const bool second = next.range(0.0f, 1.0f) >= 0.99f;
            const bool third = next.range(0.0f, 1.0f) >= 0.99f;
            if (first && !second && !third) {
                break;
            }
            draws.sim->random().range(0.0f, 1.0f);
        }
        draws.before = draws.sim->random();
        draws.taken = true;
        return 0;
    }

    /// Whether the sim has drawn `count` numbers since PickDraws.
    bool drew(int count) {
        REQUIRE(draws.taken);
        osc::sim::SimRandom expected = draws.before;
        for (int i = 0; i < count; ++i) {
            expected.range(0.0f, 1.0f);
        }
        osc::sim::SimRandom now = sim.random();
        return now.range(0.0f, 1.0f) == expected.range(0.0f, 1.0f);
    }

    std::string text(const char* global) {
        lua_getglobal(state.raw(), global);
        std::string out = lua_tostring(state.raw(), -1);
        lua_pop(state.raw(), 1);
        return out;
    }
};

} // namespace

TEST_CASE("A transport destroyed without a kill takes with it the passengers that don't fit where "
          "it hangs, a draw each, and sets down the others",
          "[release][transport]") {
    const bool water = GENERATE(true, false);
    CAPTURE(water);
    Loaded w(water, "312");
    const auto id = w.lifter.entity_id();
    REQUIRE(w.run("function Told:OnDestroy() if self == lifter then PickDraws() end end"
                  " moho.entity_methods.Destroy(lifter)")
                .empty());
    w.sim.tick();
    CHECK(w.sim.entity_registry().find(id) == nullptr);
    CHECK(w.text("killed") == (water ? "p2 lifter Damage 10; p3 lifter Damage 10; " : ""));
    CHECK(w.drew(water ? 3 : 0));
    CHECK_FALSE(w.passengers[0]->is_dying());

    for (int i = 0; i < 3; ++i) {
        w.sim.tick();
    }
    for (Unit* p : w.passengers) {
        w.land(*p);
        CHECK_FALSE(p->is_crashing());
        CHECK_FALSE(p->transport_id());
        CHECK(p->position().y == Approx(water ? 15.0f : 10.0f).margin(1e-3));
        CHECK(p->is_dying() == water);
    }
    CHECK(w.text("killed") ==
          (water ? "p2 lifter Damage 10; p3 lifter Damage 10; p1 nobody  0; " : ""));
}

TEST_CASE("A killed transport's passengers are drawn for in the order of their ids, each killed or "
          "set down before the next draw",
          "[release][transport]") {
    const bool by_kill = GENERATE(true, false);
    CAPTURE(by_kill);
    Loaded w(false, "312");
    REQUIRE(w.run("function Told:OnTransportDetach(_, u) killed = killed .. u.tag .. ' off; ' end")
                .empty());
    REQUIRE(w.run(by_kill ? "function Told:SetDead() if self == lifter then PickDraws() end end"
                            " lifter:Kill()"
                          : "PickDraws() lifter:TransportDetachAllUnits(true)")
                .empty());
    const std::string cargo = "p1 off; p2 off; p2 lifter Damage 10; p3 off; "
                              "p3 lifter Damage 10; ";
    CHECK(w.text("killed") == cargo + (by_kill ? "lifter nobody  0; " : ""));
    CHECK(w.drew(3));
    CHECK_FALSE(w.passengers[0]->is_dying());
}

TEST_CASE("A transport killed over water takes its passengers once", "[release][transport]") {
    Loaded w(true, "312");
    REQUIRE(w.run("function Told:SetDead() if self == lifter then PickDraws() end end"
                  " lifter:Kill()")
                .empty());
    const std::string kills = "p2 lifter Damage 10; p3 lifter Damage 10; lifter nobody  0; ";
    CHECK(w.text("killed") == kills);
    CHECK(w.drew(3));
    REQUIRE(w.run("moho.entity_methods.Destroy(lifter)").empty());
    w.sim.tick();
    CHECK(w.text("killed") == kills);
}

TEST_CASE("A transport given to another army over water kills nobody", "[release][transport]") {
    Loaded w(true, "312");
    w.sim.add_army("ARMY_2", "ARMY_2");
    REQUIRE(w.run("given = ChangeUnitArmy(lifter, 2)").empty());
    w.sim.tick();
    CHECK(w.text("killed").empty());
    int aboard = 0;
    w.sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
        const auto& u = static_cast<const Unit&>(e);
        if (u.blueprint_id() == "tank" && !u.destroyed()) {
            CHECK(u.army() == 1);
            CHECK(u.transport_id());
            ++aboard;
        }
    });
    CHECK(aboard == 3);
}

TEST_CASE("A passenger that can't be killed outlives its destroyed transport till it lands, and a "
          "commander is hurt",
          "[release][transport]") {
    const bool commander = GENERATE(true, false);
    CAPTURE(commander);
    Loaded w(true, "1", commander ? "acu" : "tank");
    REQUIRE(w.run("spared.p1 = true moho.entity_methods.Destroy(lifter)").empty());
    w.sim.tick();
    CHECK(w.text("killed").empty());
    CHECK(w.text("hurt") == (commander ? "p1 lifter 10000 Damage; " : ""));
    CHECK_FALSE(w.passengers[0]->is_dying());
    for (int i = 0; i < 3; ++i) {
        w.sim.tick();
    }
    CHECK(w.passengers[0]->is_crashing());
}
