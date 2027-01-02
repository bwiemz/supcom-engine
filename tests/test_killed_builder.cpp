// A builder killed or destroyed at its work, as Moho's Unit::Kill (ClearCommandQueue) and ~Unit
// delete its tasks, and one whose script takes its order away as it hears of it.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "blueprints/footprint.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/manipulator.hpp"
#include "sim/occupancy.hpp"
#include "sim/prop.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <memory>
#include <string>
#include <vector>

using osc::f32;
using osc::sim::CommandType;
using osc::sim::EntityId;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::test::tick_until;

namespace {

struct World {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    World() {
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 3;
        osc::blueprints::NamedFootprint land;
        land.name = "Vehicle1x1";
        land.size_x = 1;
        land.size_z = 1;
        land.caps = osc::blueprints::occupancy::kLand;
        land.max_water_depth = 0.05f;
        land.max_slope = 0.75f;
        store.add_footprint_class(land);
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        std::vector<osc::u16> heights(static_cast<size_t>(129) * 129, 1280);
        osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.build_spatial_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");
        sim.set_game_setup(game);
        sim.set_moho_pathing(true);
        osc::sim::ArmyBrain& army = *sim.get_army(0);
        army.set_extra_storage(1000.0, 1000.0);
        army.set_stored_resources(1000.0, 1000.0);
        lua_State* L = state.raw();
        for (const char* bp : {
                 "{BlueprintId = 'builder', Categories = {'LAND', 'MOBILE', 'ENGINEER', 'RECLAIM',"
                 " 'REPAIR'}, Defense = {MaxHealth = 100}, SizeX = 0.6, SizeY = 0.5, SizeZ = 0.6,"
                 " Footprint = {SizeX = 1, SizeZ = 1},"
                 " Economy = {BuildRate = 10, MaxBuildDistance = 5, BuildableCategory = {'pgen'}},"
                 " Enhancements = {Gun = {BuildTime = 5, BuildCostMass = 1, BuildCostEnergy = 1,"
                 "  Slot = 'LCH'}},"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 2, MaxAcceleration = 2,"
                 "  MaxBrake = 2, TurnRate = 180, TurnRadius = 0}}",
                 "{BlueprintId = 'pgen', Categories = {'STRUCTURE'}, Defense = {MaxHealth = 100},"
                 " SizeX = 1.6, SizeY = 1, SizeZ = 1.6, Footprint = {SizeX = 2, SizeZ = 2},"
                 " Economy = {BuildTime = 50, BuildCostEnergy = 1, BuildCostMass = 1},"
                 " Physics = {MotionType = 'RULEUMT_None'}}",
                 "{BlueprintId = 'mex1', Categories = {'STRUCTURE'}, Defense = {MaxHealth = 100},"
                 " Footprint = {SizeX = 2, SizeZ = 2}, General = {UpgradesTo = 'mex2'},"
                 " Economy = {BuildRate = 10, BuildableCategory = {'mex2'}},"
                 " Physics = {MotionType = 'RULEUMT_None',"
                 "  BuildOnLayerCaps = {LAYER_Land = true}}}",
                 "{BlueprintId = 'mex2', Categories = {'STRUCTURE'}, Defense = {MaxHealth = 100},"
                 " Footprint = {SizeX = 2, SizeZ = 2}, General = {UpgradesFrom = 'mex1'},"
                 " Economy = {BuildTime = 50, BuildCostMass = 1, BuildCostEnergy = 1},"
                 " Physics = {MotionType = 'RULEUMT_None',"
                 "  BuildOnLayerCaps = {LAYER_Land = true}}}",
                 "{BlueprintId = 'fac', CategoriesHash = {STRUCTURE = true, FACTORY = true},"
                 " Economy = {BuildRate = 10, BuildableCategory = {'MOBILE TECH1'}},"
                 " Defense = {MaxHealth = 100}}",
                 "{BlueprintId = 't1', CategoriesHash = {MOBILE = true, TECH1 = true},"
                 " Economy = {BuildTime = 50, BuildCostMass = 1, BuildCostEnergy = 1},"
                 " Defense = {MaxHealth = 10}}",
             }) {
            REQUIRE(state.do_string(std::string("return ") + bp).ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        }
        store.expose_to_lua(L);
        run(R"(
            Plain = setmetatable({}, {__index = moho.unit_methods})
            Plain.__index = Plain
            function Plain:CheckBuildRestriction(bp) return self:CanBuild(bp.BlueprintId) end
            function Plain:GetReclaimCosts(target) return 100, 0, 30 end
            function Plain:GetCaptureCosts(target) return 100, 10, 0 end
            heard = ''
            for _, name in ipairs({'OnStopBuild', 'OnFailedToBuild', 'OnFailedToBeBuilt',
                                   'OnStopReclaim', 'OnFailedCapture', 'OnFailedBeingCaptured',
                                   'OnStartSacrifice', 'OnKilled', 'OnDestroy'}) do
                local what = name
                Plain[what] = function(self)
                    heard = heard .. (self.tag or 'frame') .. ' ' .. what .. '; '
                end
            end
        )");
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        for (const char* id : {"builder", "pgen", "mex1", "mex2", "fac", "t1"}) {
            lua_pushstring(L, id);
            lua_getglobal(L, "Plain");
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0);
    }

