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

} // namespace

TEST_CASE(
    "A sacrifice to an enhancing unit banks on its script's WorkProgress, and leaves its work "
    "progress to the enhancement's next step",
    "[sacrifice][enhance]") {
    World w;
    w.run("local bp = __blueprints.builder bp.Enhancements.Gun.BuildTime = 1000"
          " bp.Economy.BuildCostMass = 10 bp.Economy.BuildCostEnergy = 100"
          " bp.Economy.SacrificeMassMult = 1 bp.Economy.SacrificeEnergyMult = 1");
    Unit& e = w.make("e", "builder", 1, 24.5f, 20.5f);
    w.order(e, CommandType::Enhance, "Gun", 0.0f, 0.0f);
    tick_until([&] { w.sim.tick(); }, "it enhances", 20,
               [&] { return e.is_enhancing() && e.work_progress() > 0.0f; });
    w.run("e.WorkItemBuildCostMass = 100 e.WorkItemBuildCostEnergy = 1000");
    Unit& a = w.make("a", "builder", 1, 20.5f, 20.5f);
    const EntityId id = a.entity_id();
    w.order(a, CommandType::Sacrifice, e);
    tick_until([&] { w.sim.tick(); }, "the sacrifice begins", 120,
               [&] { return w.heard().find("a OnStartSacrifice") != std::string::npos; });
    REQUIRE(e.is_enhancing());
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