    void run(const std::string& code) {
        const auto r = state.do_string(code);
        INFO((r.ok() ? std::string() : r.error().message));
        REQUIRE(r.ok());
    }

    Unit& make(const std::string& tag, const std::string& bp, int army, f32 x, f32 z) {
        run(tag + " = CreateUnit('" + bp + "', " + std::to_string(army) + ", " + std::to_string(x) +
            ", 10, " + std::to_string(z) + ") " + tag + ".tag = '" + tag + "'");
        lua_State* L = state.raw();
        lua_getglobal(L, tag.c_str());
        lua_pushstring(L, "_c_object");
        lua_rawget(L, -2);
        auto* u = static_cast<Unit*>(lua_touserdata(L, -1));
        lua_settop(L, 0);
        REQUIRE(u);
        return *u;
    }

    EntityId tree(f32 x, f32 z) {
        auto p = std::make_unique<osc::sim::Prop>();
        p->set_position({x, 10.0f, z});
        p->reclaimable_category = true;
        p->reclaim_mass_max = 30.0f;
        p->set_collision_shape(
            {osc::sim::CollisionShapeType::BOX, 0.0f, 0.5f, 0.0f, 0.5f, 0.5f, 0.5f});
        osc::sim::Prop* raw = p.get();
        sim.entity_registry().register_entity(std::move(p));
        lua_State* L = state.raw();
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, raw);
        lua_rawset(L, -3);
        raw->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        return raw->entity_id();
    }

    void order(Unit& u, CommandType type, const Unit& target) {
        order(u, type, target.entity_id(), target.position());
    }

    void order(Unit& u, CommandType type, EntityId target, const osc::sim::Vector3& at) {
        UnitCommand c;
        c.type = type;
        c.target_id = target;
        c.target_pos = at;
        sim.number_command(c);
        u.push_command(c, false);
    }

    void order(Unit& u, CommandType type, const char* bp, f32 x, f32 z) {
        UnitCommand c;
        c.type = type;
        c.blueprint_id = bp;
        c.target_pos = {x, 10.0f, z};
        sim.number_command(c);
        u.push_command(c, false);
    }

    template <typename Done> void until(const char* what, Done&& done) {
        tick_until([&] { sim.tick(); }, what, 120, done);
        run("heard = ''");
    }

    std::string heard() {
        lua_State* L = state.raw();
        lua_getglobal(L, "heard");
        std::string s = lua_tostring(L, -1);
        lua_pop(L, 1);
        return s;
    }

    const Unit* unit(EntityId id) const {
        return static_cast<const Unit*>(sim.entity_registry().find(id));
    }
};

bool holds_ground(const Unit& u) {
    const osc::sim::OccupancyRect& r = u.reserved_ground();
    return r.x1 > r.x0 && r.z1 > r.z0;
}

} // namespace

TEST_CASE("An engineer killed at a build hears OnFailedToBuild before its OnKilled, and no "
          "OnStopBuild; its building stays unfinished",
          "[kill][build]") {
    World w;
    Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
    auto aim = std::make_unique<osc::sim::AimManipulator>();
    aim->set_builder_arm(true);
    const osc::sim::AimManipulator* arm = aim.get();
    a.add_manipulator(std::move(aim));
    w.order(a, CommandType::BuildMobile, "pgen", 24.0f, 20.0f);
    w.until("the build begins", [&] { return a.is_building(); });
    for (int t = 0; t < 5; ++t) {
        w.sim.tick();
    }
    REQUIRE(a.work_progress() > 0.0f);
    REQUIRE(arm->has_target());
    const EntityId frame = a.build_target_id();

    w.run("a:Kill()");
    CHECK(w.heard() == "a OnFailedToBuild; a OnKilled; ");
    CHECK_FALSE(a.is_building());
    CHECK(a.work_progress() == 0.0f);
    CHECK_FALSE(arm->has_target());
    w.sim.tick();
    CHECK(w.heard() == "a OnFailedToBuild; a OnKilled; ");
    REQUIRE(w.unit(frame));
    CHECK(w.unit(frame)->is_being_built());
}

TEST_CASE("An engineer killed before its build's unit is made hears OnFailedToBuild all the same",
          "[kill][build]") {
    World w;
    Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);

    SECTION("walking to the site: it gives up the place it reserved there") {
        w.order(a, CommandType::BuildMobile, "pgen", 60.0f, 20.0f);
        w.until("it sets out", [&] { return a.is_moving(); });
        REQUIRE(holds_ground(a));
        w.run("a:Kill()");
        CHECK(w.heard() == "a OnFailedToBuild; a OnKilled; ");
        CHECK_FALSE(holds_ground(a));
    }
    SECTION("reclaiming a tree off the site: the reclaim stops first") {
        w.tree(24.0f, 20.0f);
        w.order(a, CommandType::BuildMobile, "pgen", 24.0f, 20.0f);
        w.until("it reclaims the tree", [&] { return a.is_reclaiming(); });
        w.run("a:Kill()");
        CHECK(w.heard() == "a OnStopReclaim; a OnFailedToBuild; a OnKilled; ");
        CHECK_FALSE(a.is_reclaiming());
    }
    SECTION("but not with its order still in the queue behind another") {
        w.order(a, CommandType::Move, EntityId(), {60.0f, 10.0f, 60.0f});
        w.order(a, CommandType::BuildMobile, "pgen", 24.0f, 20.0f);
        w.until("it sets out", [&] { return a.is_moving(); });
        w.run("a:Kill()");
        CHECK(w.heard() == "a OnKilled; ");
    }
}

TEST_CASE("An engineer hears of its build's end neither Building nor Moving any more, its work "
          "progress still what it was",
          "[kill][build]") {
    World w;
    Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
    w.run(R"(
        for _, name in ipairs({'OnStopBuild', 'OnFailedToBuild'}) do
            local what = name
            Plain[what] = function(self)
                heard = heard .. what
                for _, state in ipairs({'Building', 'Moving'}) do
                    if self:IsUnitState(state) then heard = heard .. ' ' .. state end
                end
                heard = heard .. '; '
                seen = self:GetWorkProgress()
            end
        end
    )");
    const auto builds = [&] {
        w.order(a, CommandType::BuildMobile, "pgen", 24.0f, 20.0f);
        w.until("the build is under way", [&] { return a.work_progress() > 0.1f; });
    };

    SECTION("killed on its way") {
        w.order(a, CommandType::BuildMobile, "pgen", 60.0f, 20.0f);
        w.until("it sets out", [&] { return a.is_moving(); });
        w.run("a:Kill()");
        CHECK(w.heard() == "OnFailedToBuild; a OnKilled; ");
    }
    SECTION("killed") {
        builds();
        w.run("before = a:GetWorkProgress() a:Kill() assert(seen == before)");
        CHECK(w.heard() == "OnFailedToBuild; a OnKilled; ");
    }
    SECTION("stopped") {
        builds();
        w.run("before = a:GetWorkProgress() IssueClearCommands({a}) assert(seen == before)");
        CHECK(w.heard() == "OnStopBuild; OnFailedToBuild; ");
    }
    SECTION("done") {
        builds();
        tick_until([&] { w.sim.tick(); }, "the building is done", 120,
                   [&] { return !a.is_building(); });
        w.run("assert(seen == 1)");
        CHECK(w.heard() == "OnStopBuild; ");
    }
    CHECK(a.work_progress() == 0.0f);
}

TEST_CASE("An engineer whose script kills it as its build ends doesn't hear OnFailedToBuild",
          "[kill][build]") {
    World w;
    Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
    w.run("function Plain:OnStopBuild() heard = heard .. 'stop; ' self:Kill() end");
    w.order(a, CommandType::BuildMobile, "pgen", 24.0f, 20.0f);
    tick_until([&] { w.sim.tick(); }, "the building is done", 120, [&] { return a.is_dying(); });
    CHECK(w.heard() == "stop; a OnKilled; ");
}

TEST_CASE("A building killed as it upgrades takes the unfinished upgrade with it, and neither "
          "hears of the build",
          "[kill][upgrade]") {
    World w;
    Unit& a = w.make("a", "mex1", 1, 40.0f, 40.0f);
    w.order(a, CommandType::Upgrade, "mex2", 40.0f, 40.0f);
    w.until("the upgrade begins", [&] { return a.is_building(); });
    const EntityId frame = a.build_target_id();

    w.run("a:Kill()");
    CHECK(w.heard() == "a OnKilled; ");
    CHECK_FALSE(a.is_building());
    REQUIRE(w.unit(frame));
    CHECK(w.unit(frame)->destroyed());
    w.sim.tick();
    CHECK(w.heard() == "a OnKilled; frame OnDestroy; ");
    CHECK_FALSE(w.unit(frame));
    CHECK(w.sim.occupancy().ground_at(39, 39));
}

TEST_CASE("An unfinished upgrade already queued for deletion dies as its building's OnKilled kills "
          "it, and is deleted once",
          "[kill][upgrade]") {
    World w;
    w.run(R"(
        function Plain:OnStartBuild(target) self.UnitBeingBuilt = target end
        local killed = Plain.OnKilled
        function Plain:OnKilled(...)
            killed(self)
            if self.UnitBeingBuilt then
                assert(moho.entity_methods.BeenDestroyed(self.UnitBeingBuilt))
                self.UnitBeingBuilt:Kill()
            end
        end
    )");
    Unit& a = w.make("a", "mex1", 1, 40.0f, 40.0f);
    w.order(a, CommandType::Upgrade, "mex2", 40.0f, 40.0f);
    w.until("the upgrade begins", [&] { return a.is_building(); });
    const EntityId frame = a.build_target_id();

    w.run("a:Kill()");
    CHECK(w.heard() == "a OnKilled; frame OnKilled; ");
    CHECK(w.sim.get_army(0)->get_stat("Units_Killed", 0) == 2);
    REQUIRE(w.unit(frame));
    CHECK(w.unit(frame)->is_dying());
    w.sim.tick();
    w.sim.tick();
    CHECK(w.heard() == "a OnKilled; frame OnKilled; frame OnDestroy; ");
    CHECK_FALSE(w.unit(frame));
    CHECK(w.unit(a.entity_id()));
}

TEST_CASE("Kill asks whether a unit is dead, not whether its destruction is queued", "[kill]") {
    const bool queued = GENERATE(false, true);
    CAPTURE(queued);
    World w;
    const EntityId id = w.make("a", "builder", 1, 20.5f, 20.5f).entity_id();
    if (queued) {
        w.run("moho.entity_methods.Destroy(a) assert(moho.entity_methods.BeenDestroyed(a))");
    }
    w.run("a:Kill()");
    CHECK(w.heard() == "a OnKilled; ");
    w.run("a:Kill()");
    CHECK(w.heard() == "a OnKilled; ");
    CHECK(w.sim.get_army(0)->get_stat("Units_Killed", 0) == 1);
    w.sim.tick();
    w.sim.tick();
    CHECK(w.heard() == (queued ? "a OnKilled; a OnDestroy; " : "a OnKilled; "));
    CHECK((w.unit(id) == nullptr) == queued);
}

TEST_CASE("Kill does nothing in a unit's OnDestroy, but still kills a unit further down the "
          "deletion queue",
          "[kill]") {
    World w;
    w.make("a", "builder", 1, 20.5f, 20.5f);
    w.make("b", "builder", 1, 30.5f, 20.5f);
    w.run(R"(
        local gone = Plain.OnDestroy
        function Plain:OnDestroy()
            gone(self)
            a:Kill()
            b:Kill()
        end
        moho.entity_methods.Destroy(a)
        moho.entity_methods.Destroy(b)
    )");
    w.sim.tick();
    w.sim.tick();
    CHECK(w.heard() == "a OnDestroy; b OnKilled; b OnDestroy; ");
}

TEST_CASE("A builder killed after its destruction was queued ends its work in the kill, once",
          "[kill][build]") {
    const bool captor = GENERATE(false, true);
    CAPTURE(captor);
    World w;
    Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
    const EntityId id = a.entity_id();
    if (captor) {
        Unit& target = w.make("target", "pgen", 2, 24.0f, 20.0f);
        w.order(a, CommandType::Capture, target);
        w.until("the capture begins", [&] { return target.is_being_captured(); });
    } else {
        w.order(a, CommandType::BuildMobile, "pgen", 24.0f, 20.0f);
        w.until("the build begins", [&] { return a.is_building(); });
    }
    w.order(a, CommandType::Move, EntityId(), {60.0f, 10.0f, 60.0f});

    w.run("moho.entity_methods.Destroy(a) a:Kill()");
    const std::string told = captor
                                 ? "target OnFailedBeingCaptured; a OnFailedCapture; a OnKilled; "
                                 : "a OnFailedToBuild; a OnKilled; ";
    CHECK(w.heard() == told);
    CHECK(a.command_queue().empty());
    w.sim.tick();
    CHECK(w.heard() == told + "a OnDestroy; ");
    CHECK_FALSE(w.unit(id));
    w.sim.tick();
}

TEST_CASE("A factory killed at a build lets its unfinished unit go, and neither hears of it",
          "[kill][build]") {
    World w;
    Unit& a = w.make("a", "fac", 1, 40.0f, 40.0f);
    w.order(a, CommandType::BuildFactory, "t1", 40.0f, 40.0f);
    w.until("the build begins", [&] { return a.is_building(); });
    const EntityId frame = a.build_target_id();

    w.run("a:Kill()");
    CHECK(w.heard() == "a OnKilled; ");
    CHECK_FALSE(a.is_building());
    CHECK(a.work_progress() == 0.0f);
    REQUIRE(w.unit(frame));
    CHECK_FALSE(w.unit(frame)->destroyed());
}

TEST_CASE("An engineer killed as it helps a build or repairs stops Repairing and hears nothing",
          "[kill][repair]") {
    const bool unfinished = GENERATE(true, false);
    CAPTURE(unfinished);
    World w;
    Unit& target = w.make("target", "pgen", 1, 24.0f, 20.0f);
    target.set_health(50.0f);
    if (unfinished) {
        target.set_fraction_complete(0.5f);
        target.set_is_being_built(true);
    }
    Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
    w.order(a, CommandType::Repair, target);
    w.until("the repair begins", [&] { return a.is_building() || a.is_repairing(); });
    REQUIRE(a.is_building() == unfinished);

    w.run("a:Kill()");
    CHECK(w.heard() == "a OnKilled; ");
    CHECK_FALSE(a.is_building());
    CHECK_FALSE(a.is_repairing());
    CHECK_FALSE(a.has_unit_state("Repairing"));
}

TEST_CASE("An engineer killed as it reclaims hears OnStopReclaim before its OnKilled",
          "[kill][reclaim]") {
    World w;
    const EntityId tree = w.tree(24.0f, 20.0f);
    Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
    w.order(a, CommandType::Reclaim, tree, {24.0f, 10.0f, 20.0f});
    w.until("the reclaim begins", [&] { return a.is_reclaiming(); });

    w.run("a:Kill()");
    CHECK(w.heard() == "a OnStopReclaim; a OnKilled; ");
    CHECK_FALSE(a.is_reclaiming());
}

TEST_CASE("A captor killed loses its target before its OnKilled", "[kill][capture]") {
    World w;
    Unit& target = w.make("target", "pgen", 2, 24.0f, 20.0f);
    Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
    w.order(a, CommandType::Capture, target);
    w.until("the capture begins", [&] { return target.is_being_captured(); });

    w.run("a:Kill()");
    CHECK(w.heard() == "target OnFailedBeingCaptured; a OnFailedCapture; a OnKilled; ");
    CHECK_FALSE(a.is_capturing());
    CHECK_FALSE(target.is_being_captured());
}

TEST_CASE("An engineer killed as it begins a sacrifice is gone with the tick",
          "[kill][sacrifice]") {
    World w;
    Unit& target = w.make("target", "pgen", 1, 24.0f, 20.0f);
    target.set_health(50.0f);
    Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
    const EntityId id = a.entity_id();
    w.order(a, CommandType::Sacrifice, target);
    tick_until([&] { w.sim.tick(); }, "the sacrifice begins", 120,
               [&] { return w.heard() == "a OnStartSacrifice; "; });

    w.run("heard = '' a:Kill()");
    CHECK(a.destroyed());
    w.sim.tick();
    CHECK(w.heard() == "a OnKilled; a OnDestroy; ");
    CHECK_FALSE(w.unit(id));
    CHECK(target.health() == 50.0f);
}

TEST_CASE(
    "A sacrifice to an enhancing unit banks on its script's WorkProgress, and leaves its work "
    "progress to the enhancement's next step",
    "[sacrifice][enhance]") {
    World w;
    w.run("local bp = __blueprints.builder bp.Enhancements.Gun.BuildTime = 1000"
          " bp.Economy.BuildCostMass = 10 bp.Economy.BuildCostEnergy = 100"
          " bp.Economy.SacrificeMassMult = 1 bp.Economy.SacrificeEnergyMult = 1");
    Unit& e = w.make("e", "builder", 1, 24.5f, 20.5f);
    const std::string way = GENERATE("its own Enhance order", "its script's Enhancing state");
    CAPTURE(way);
    if (way == "its own Enhance order") {
        w.order(e, CommandType::Enhance, "Gun", 0.0f, 0.0f);
        tick_until([&] { w.sim.tick(); }, "it enhances", 20,
                   [&] { return e.is_enhancing() && e.work_progress() > 0.0f; });
    } else {
        w.run("e:SetUnitState('Enhancing', true) e:SetUnitState('Upgrading', true)"
              " e.WorkProgress = 0.25 e:SetConsumptionPerSecondMass(1)"
              " e:SetConsumptionPerSecondEnergy(10) e:SetConsumptionActive(true)");
        REQUIRE_FALSE(e.is_enhancing());
    }
    w.run("e.WorkItemBuildCostMass = 100 e.WorkItemBuildCostEnergy = 1000");
    Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
    const EntityId id = a.entity_id();
    w.order(a, CommandType::Sacrifice, e);
    tick_until([&] { w.sim.tick(); }, "the sacrifice begins", 120,
               [&] { return w.heard().find("a OnStartSacrifice") != std::string::npos; });
    REQUIRE(e.enhances());
    e.add_command_cap("RULEUCC_Pause");
    w.run("e:SetPaused(true) banked = e.WorkProgress e:SetWorkProgress(0)");
    tick_until([&] { w.sim.tick(); }, "the sacrifice is made", 30,
               [&] {
                   const Unit* left = w.unit(id);
                   return !left || left->destroyed();
               });
    w.run("assert(banked > 0.01 and math.abs(e.WorkProgress - banked - 0.1) < 1e-5,"
          " e.WorkProgress .. ' banked on ' .. banked)");
    CHECK(e.work_progress() == 0.0f);
}

TEST_CASE("A builder destroyed without a kill ends its work after its OnDestroy", "[kill][build]") {
    World w;

    SECTION("an engineer at a build") {
        Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
        w.order(a, CommandType::BuildMobile, "pgen", 24.0f, 20.0f);
        w.until("the build begins", [&] { return a.is_building(); });
        const EntityId frame = a.build_target_id();
        w.run("moho.entity_methods.Destroy(a)");
        w.sim.tick();
        CHECK(w.heard() == "a OnDestroy; a OnFailedToBuild; ");
        REQUIRE(w.unit(frame));
        CHECK_FALSE(w.unit(frame)->destroyed());
    }
    SECTION("a captor") {
        Unit& target = w.make("target", "pgen", 2, 24.0f, 20.0f);
        Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
        w.order(a, CommandType::Capture, target);
        w.until("the capture begins", [&] { return target.is_being_captured(); });
        w.run("moho.entity_methods.Destroy(a)");
        w.sim.tick();
        CHECK(w.heard() == "a OnDestroy; target OnFailedBeingCaptured; a OnFailedCapture; ");
        CHECK_FALSE(target.is_being_captured());
    }
    SECTION("an upgrading building given to another army: the new one keeps its ground") {
        Unit& a = w.make("a", "mex1", 1, 40.0f, 40.0f);
        w.order(a, CommandType::Upgrade, "mex2", 40.0f, 40.0f);
        w.until("the upgrade begins", [&] { return a.is_building(); });
        const EntityId frame = a.build_target_id();
        w.run("b = ChangeUnitArmy(a, 2) b.tag = 'b'");
        for (int t = 0; t < 3; ++t) {
            w.sim.tick();
        }
        CHECK_FALSE(w.unit(frame));
        CHECK(w.heard() == "a OnDestroy; frame OnDestroy; ");
        CHECK(w.sim.occupancy().ground_at(39, 39));
    }
    SECTION("an upgrading building: its unfinished upgrade goes a tick after it") {
        Unit& a = w.make("a", "mex1", 1, 40.0f, 40.0f);
        const EntityId id = a.entity_id();
        w.order(a, CommandType::Upgrade, "mex2", 40.0f, 40.0f);
        w.until("the upgrade begins", [&] { return a.is_building(); });
        const EntityId frame = a.build_target_id();
        w.run("moho.entity_methods.Destroy(a)");
        w.sim.tick();
        CHECK(w.heard() == "a OnDestroy; ");
        CHECK_FALSE(w.unit(id));
        REQUIRE(w.unit(frame));
        CHECK(w.unit(frame)->destroyed());
        w.sim.tick();
        CHECK(w.heard() == "a OnDestroy; frame OnDestroy; ");
        CHECK_FALSE(w.unit(frame));
        CHECK_FALSE(w.sim.occupancy().ground_at(39, 39));
    }
}

TEST_CASE("An engineer whose build order is taken away before its unit is made hears "
          "OnFailedToBuild, once",
          "[build]") {
    World w;
    Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
    const std::string way =
        GENERATE("IssueClearCommands({a})", "a:Stop()", "a new order", "the order removed");
    const bool clearing = GENERATE(false, true);
    CAPTURE(way, clearing);
    if (clearing) {
        w.tree(24.0f, 20.0f);
    }
    w.order(a, CommandType::BuildMobile, "pgen", clearing ? 24.0f : 60.0f, 20.0f);
    const auto under_way = [&] { return clearing ? a.is_reclaiming() : a.is_moving(); };
    w.until("the order is under way", under_way);

    if (way == "a new order") {
        UnitCommand move;
        move.type = CommandType::Move;
        move.target_pos = {20.0f, 10.0f, 60.0f};
        w.sim.route_command({a.entity_id()}, move, true);
    } else if (way == "the order removed") {
        osc::sim::SimContext ctx = w.sim.sim_context();
        a.remove_command(a.command_queue().front().command_id, ctx);
    } else {
        w.run(way);
    }
    std::string told = "a OnFailedToBuild; ";
    if (clearing) {
        told = "a OnStopReclaim; " + told;
    }
    CHECK(w.heard() == told);
    for (int t = 0; t < 3; ++t) {
        w.sim.tick();
    }
    CHECK(w.heard() == told);
}

TEST_CASE("A build order taken away before it comes up fails nothing", "[build]") {
    World w;
    Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
    w.order(a, CommandType::Move, EntityId(), {60.0f, 10.0f, 60.0f});
    w.order(a, CommandType::BuildMobile, "pgen", 24.0f, 20.0f);
    w.until("it sets out", [&] { return a.is_moving(); });
    w.run("IssueClearCommands({a})");
    CHECK(w.heard().empty());
}

namespace {

/// What an engineer at (20, 20) is ordered to do, and the script that hears of it.
struct ScriptedWork {
    const char* hears;
    CommandType type;
};

/// Gives `a` the work: a damaged neutral building or a tree within its reach, or its enhancement.
void give(World& w, Unit& a, CommandType type) {
    if (type == CommandType::Reclaim) {
        w.order(a, type, w.tree(24.0f, 20.0f), {24.0f, 10.0f, 20.0f});
    } else if (type == CommandType::Repair) {
        w.sim.get_army(0)->set_alliance(1, osc::sim::Alliance::Neutral);
        w.sim.get_army(1)->set_alliance(0, osc::sim::Alliance::Neutral);
        Unit& hurt = w.make("b", "pgen", 2, 24.0f, 20.0f);
        hurt.set_health(hurt.max_health() * 0.5f);
        w.order(a, type, hurt);
    } else {
        w.order(a, type, "Gun", 0.0f, 0.0f);
    }
}

} // namespace

TEST_CASE("A script may clear its unit's orders, or give it others, as it hears of the work an "
          "order does",
          "[build][reclaim][enhance][orders]") {
    World w;
    const auto work = GENERATE(ScriptedWork{"OnStartBuild", CommandType::Repair},
                               ScriptedWork{"OnStartReclaim", CommandType::Reclaim},
                               ScriptedWork{"OnStopReclaim", CommandType::Reclaim},
                               ScriptedWork{"OnWorkBegin", CommandType::Enhance},
                               ScriptedWork{"OnWorkEnd", CommandType::Enhance});
    const bool gives_another = GENERATE(false, true);
    CAPTURE(work.hears, gives_another);
    w.run("calls = 0\n"
          "function Plain:GetReclaimCosts(target) return 1, 0, 30 end\n" // done within the test
          "function Plain:" +
          std::string(work.hears) +
          "()\n"
          "  calls = calls + 1\n"
          "  IssueClearCommands({self})\n" +
          (gives_another ? "  IssueMove({self}, {60, 10, 60})\n" : "") + "end");
    const auto calls = [&] {
        lua_getglobal(w.state.raw(), "calls");
        const auto n = static_cast<int>(lua_tonumber(w.state.raw(), -1));
        lua_pop(w.state.raw(), 1);
        return n;
    };
    Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
    a.add_command_cap("RULEUCC_Move");
    give(w, a, work.type);

    tick_until([&] { w.sim.tick(); }, "the script hears of the work", 400,
               [&] { return calls() > 0; });
    for (int t = 0; t < 5; ++t) w.sim.tick();
    // Heard once: the order went, and no other in its place
    CHECK(calls() == 1);
    CHECK_FALSE(a.is_enhancing());
    CHECK_FALSE(a.is_reclaiming());
    if (gives_another) {
        REQUIRE(a.command_queue().size() == 1);
        CHECK(a.command_queue().front().type == CommandType::Move);
        CHECK(a.is_moving());
    } else {
        CHECK(a.command_queue().empty());
    }
}

TEST_CASE("A script that gives its unit the same work each time it begins doesn't hold the tick up",
          "[build][orders]") {
    World w;
    w.run("calls = 0\n"
          "function Plain:OnStopBuild() end\n" // (not in `heard`, which would grow without end)
          "function Plain:OnStartBuild(target)\n"
          "  calls = calls + 1\n"
          "  IssueClearCommands({self})\n"
          "  IssueRepair({self}, target)\n"
          "end");
    Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
    a.add_command_cap("RULEUCC_Repair");
    give(w, a, CommandType::Repair);
    for (int t = 0; t < 40; ++t) w.sim.tick(); // returns: that is the test
    w.run("assert(calls > 0)");
    CHECK(a.command_queue().size() == 1);
}

TEST_CASE("A teleport cut short is told of once, and one that has warped isn't",
          "[kill][teleport]") {
    World w;
    w.run("function Plain:OnTeleportUnit() heard = heard .. self.tag .. ' OnTeleportUnit; ' end"
          " function Plain:OnFailedTeleport() heard = heard .. self.tag .. ' OnFailedTeleport; '"
          " end");
    Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
    const EntityId id = a.entity_id();
    w.order(a, CommandType::Teleport, EntityId(), {60.0f, 10.0f, 60.0f});
    w.until("the teleport begins", [&] { return a.teleporting(); });

    SECTION("killed") {
        w.run("a:Kill()");
        CHECK(w.heard() == "a OnFailedTeleport; a OnKilled; ");
        CHECK_FALSE(a.teleporting());
        w.run("moho.entity_methods.Destroy(a)");
        w.sim.tick();
        CHECK(w.heard() == "a OnFailedTeleport; a OnKilled; a OnDestroy; ");
        CHECK_FALSE(w.unit(id));
    }
    SECTION("destroyed") {
        w.run("moho.entity_methods.Destroy(a)");
        w.sim.tick();
        CHECK(w.heard() == "a OnDestroy; a OnFailedTeleport; ");
        CHECK_FALSE(w.unit(id));
    }
    SECTION("stopped") {
        w.run("IssueClearCommands({a})");
        CHECK(w.heard() == "a OnFailedTeleport; ");
        w.run("a:Kill()");
        CHECK(w.heard() == "a OnFailedTeleport; a OnKilled; ");
    }
    SECTION("done") {
        w.run("Warp(a, {60, 10, 60})");
        w.sim.tick();
        w.sim.tick();
        CHECK(a.command_queue().empty());
        w.run("a:Kill()");
        CHECK(w.heard() == "a OnKilled; ");
    }
}

namespace {

/// An air transport on an AssistMove that takes it to a builder ('walker'), with two units aboard
/// that can't be killed and don't fit under it: a structure's claim covers the map.
struct AssistWorld : World {
    Unit* lift = nullptr;
    Unit* walker = nullptr;
    std::vector<Unit*> aboard;

    AssistWorld() {
        lua_State* L = state.raw();
        run("bp = {BlueprintId = 'lift', Categories = {'AIR', 'MOBILE', 'TRANSPORTATION'},"
            " Defense = {MaxHealth = 100}, SizeX = 2, SizeY = 1, SizeZ = 2,"
            " Footprint = {SizeX = 2, SizeZ = 2}, AI = {GuardScanRadius = 10},"
            " Air = {CanFly = true, MaxAirspeed = 20, StartTurnDistance = 5,"
            "  TransportHoverHeight = 3},"
            " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 20, Elevation = 10}}");
        lua_getglobal(L, "bp");
        store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
        store.expose_to_lua(L);
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_rawget(L, LUA_REGISTRYINDEX);
        lua_pushstring(L, "lift");
        lua_getglobal(L, "Plain");
        lua_rawset(L, -3);
        lua_settop(L, 0);
        run(R"(
            function Plain:CheckCanBeKilled() return self.tag ~= 'p1' and self.tag ~= 'p2' end
            for _, name in ipairs({'OnStopTransportLoading', 'OnTransportAborted', 'OnKilled'}) do
                local what = name
                Plain[what] = function(self)
                    local state = self:IsUnitState('AssistMoving') and ' AssistMoving' or ''
                    heard = heard .. self.tag .. ' ' .. what .. state .. '; '
                end
            end
        )");
        lift = &make("lift", "lift", 1, 20.0f, 20.0f);
        lift->add_command_cap("RULEUCC_Transport");
        walker = &make("walker", "builder", 1, 60.5f, 20.5f);
        for (const char* tag : {"p1", "p2"}) {
            Unit& p = make(tag, "builder", 1, 20.5f, 30.5f);
            p.attach_to_transport(lift, sim.entity_registry(), L);
            order(p, CommandType::Move, EntityId(), {90.0f, 10.0f, 90.0f});
            aboard.push_back(&p);
        }
        UnitCommand assist;
        assist.type = CommandType::AssistMove;
        assist.target_pos = {60.0f, 10.0f, 120.0f};
        sim.number_command(assist);
        lift->push_command(assist, false);
        walker->push_command(assist, false);
    }

    void cover_map() {
        osc::sim::GroundOccupant all;
        all.caps = 0xff;
        all.rects.push_back({0, 0, 128, 128});
        sim.occupy_ground(make("cover", "pgen", 1, 100.0f, 100.0f).entity_id(), all);
    }
};

} // namespace

TEST_CASE("A transport's AssistMove ends with its transport, the load it runs first, and the units "
          "still aboard lose their orders",
          "[kill][transport]") {
    AssistWorld w;
    const EntityId id = w.lift->entity_id();
    const bool picking_up = GENERATE(false, true);
    CAPTURE(picking_up);
    w.until("the load begins", [&] {
        return picking_up ? w.lift->pickup_running() : w.lift->has_unit_state("TransportLoading");
    });
    REQUIRE(w.lift->pickup_running() == picking_up);
    REQUIRE(w.lift->has_unit_state("AssistMoving"));
    w.cover_map();
    const std::string ends =
        "lift OnStopTransportLoading AssistMoving; lift OnTransportAborted AssistMoving; ";

    SECTION("killed") {
        w.run("lift:Kill()");
        CHECK(w.heard() == ends + "lift OnKilled; ");
        CHECK_FALSE(w.lift->has_unit_state("AssistMoving"));
        CHECK_FALSE(w.lift->has_unit_state("TransportLoading"));
        w.run("moho.entity_methods.Destroy(lift)");
        w.sim.tick();
        CHECK(w.heard() == ends + "lift OnKilled; lift OnDestroy; ");
    }
    SECTION("destroyed") {
        w.run("moho.entity_methods.Destroy(lift)");
        w.sim.tick();
        CHECK(w.heard() == "lift OnDestroy; " + ends);
    }
    for (const Unit* p : w.aboard) {
        CHECK_FALSE(p->is_dying());
        CHECK(p->command_queue().empty());
    }
    CHECK_FALSE(w.unit(id));
}

TEST_CASE("An AssistMove that is done ends its load once and is over", "[transport]") {
    AssistWorld w;
    w.until("the walker beams up", [&] { return w.walker->beam_up_ticks() > 0; });
    tick_until([&] { w.sim.tick(); }, "the order is done", 400,
               [&] { return w.lift->command_queue().empty(); });
    CHECK(w.heard() == "lift OnStopTransportLoading AssistMoving; ");
    CHECK_FALSE(w.lift->has_unit_state("AssistMoving"));
    w.run("heard = '' Plain.CheckCanBeKilled = nil lift:Kill()");
    CHECK(w.heard() == "lift OnKilled; ");
}

TEST_CASE("A mobile build whose unit couldn't be made tries again as one at the unit cap does",
          "[build]") {
    World w;
    const bool at_cap = GENERATE(false, true);
    CAPTURE(at_cap);
    osc::sim::ArmyBrain& army = *w.sim.get_army(0);
    lua_State* L = w.state.raw();
    lua_newtable(L);
    lua_pushvalue(L, -1);
    lua_setglobal(L, "brain");
    army.set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    lua_pushstring(L, "__osc_create_building_unit");
    lua_rawget(L, LUA_REGISTRYINDEX);
    lua_setglobal(L, "make_unit");
    w.run("tries, refuse = {}, " + std::string(at_cap ? "false" : "true") + R"(
        function brain:OnUnitCapLimitReached() heard = heard .. 'cap; ' end
        function try(...)
            table.insert(tries, GetGameTick())
            if refuse then
                refuse = false
                return nil
            end
            return make_unit(unpack(arg))
        end)");
    lua_pushstring(L, "__osc_create_building_unit");
    lua_getglobal(L, "try");
    lua_rawset(L, LUA_REGISTRYINDEX);

    Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
    army.set_unit_cap(at_cap ? 1 : 1000);
    w.order(a, CommandType::BuildMobile, "pgen", 24.0f, 20.0f);
    const auto tries = [&] {
        lua_getglobal(L, "tries");
        const int n = luaL_getn(L, -1);
        lua_settop(L, 0);
        return n;
    };
    tick_until([&] { w.sim.tick(); }, "the unit is refused", 60, [&] { return tries() == 1; });
    CHECK(w.heard() == (at_cap ? "cap; " : ""));
    CHECK_FALSE(a.is_building());
    REQUIRE(a.command_queue().size() == 1);
    army.set_unit_cap(1000);
    CHECK(tick_until([&] { w.sim.tick(); }, "the build begins", 20,
                     [&] { return a.is_building(); }) == 9);
    CHECK(tries() == 2);
    CHECK(w.heard() == (at_cap ? "cap; " : ""));
}
