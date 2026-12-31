// A moving unit given a new order in place of its own, as Moho's UNIT_IssueCommand clears its
// queue: the tasks the clear ends stop its move or leave it going.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "blueprints/footprint.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/pathfinder.hpp"
#include "map/terrain.hpp"
#include "sim/bone_data.hpp"
#include "sim/prop.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using osc::f32;
using osc::u32;
using osc::sim::CommandType;
using osc::sim::EntityId;
using osc::sim::Unit;
using osc::sim::UnitCommand;
namespace oc = osc::blueprints::occupancy;

namespace {

constexpr u32 kMap = 128;

struct World {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    explicit World(u32 fall = 0) {
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 3;
        osc::blueprints::NamedFootprint land;
        land.name = "Vehicle1x1";
        land.size_x = 1;
        land.size_z = 1;
        land.caps = oc::kLand;
        land.max_water_depth = 0.05f;
        land.max_slope = 0.75f;
        store.add_footprint_class(land);
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        std::vector<osc::u16> heights(static_cast<size_t>(kMap + 1) * (kMap + 1), 1280);
        for (size_t i = 0; i < heights.size(); ++i) {
            heights[i] = static_cast<osc::u16>(1280 + fall * (kMap - i % (kMap + 1)));
        }
        osc::map::Heightmap hm(kMap, kMap, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.build_spatial_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");
        sim.set_game_setup(game);
        sim.set_moho_pathing(true);
        lua_State* L = state.raw();
        for (const char* bp : {
                 "{BlueprintId = 'walker', Categories = {'LAND', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 0.6, SizeY = 0.5, SizeZ = 0.6,"
                 " Footprint = {SizeX = 1, SizeZ = 1},"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 2, MaxAcceleration = 2,"
                 "  MaxBrake = 2, TurnRate = 180, TurnRadius = 0}}",
                 "{BlueprintId = 'builder', Categories = {'LAND', 'MOBILE', 'ENGINEER', 'RECLAIM'},"
                 " Defense = {MaxHealth = 100}, SizeX = 0.6, SizeY = 0.5, SizeZ = 0.6,"
                 " Footprint = {SizeX = 1, SizeZ = 1},"
                 " Economy = {BuildRate = 10, MaxBuildDistance = 5, BuildableCategory = {'pgen'}},"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 2, MaxAcceleration = 2,"
                 "  MaxBrake = 2, TurnRate = 180, TurnRadius = 0}}",
                 "{BlueprintId = 'pgen', Categories = {'STRUCTURE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1.6, SizeY = 1, SizeZ = 1.6,"
                 " Footprint = {SizeX = 2, SizeZ = 2},"
                 " Economy = {BuildTime = 10, BuildCostEnergy = 1, BuildCostMass = 1},"
                 " Physics = {MotionType = 'RULEUMT_None'}}",
                 "{BlueprintId = 'helper', Categories = {'LAND', 'MOBILE', 'ENGINEER', 'RECLAIM',"
                 " 'REPAIR', 'CAPTURE'}, Defense = {MaxHealth = 100}, SizeX = 0.6, SizeY = 0.5,"
                 " SizeZ = 0.6, Footprint = {SizeX = 1, SizeZ = 1},"
                 " General = {CommandCaps = {RULEUCC_Guard = true, RULEUCC_Sacrifice = true,"
                 "  RULEUCC_CallTransport = true}},"
                 " Economy = {BuildRate = 10, MaxBuildDistance = 5, BuildableCategory = {'pgen'}},"
                 " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 2, MaxAcceleration = 2,"
                 "  MaxBrake = 2, TurnRate = 180, TurnRadius = 0, StandUpright = true}}",
                 "{BlueprintId = 'beacon', Categories = {'STRUCTURE', 'FERRYBEACON'},"
                 " Defense = {MaxHealth = 100}, SizeX = 0.6, SizeY = 1, SizeZ = 0.6,"
                 " Footprint = {SizeX = 1, SizeZ = 1}, Physics = {MotionType = 'RULEUMT_None'}}",
                 "{BlueprintId = 'yard', Categories = {'FACTORY', 'STRUCTURE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 4.2, SizeY = 0.6, SizeZ = 4.4,"
                 " Footprint = {SizeX = 5, SizeZ = 5},"
                 " Physics = {MotionType = 'RULEUMT_None', SkirtOffsetX = -1.5,"
                 "  SkirtOffsetZ = -1.5, SkirtSizeX = 8, SkirtSizeZ = 8}}",
             }) {
            REQUIRE(state.do_string(std::string("return ") + bp).ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        }
        store.expose_to_lua(L);
        REQUIRE(state
                    .do_string("Plain = setmetatable({}, {__index = moho.unit_methods})"
                               " Plain.__index = Plain"
                               " function Plain:CheckBuildRestriction(bp)"
                               " return self:CanBuild(bp.BlueprintId) end"
                               " function Plain:GetReclaimCosts(target) return 1, 1, 1 end"
                               " function Plain:GetCaptureCosts(target) return 100, 1, 1 end")
                    .ok());
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        for (const char* id : {"walker", "builder", "pgen", "helper", "beacon", "yard"}) {
            lua_pushstring(L, id);
            lua_getglobal(L, "Plain");
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0);
    }

    Unit* make(const char* bp, f32 x, f32 z, int army = 1) {
        REQUIRE(state
                    .do_string("made = CreateUnit('" + std::string(bp) + "', " +
                               std::to_string(army) + ", " + std::to_string(x) + ", 10, " +
                               std::to_string(z) + ")")
                    .ok());
        Unit* found = nullptr;
        sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
            auto& u = static_cast<Unit&>(e);
            if (u.blueprint_id() == bp && u.position().x == x && u.position().z == z) {
                found = &u;
            }
        });
        REQUIRE(found);
        lua_settop(state.raw(), 0);
        return found;
    }

    osc::sim::Prop* tree(f32 x, f32 z) {
        auto p = std::make_unique<osc::sim::Prop>();
        p->set_position({x, 10.0f, z});
        p->set_footprint_size(1.0f, 1.0f);
        p->reclaimable_category = true;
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
        return raw;
    }

    void issue(Unit& u, CommandType type, f32 x, f32 z, bool clear, EntityId target = {}) {
        UnitCommand cmd;
        cmd.type = type;
        cmd.target_pos = {x, 10.0f, z};
        cmd.target_id = target;
        if (type == CommandType::BuildMobile) {
            cmd.blueprint_id = "pgen";
        }
        sim.route_command({u.entity_id()}, cmd, clear);
    }

    static osc::sim::Weapon& arm(Unit& u) {
        auto gun = std::make_unique<osc::sim::Weapon>();
        gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
        gun->max_range = 30.0f;
        gun->fire_clock = 1000000;
        u.add_weapon(std::move(gun));
        return *u.weapons().back();
    }

    f32 step(const Unit& u) {
        const osc::sim::Vector3 was = u.position();
        sim.tick();
        const f32 dx = u.position().x - was.x;
        const f32 dz = u.position().z - was.z;
        return std::sqrt(dx * dx + dz * dz);
    }

    f32 cruise(const Unit& u) {
        f32 last = 0.0f;
        for (int t = 0; t < 40; ++t) {
            last = step(u);
        }
        return last;
    }
};

std::vector<f32> steps(World& w, const Unit& u, int n) {
    std::vector<f32> out;
    out.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        out.push_back(w.step(u));
    }
    return out;
}

void move_order(World& w, const Unit& u, u32 command, f32 x, f32 z, EntityId target = {}) {
    osc::sim::SimCallbackEntry cb;
    cb.func_name = osc::sim::kSetCommandTargetCallback;
    cb.args["Command"] = static_cast<double>(command);
    if (target) {
        cb.args["Target"] = static_cast<double>(target.key());
    } else {
        cb.args["X"] = static_cast<double>(x);
        cb.args["Y"] = 0.0;
        cb.args["Z"] = static_cast<double>(z);
    }
    cb.unit_ids = {u.entity_id()};
    w.sim.submit_callback(cb);
}

f32 off_bow(const Unit& u, f32 x, f32 z) {
    const osc::sim::Vector3 ahead =
        osc::sim::quat_rotate(u.orientation(), osc::sim::Vector3{0.0f, 0.0f, 1.0f});
    const f32 dx = x - u.position().x;
    const f32 dz = z - u.position().z;
    return std::acos((ahead.x * dx + ahead.z * dz) / std::sqrt(dx * dx + dz * dz)) * 57.29578f;
}

std::string shown(const std::vector<f32>& s) {
    std::string out;
    for (const f32 v : s) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%s%.4f", out.empty() ? "" : " ", static_cast<double>(v));
        out += buf;
    }
    return out;
}

} // namespace

TEST_CASE("A moving unit given a new order brakes only when the order, or the second order of "
          "the queue it had, is one Moho's move task stops for",
          "[order-switch]") {
    struct Case {
        const char* what;
        CommandType next;
        std::optional<CommandType> second;
        bool brakes;
    };
    const Case c =
        GENERATE(Case{"a move", CommandType::Move, std::nullopt, false},
                 Case{"a move after a move", CommandType::Move, CommandType::Move, false},
                 Case{"a move, a build behind the old one", CommandType::Move,
                      CommandType::BuildMobile, true},
                 Case{"a build", CommandType::BuildMobile, std::nullopt, true},
                 Case{"a build after a move", CommandType::BuildMobile, CommandType::Move, true});
    CAPTURE(c.what);
    World w;
    Unit& b = *w.make("builder", 20.5f, 60.5f);
    w.issue(b, CommandType::Move, 110.5f, 60.5f, true);
    if (c.second) {
        w.issue(b, *c.second, 116.0f, 60.0f, false);
    }
    const f32 top = w.cruise(b);
    REQUIRE(top > 0.19f);
    w.issue(b, c.next, 100.0f, 60.0f, true);
    const std::vector<f32> s = steps(w, b, 3);
    INFO("cruise " << top << ", then " << shown(s));
    if (c.brakes) {
        CHECK(std::abs(s[0] - (2.0f * top - 0.06f)) < 1e-3f);
        CHECK(std::abs(s[1] - (top - 0.06f)) < 1e-3f);
    } else {
        CHECK(std::abs(s[0] - top) < 1e-3f);
        CHECK(std::abs(s[1] - top) < 1e-3f);
    }
}

TEST_CASE("A moving builder given a build in reach brakes along its spline to the end, once",
          "[order-switch]") {
    World w;
    Unit& b = *w.make("builder", 20.5f, 60.5f);
    w.issue(b, CommandType::Move, 110.5f, 60.5f, true);
    const f32 top = w.cruise(b);
    REQUIRE(top > 0.19f);
    w.issue(b, CommandType::BuildMobile, b.position().x + 6.0f, 64.0f, true);
    const std::vector<f32> s = steps(w, b, 7);
    INFO("cruise " << top << ", then " << shown(s));
    CHECK(std::abs(s[0] - (2.0f * top - 0.06f)) < 1e-3f);
    CHECK(std::abs(s[1] - (top - 0.06f)) < 1e-3f);
    for (size_t i = 1; i + 1 < s.size() && s[i + 1] > 0.0f; ++i) {
        CAPTURE(i);
        CHECK(std::abs(s[i] - s[i + 1] - 0.02f) < 1e-3f);
    }
}

TEST_CASE("A moving unit given a reclaim, or a build on a site to clear, brakes from the reclaim "
          "task's start, a node a tick",
          "[order-switch]") {
    const bool build = GENERATE(false, true);
    CAPTURE(build);
    World w;
    Unit& b = *w.make("builder", 20.5f, 60.5f);
    w.issue(b, CommandType::Move, 110.5f, 60.5f, true);
    const f32 top = w.cruise(b);
    REQUIRE(top > 0.19f);
    const osc::sim::Prop* tree = w.tree(std::round(b.position().x) + 20.0f, 66.0f);
    if (build) {
        w.issue(b, CommandType::BuildMobile, tree->position().x, tree->position().z, true);
    } else {
        w.issue(b, CommandType::Reclaim, tree->position().x, tree->position().z, true,
                tree->entity_id());
    }
    const std::vector<f32> s = steps(w, b, 3);
    INFO("cruise " << top << ", then " << shown(s));
    CHECK(std::abs(s[0] - (top - 0.02f)) < 1e-3f);
    CHECK(std::abs(s[1] - (top - 0.04f)) < 1e-3f);
}

TEST_CASE("A unit given a reclaim in reach brakes along the one spline its reclaim's start made",
          "[order-switch]") {
    World w;
    Unit& b = *w.make("builder", 20.5f, 60.5f);
    w.issue(b, CommandType::Move, 110.5f, 60.5f, true);
    const f32 top = w.cruise(b);
    REQUIRE(top > 0.19f);
    const osc::sim::Prop* tree = w.tree(std::round(b.position().x) + 4.0f, 62.0f);
    w.issue(b, CommandType::Reclaim, tree->position().x, tree->position().z, true,
            tree->entity_id());
    w.sim.tick();
    REQUIRE(b.navigator().has_spline());
    size_t at = b.navigator().spline().current();
    for (int t = 0; t < 4; ++t) {
        w.sim.tick();
        CAPTURE(t);
        REQUIRE(b.navigator().has_spline());
        CHECK(b.navigator().spline().current() == at + 1);
        at = b.navigator().spline().current();
    }
}

TEST_CASE("A unit that moved on a patrol or a guard brakes as a new move takes its place",
          "[order-switch]") {
    const CommandType old = GENERATE(CommandType::Patrol, CommandType::Guard);
    CAPTURE(static_cast<int>(old));
    World w;
    Unit& b = *w.make("builder", 20.5f, 60.5f);
    if (old == CommandType::Guard) {
        const Unit& far = *w.make("walker", 80.5f, 60.5f);
        b.add_command_cap("RULEUCC_Guard");
        w.issue(b, CommandType::Guard, far.position().x, far.position().z, true, far.entity_id());
    } else {
        w.issue(b, CommandType::Patrol, 110.5f, 60.5f, true);
    }
    f32 top = 0.0f;
    osc::test::tick_until([&] { top = w.step(b); }, "the unit moves at its top speed", 200,
                          [&] { return top > 0.19f; });
    w.issue(b, CommandType::Move, 100.0f, 70.0f, true);
    const std::vector<f32> s = steps(w, b, 3);
    INFO("cruise " << top << ", then " << shown(s));
    CHECK(std::abs(s[0] - (2.0f * top - 0.06f)) < 1e-3f);
    CHECK(std::abs(s[1] - (top - 0.06f)) < 1e-3f);
}

TEST_CASE("A unit walking to its work brakes a node a tick from its order's step as the work is "
          "moved; moving a later order leaves the walk going",
          "[order-switch]") {
    struct Case {
        const char* what;
        CommandType type;
        bool head;
    };
    const Case c = GENERATE(Case{"its build", CommandType::BuildMobile, true},
                            Case{"its reclaim", CommandType::Reclaim, true},
                            Case{"the build after its own", CommandType::BuildMobile, false});
    CAPTURE(c.what);
    World w;
    Unit& b = *w.make("builder", 20.5f, 60.5f);
    if (c.type == CommandType::Reclaim) {
        const osc::sim::Prop* far = w.tree(110.0f, 60.0f);
        w.issue(b, c.type, 110.0f, 60.0f, true, far->entity_id());
    } else {
        w.issue(b, c.type, 110.0f, 60.0f, true);
    }
    if (!c.head) {
        w.issue(b, CommandType::BuildMobile, 116.0f, 70.0f, false);
    }
    const f32 top = w.cruise(b);
    REQUIRE(top > 0.19f);
    const f32 x = std::round(b.position().x) + 4.0f;
    osc::sim::SimCallbackEntry cb;
    cb.func_name = osc::sim::kSetCommandTargetCallback;
    cb.args["Command"] = static_cast<double>(b.command_queue()[c.head ? 0 : 1].command_id);
    if (c.type == CommandType::Reclaim) {
        cb.args["Target"] = static_cast<double>(w.tree(x, 62.0f)->entity_id().key());
    } else {
        cb.args["X"] = static_cast<double>(x);
        cb.args["Y"] = 0.0;
        cb.args["Z"] = 64.0;
    }
    cb.unit_ids = {b.entity_id()};
    w.sim.submit_callback(cb);
    const std::vector<f32> s = steps(w, b, 3);
    INFO("cruise " << top << ", then " << shown(s));
    if (c.head) {
        CHECK(std::abs(s[0] - (top - 0.02f)) < 1e-3f);
        CHECK(std::abs(s[1] - (top - 0.04f)) < 1e-3f);
    } else {
        CHECK(std::abs(s[0] - top) < 1e-3f);
        CHECK(std::abs(s[1] - top) < 1e-3f);
    }
}

TEST_CASE("A move with the id of an earlier order whose walk was aborted goes on its way",
          "[order-switch]") {
    const bool same_id = GENERATE(true, false);
    CAPTURE(same_id);
    World w;
    Unit& b = *w.make("builder", 20.5f, 60.5f);
    const osc::sim::Prop* tree = w.tree(40.0f, 60.0f);
    UnitCommand reclaim;
    reclaim.type = CommandType::Reclaim;
    reclaim.target_pos = tree->position();
    reclaim.target_id = tree->entity_id();
    reclaim.command_id = 77;
    w.sim.route_command({b.entity_id()}, reclaim, true);
    osc::test::tick_until([&] { w.sim.tick(); }, "the reclaim is done", 600,
                          [&] { return b.command_queue().empty(); });
    REQUIRE(b.position().x > 30.0f);
    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {100.0f, 10.0f, 60.5f};
    move.command_id = same_id ? 77 : 78;
    w.sim.route_command({b.entity_id()}, move, true);
    const f32 from = b.position().x;
    for (int t = 0; t < 10; ++t) {
        w.sim.tick();
    }
    CHECK(b.command_queue().size() == 1);
    CHECK(b.position().x > from + 0.5f);
}

TEST_CASE("A build under way moved elsewhere ends where it stands, its unit left unfinished, and "
          "its builder, Building until its order ends, takes up the new site or fails on it",
          "[order-switch]") {
    struct Case {
        const char* what;
        f32 x;
        f32 z;
        bool builds;
    };
    const Case c = GENERATE(Case{"to free ground", 30.0f, 66.0f, true},
                            Case{"onto the unit it left", 24.0f, 60.0f, false});
    CAPTURE(c.what);
    World w;
    REQUIRE(w.state
                .do_string("heard = ''"
                           " function Plain:OnStopBuild(u, order)"
                           "   heard = heard .. 'stop ' .. tostring(order) .. ' '"
                           " end"
                           " function Plain:OnFailedToBuild() heard = heard .. 'failed ' end")
                .ok());
    const auto heard = [&] {
        lua_State* L = w.state.raw();
        lua_getglobal(L, "heard");
        std::string s = lua_tostring(L, -1);
        lua_pop(L, 1);
        return s;
    };
    Unit& b = *w.make("builder", 20.5f, 60.5f);
    const auto building = [&] {
        lua_State* L = w.state.raw();
        lua_getglobal(L, "moho");
        lua_pushstring(L, "unit_methods");
        lua_gettable(L, -2);
        lua_pushstring(L, "IsUnitState");
        lua_gettable(L, -2);
        lua_rawgeti(L, LUA_REGISTRYINDEX, b.lua_table_ref());
        lua_pushstring(L, "Building");
        REQUIRE(lua_pcall(L, 2, 1, 0) == 0);
        const bool in = lua_toboolean(L, -1) != 0;
        lua_pop(L, 3);
        return in;
    };
    w.issue(b, CommandType::BuildMobile, 23.0f, 60.0f, true);
    osc::test::tick_until([&] { w.sim.tick(); }, "the build begins", 100,
                          [&] { return static_cast<bool>(b.build_target_id()); });
    for (int t = 0; t < 5; ++t) {
        w.sim.tick();
    }
    const EntityId left = b.build_target_id();
    REQUIRE(left);
    CHECK(building());
    osc::sim::SimCallbackEntry cb;
    cb.func_name = osc::sim::kSetCommandTargetCallback;
    cb.args["Command"] = static_cast<double>(b.command_queue().front().command_id);
    cb.args["X"] = static_cast<double>(c.x);
    cb.args["Y"] = 0.0;
    cb.args["Z"] = static_cast<double>(c.z);
    cb.unit_ids = {b.entity_id()};
    w.sim.submit_callback(cb);
    w.sim.tick();
    CHECK(heard() == "stop MobileBuild ");
    CHECK(b.build_target_id() != left);
    CHECK(building());
    const auto* unfinished = static_cast<const Unit*>(w.sim.entity_registry().find(left));
    REQUIRE(unfinished);
    CHECK(unfinished->is_being_built());
    if (c.builds) {
        bool held = true;
        osc::test::tick_until([&] { w.sim.tick(); }, "a build begins at the new site", 300,
                              [&] {
                                  held = held && building();
                                  return b.build_target_id() && b.build_target_id() != left;
                              });
        CHECK(held);
        const osc::sim::Entity* site = w.sim.entity_registry().find(b.build_target_id());
        REQUIRE(site);
        CHECK(site->position().x == c.x);
        CHECK(site->position().z == c.z);
        CHECK(heard() == "stop MobileBuild ");
    } else {
        osc::test::tick_until([&] { w.sim.tick(); }, "the order ends", 100,
                              [&] { return b.command_queue().empty(); });
        CHECK(heard() == "stop MobileBuild failed ");
        CHECK_FALSE(b.build_target_id());
        CHECK_FALSE(building());
    }
    CHECK(static_cast<const Unit*>(w.sim.entity_registry().find(left))->is_being_built());
}

TEST_CASE("A unit on its way for an order moved elsewhere drops its path in the tick of the "
          "edit, its navigator thinking from where it stands: on a move, a patrol leg, an "
          "attack-move, a walk up to the factory it guards or to what it sacrifices to",
          "[order-switch]") {
    struct Case {
        const char* what;
        CommandType type;
        const char* target;
    };
    const Case c = GENERATE(Case{"a move", CommandType::Move, nullptr},
                            Case{"a patrol leg", CommandType::Patrol, nullptr},
                            Case{"an attack-move", CommandType::AggressiveMove, nullptr},
                            Case{"a guard of a factory", CommandType::Guard, "yard"},
                            Case{"a sacrifice", CommandType::Sacrifice, "walker"});
    CAPTURE(c.what);
    World w;
    Unit& b = *w.make("helper", 20.5f, 60.5f);
    EntityId next;
    if (c.target) {
        Unit* to = w.make(c.target, 110.5f, 60.5f);
        Unit* other = w.make(c.target, 40.5f, 110.5f);
        if (c.type == CommandType::Sacrifice) {
            to->set_health(50.0f);
            other->set_health(50.0f);
        }
        next = other->entity_id();
        w.issue(b, c.type, 110.5f, 60.5f, true, to->entity_id());
    } else {
        w.issue(b, c.type, 110.5f, 60.5f, true);
    }
    REQUIRE(w.cruise(b) > 0.19f);
    REQUIRE(b.navigator().waypoint());
    REQUIRE(b.navigator().waypoint()->x > b.position().x + 2.0f);
    move_order(w, b, b.command_queue().front().command_id, 40.5f, 110.5f, next);
    w.sim.tick();
    const osc::sim::Vector3* heading = b.navigator().waypoint();
    REQUIRE(heading);
    INFO("at " << b.position().x << "," << b.position().z << ", heading for " << heading->x << ","
               << heading->z);
    CHECK(std::abs(heading->x - b.position().x) <= 0.5f);
    CHECK(std::abs(heading->z - b.position().z) <= 0.5f);
    osc::test::tick_until([&] { w.sim.tick(); }, "it heads for the new place", 3,
                          [&] {
                              heading = b.navigator().waypoint();
                              return heading && heading->z > b.position().z + 1.0f;
                          });
}

TEST_CASE("A unit whose walk to its work is moved in the tick it reaches the old place brakes a "
          "node a tick along its spline, not stopping there",
          "[order-switch]") {
    struct Case {
        const char* what;
        CommandType type;
    };
    const Case c = GENERATE(Case{"a build", CommandType::BuildMobile},
                            Case{"a reclaim", CommandType::Reclaim});
    CAPTURE(c.what);
    const auto start = [&](World& w) {
        Unit& b = *w.make("helper", 20.5f, 60.5f);
        EntityId target;
        EntityId next;
        if (c.type == CommandType::Reclaim) {
            target = w.tree(40.0f, 60.0f)->entity_id();
            next = w.tree(40.0f, 100.0f)->entity_id();
        }
        w.issue(b, c.type, 40.0f, 60.0f, true, target);
        return std::pair<Unit*, EntityId>{&b, next};
    };
    int arrives = 0;
    {
        World w;
        Unit& b = *start(w).first;
        w.sim.tick();
        REQUIRE(b.navigator().busy());
        while (b.navigator().busy() && arrives < 400) {
            w.sim.tick();
            ++arrives;
        }
        REQUIRE(arrives < 400);
    }
    World w;
    const auto [b, next] = start(w);
    for (int t = 1; t < arrives; ++t) {
        w.sim.tick();
    }
    const f32 before = w.step(*b);
    REQUIRE(before > 0.1f);
    REQUIRE(b->navigator().busy());
    move_order(w, *b, b->command_queue().front().command_id, 40.0f, 100.0f, next);
    const std::vector<f32> s = steps(w, *b, 2);
    INFO(before << " then " << shown(s));
    CHECK(std::abs(s[0] - (before - 0.02f)) < 1e-3f);
    CHECK(std::abs(s[1] - (before - 0.04f)) < 1e-3f);
}

TEST_CASE("A unit driving downhill given a repair in reach slows by its brake each tick",
          "[order-switch]") {
    const bool unfinished = GENERATE(false, true);
    CAPTURE(unfinished);
    World w(32);
    Unit& b = *w.make("helper", 20.5f, 60.5f);
    w.issue(b, CommandType::Move, 110.5f, 60.5f, true);
    const f32 top = w.cruise(b);
    REQUIRE(top > 0.19f);
    Unit& hurt = *w.make("pgen", std::round(b.position().x) + 4.0f, 63.0f);
    hurt.set_health(10.0f);
    if (unfinished) {
        hurt.set_is_being_built(true);
        hurt.set_fraction_complete(0.1f);
    }
    w.issue(b, CommandType::Repair, hurt.position().x, hurt.position().z, true, hurt.entity_id());
    const std::vector<f32> s = steps(w, b, 7);
    INFO("cruise " << top << ", then " << shown(s));
    for (size_t i = 1; i < s.size(); ++i) {
        CAPTURE(i);
        CHECK(std::abs(s[i - 1] - s[i] - 0.02f) < 1e-4f);
    }
}

TEST_CASE("A moving unit whose order finds its target in reach brakes along one spline",
          "[order-switch]") {
    const std::string what =
        GENERATE("repair", "help build", "capture", "help reclaim", "attack", "attack the ground",
                 "launch a nuke", "launch a tactical missile");
    CAPTURE(what);
    World w;
    Unit& b = *w.make("helper", 20.5f, 60.5f);
    osc::sim::Weapon& gun = World::arm(b);
    w.issue(b, CommandType::Move, 110.5f, 60.5f, true);
    REQUIRE(w.cruise(b) > 0.19f);
    const f32 x = std::round(b.position().x) + 4.0f;
    const auto order = [&](CommandType type, const Unit& target) {
        w.issue(b, type, target.position().x, target.position().z, true, target.entity_id());
    };
    if (what == "repair" || what == "help build") {
        Unit& hurt = *w.make("pgen", x, 63.0f);
        hurt.set_health(10.0f);
        if (what == "help build") {
            hurt.set_is_being_built(true);
            hurt.set_fraction_complete(0.1f);
        }
        order(CommandType::Repair, hurt);
    } else if (what == "capture") {
        order(CommandType::Capture, *w.make("pgen", x, 63.0f, 2));
    } else if (what == "help reclaim") {
        osc::sim::Prop* tree = w.tree(x, 63.0f);
        Unit& ward = *w.make("helper", x + 0.5f, 65.5f);
        w.issue(ward, CommandType::Reclaim, x, 63.0f, true, tree->entity_id());
        osc::test::tick_until([&] { w.sim.tick(); }, "the ward reclaims", 20,
                              [&] { return ward.is_reclaiming(); });
        order(CommandType::Guard, ward);
    } else if (what == "attack") {
        order(CommandType::Attack, *w.make("pgen", x + 8.0f, 63.0f, 2));
    } else if (what == "attack the ground") {
        w.issue(b, CommandType::Attack, x + 8.0f, 63.0f, true);
    } else {
        gun.manual_fire = true;
        gun.counted_projectile = true;
        gun.nuke_weapon = what == "launch a nuke";
        gun.max_projectile_storage = 1;
        gun.projectile_bp_id = "/missile";
        w.issue(b, gun.nuke_weapon ? CommandType::Nuke : CommandType::Tactical, x + 8.0f, 63.0f,
                true);
    }
    w.sim.tick();
    w.sim.tick();
    REQUIRE(b.navigator().has_spline());
    size_t at = b.navigator().spline().current();
    for (int t = 0; t < 4; ++t) {
        w.sim.tick();
        CAPTURE(t);
        REQUIRE(b.navigator().has_spline());
        CHECK(b.navigator().spline().current() == at + 1);
        at = b.navigator().spline().current();
    }
    REQUIRE_FALSE(b.command_queue().empty());
    CHECK(b.command_queue().front().type != CommandType::Move);
}

TEST_CASE("A unit given an attack on the ground out of reach as it rolls keeps the place in its "
          "weapon's square it took first while it waits for its path",
          "[order-switch]") {
    World w;
    Unit& b = *w.make("helper", 20.5f, 60.5f);
    World::arm(b);
    w.issue(b, CommandType::Move, 110.5f, 60.5f, true);
    REQUIRE(w.cruise(b) > 0.19f);
    w.issue(b, CommandType::Attack, std::round(b.position().x) + 5.0f, 110.5f, true);
    w.sim.tick();
    REQUIRE(b.navigator().moho_active());
    const osc::sim::Vector3 goal = b.navigator().goal();
    int waited = 0;
    for (int t = 0; t < 10; ++t) {
        const bool waiting = !b.navigator().is_moving();
        const f32 was = b.position().x;
        w.sim.tick();
        if (waiting && b.position().x != was) {
            ++waited;
        }
        CAPTURE(t);
        CHECK(b.navigator().goal().x == goal.x);
        CHECK(b.navigator().goal().z == goal.z);
    }
    CHECK(waited > 0);
}

TEST_CASE("A unit turns its AttackAngle off the point of the ground or of the unit it aims at",
          "[order-switch]") {
    const bool ground = GENERATE(true, false);
    CAPTURE(ground);
    osc::sim::BoneData bones;
    bones.bones.resize(2);
    bones.bones[1].parent_index = 0;
    bones.bones[1].local_position = {0.0f, 0.0f, 8.0f};
    bones.bones[1].world_position = {0.0f, 0.0f, 8.0f};
    bones.target_bones = {1};
    World w;
    Unit& b = *w.make("helper", 20.5f, 60.5f);
    b.set_attack_angle(60.0f);
    World::arm(b);
    EntityId foe;
    if (!ground) {
        Unit& tower = *w.make("pgen", 40.0f, 60.0f, 2);
        tower.set_bone_data(&bones);
        foe = tower.entity_id();
    }
    const f32 z = ground ? 60.0f : 68.0f;
    w.issue(b, CommandType::Attack, 40.0f, 60.0f, true, foe);
    osc::test::tick_until([&] { w.sim.tick(); }, "the point is 60 degrees off the bow", 40,
                          [&] { return std::abs(off_bow(b, 40.0f, z) - 60.0f) < 2.0f; });
}

TEST_CASE("A unit back in reach of its target faces it off the bow as it stops", "[order-switch]") {
    World w;
    Unit& b = *w.make("helper", 20.5f, 60.5f);
    b.set_attack_angle(60.0f);
    World::arm(b);
    Unit& foe = *w.make("walker", 40.5f, 60.5f, 2);
    w.issue(b, CommandType::Attack, 40.5f, 60.5f, true, foe.entity_id());
    osc::test::tick_until([&] { w.sim.tick(); }, "it faces its target", 20,
                          [&] { return b.attack_facing().x != 0.0f; });
    const auto put = [&](f32 x) {
        foe.set_position({x, 10.0f, 60.5f});
        foe.place_now();
    };
    put(100.5f);
    osc::test::tick_until([&] { w.sim.tick(); }, "it goes after its target", 20,
                          [&] { return b.navigator().is_moving() && b.attack_facing().x == 0.0f; });
    put(40.5f);
    osc::test::tick_until([&] { w.sim.tick(); }, "it stops", 3,
                          [&] { return !b.navigator().is_moving(); });
    CHECK(b.attack_facing().x != 0.0f);
}

TEST_CASE("A unit that comes in reach of what it attacks stops the tick after it takes the target",
          "[order-switch]") {
    const std::string what = GENERATE("a unit", "the ground", "a unit, with an overcharge");
    CAPTURE(what);
    World w;
    Unit& b = *w.make("helper", 20.5f, 60.5f);
    osc::sim::Weapon& gun = World::arm(b);
    CommandType type = CommandType::Attack;
    if (what == "a unit, with an overcharge") {
        gun.manual_fire = true;
        gun.overcharge = true;
        type = CommandType::Overcharge;
        b.add_command_cap("RULEUCC_Overcharge");
    }
    const EntityId foe =
        what == "the ground" ? EntityId{} : w.make("pgen", 80.0f, 60.0f, 2)->entity_id();
    w.issue(b, type, 80.0f, 60.0f, true, foe);
    const auto taken = [&] {
        const auto& queue = b.command_queue();
        return !queue.empty() && queue.front().engaged;
    };
    osc::test::tick_until([&] { w.sim.tick(); }, "it takes the target", 300, taken);
    CHECK(b.navigator().is_moving());
    w.sim.tick();
    CHECK_FALSE(b.navigator().is_moving());
}

namespace {

bool thinks_where_it_stands(const Unit& u) {
    const osc::sim::Vector3* to = u.navigator().waypoint();
    REQUIRE(to);
    return std::abs(to->x - u.position().x) <= 0.5f && std::abs(to->z - u.position().z) <= 0.5f;
}

} // namespace

TEST_CASE("A walk whose order is dragged, within its goal's cell too, is searched again from where "
          "the unit stands in the tick of the drag",
          "[order-switch]") {
    struct Case {
        const char* what;
        std::optional<std::pair<f32, f32>> to;
    };
    const Case c = GENERATE(Case{"not dragged", std::nullopt},
                            Case{"within the cell", std::pair{110.7f, 60.3f}},
                            Case{"to another cell", std::pair{110.5f, 70.5f}});
    CAPTURE(c.what);
    World w;
    Unit& b = *w.make("walker", 20.5f, 60.5f);
    w.issue(b, CommandType::Move, 110.5f, 60.5f, true);
    REQUIRE(w.cruise(b) > 0.19f);
    REQUIRE_FALSE(thinks_where_it_stands(b));
    if (c.to) {
        move_order(w, b, b.command_queue().front().command_id, c.to->first, c.to->second);
    }
    w.sim.tick();
    CHECK(thinks_where_it_stands(b) == c.to.has_value());
    CHECK(b.navigator().goal().x == (c.to ? c.to->first : 110.5f));
    CHECK(b.navigator().goal().z == (c.to ? c.to->second : 60.5f));
}

TEST_CASE("A land unit walking on a Transport order, or to a ferry beacon, heads for the new place "
          "in the tick its order is dragged",
          "[order-switch]") {
    const bool ferry = GENERATE(false, true);
    const bool dragged = GENERATE(false, true);
    CAPTURE(ferry, dragged);
    World w;
    Unit& b = *w.make("helper", 20.5f, 60.5f);
    EntityId next;
    if (ferry) {
        const Unit& beacon = *w.make("beacon", 110.5f, 60.5f);
        next = w.make("beacon", 40.5f, 110.5f)->entity_id();
        w.issue(b, CommandType::WaitForFerry, 110.5f, 60.5f, true, beacon.entity_id());
    } else {
        Unit& transport = *w.make("walker", 20.5f, 20.5f);
        transport.add_category("TRANSPORTATION");
        UnitCommand order;
        order.type = CommandType::AssistMove;
        order.target_pos = {110.5f, 10.0f, 60.5f};
        w.sim.route_command({b.entity_id(), transport.entity_id()}, order, true);
    }
    REQUIRE(w.cruise(b) > 0.19f);
    REQUIRE_FALSE(thinks_where_it_stands(b));
    const osc::sim::Vector3 was = b.navigator().goal();
    if (dragged) {
        move_order(w, b, b.command_queue().front().command_id, 40.5f, 110.5f, next);
    }
    w.sim.tick();
    CHECK(thinks_where_it_stands(b) == dragged);
    CHECK(b.navigator().goal().x == (dragged ? 40.5f : was.x));
    CHECK(b.navigator().goal().z == (dragged ? 110.5f : was.z));
    for (int t = 0; t < 10; ++t) {
        w.sim.tick();
    }
    CHECK(b.navigator().goal().x == (dragged ? 40.5f : was.x));
    CHECK(b.navigator().goal().z == (dragged ? 110.5f : was.z));
}

namespace {

void put_ward(Unit& ward, f32 z) {
    ward.set_position({90.5f, 10.0f, z});
    ward.place_now();
}

} // namespace

TEST_CASE("An engineer following its ward asks its navigator again in the tick it searches its way "
          "on",
          "[order-switch][guard]") {
    const bool moved = GENERATE(true, false);
    CAPTURE(moved);
    const auto waits_for_path = [](const Unit& u) {
        return u.navigator().status() == osc::sim::Navigator::Status::WaitingForPath;
    };
    const auto start = [](World& w) {
        Unit& b = *w.make("helper", 20.5f, 60.5f);
        Unit& ward = *w.make("helper", 90.5f, 60.5f);
        w.issue(b, CommandType::Guard, 90.5f, 60.5f, true, ward.entity_id());
        REQUIRE(w.cruise(b) > 0.19f);
        const f32 x = std::round(b.position().x) + 6.0f;
        for (const f32 z : {56.0f, 58.0f, 60.0f, 62.0f, 64.0f}) {
            w.make("pgen", x, z);
        }
        return std::pair<Unit*, Unit*>{&b, &ward};
    };
    int ticks = 0;
    {
        World w;
        const Unit& b = *start(w).first;
        ticks = osc::test::tick_until([&] { w.sim.tick(); }, "its navigator searches again", 60,
                                      [&] { return waits_for_path(b); });
    }
    World w;
    const auto [b, ward] = start(w);
    for (int t = 1; t < ticks; ++t) {
        w.sim.tick();
    }
    REQUIRE_FALSE(waits_for_path(*b));
    const f32 was = b->navigator().goal().z;
    if (moved) {
        put_ward(*ward, 100.5f);
    }
    w.sim.tick();
    REQUIRE(waits_for_path(*b));
    CHECK((b->navigator().goal().z > 90.0f) == moved);
    CHECK((b->navigator().goal().z == was) != moved);
}

TEST_CASE("An engineer following its ward asks its navigator again from the tick it takes the "
          "first goal up, not while it thinks over one given again where the engineer stands",
          "[order-switch][guard]") {
    World w;
    Unit& b = *w.make("helper", 20.5f, 60.5f);
    Unit& ward = *w.make("helper", 90.5f, 60.5f);
    w.issue(b, CommandType::Guard, 90.5f, 60.5f, true, ward.entity_id());
    w.sim.tick();
    REQUIRE(b.navigator().busy());
    put_ward(ward, 80.5f);
    w.sim.tick();
    const f32 second = b.navigator().goal().z;
    CHECK(std::abs(second - 80.5f) < 4.0f);
    put_ward(ward, 100.5f);
    w.sim.tick();
    CHECK(b.navigator().goal().z == second);
    osc::test::tick_until([&] { w.sim.tick(); }, "it asks for the ward's last place", 10,
                          [&] { return b.navigator().goal().z > 90.0f; });
}

TEST_CASE("With grid pathing an engineer following its ward asks again as it moves, not while it "
          "waits for a path",
          "[order-switch][guard]") {
    const bool waits = GENERATE(false, true);
    CAPTURE(waits);
    World w;
    w.sim.set_moho_pathing(false);
    if (waits) {
        for (int i = 0; i < osc::map::Pathfinder::MAX_REQUESTS_PER_TICK; ++i) {
            const f32 z = 10.5f + 4.0f * static_cast<f32>(i);
            w.issue(*w.make("walker", 20.5f, z), CommandType::Move, 60.5f, z, true);
        }
    }
    Unit& ward = *w.make("helper", 90.5f, 60.5f);
    Unit& b = *w.make("helper", 20.5f, 60.5f);
    w.issue(b, CommandType::Guard, 90.5f, 60.5f, true, ward.entity_id());
    w.sim.tick();
    REQUIRE(b.navigator().busy());
    REQUIRE(b.navigator().is_moving() != waits);
    const f32 was = b.navigator().goal().z;
    ward.set_position({90.5f, 10.0f, 100.5f});
    ward.place_now();
    w.sim.tick();
    CHECK((b.navigator().goal().z > 90.0f) != waits);
    CHECK((b.navigator().goal().z == was) == waits);
}

TEST_CASE("Units sent to one ferry beacon each take a place beside it, held until they get there, "
          "and wait where their walks end",
          "[order-switch]") {
    World w;
    const Unit& beacon = *w.make("beacon", 60.5f, 60.5f);
    Unit& a = *w.make("helper", 40.5f, 60.5f);
    Unit& b = *w.make("helper", 40.5f, 66.5f);
    for (Unit* u : {&a, &b}) {
        w.issue(*u, CommandType::WaitForFerry, 60.5f, 60.5f, true, beacon.entity_id());
    }
    w.sim.tick();
    const osc::sim::Vector3 place_a = a.navigator().goal();
    const osc::sim::Vector3 place_b = b.navigator().goal();
    INFO(place_a.x << "," << place_a.z << " and " << place_b.x << "," << place_b.z);
    CHECK((place_a.x != place_b.x || place_a.z != place_b.z));
    const std::array<std::pair<Unit*, osc::sim::Vector3>, 2> sent{{{&a, place_a}, {&b, place_b}}};
    for (const auto& [u, place] : sent) {
        const f32 off = std::hypot(place.x - 60.5f, place.z - 60.5f);
        CHECK(off > 1.0f);
        CHECK(off < 6.0f);
    }
    const auto waits = [](const Unit& u) {
        return !u.command_queue().empty() && u.command_queue().front().approached;
    };
    bool held = true;
    osc::test::tick_until(
        [&] {
            w.sim.tick();
            for (const auto& [u, place] : sent) {
                const auto& taken = u->order_reservation();
                const bool on_place = taken.held &&
                                      taken.reserved.x0 == static_cast<int>(place.x) &&
                                      taken.reserved.z0 == static_cast<int>(place.z);
                held = held && (waits(*u) ? !taken.held : on_place && u->navigator().busy());
            }
        },
        "both wait for a ferry", 400, [&] { return waits(a) && waits(b); });
    CHECK(held);
    for (const auto& [u, place] : sent) {
        CHECK_FALSE(u->navigator().busy());
        CHECK(std::hypot(u->position().x - place.x, u->position().z - place.z) < 1.0f);
    }
}

TEST_CASE("A launch walks to the nearest free place to its target, or to where it backs off",
          "[order-switch][launch]") {
    const bool too_close = GENERATE(false, true);
    CAPTURE(too_close);
    World w;
    Unit& b = *w.make("helper", 40.5f, 60.5f);
    osc::sim::Weapon& gun = World::arm(b);
    gun.manual_fire = true;
    gun.counted_projectile = true;
    gun.min_range = 10.0f;
    // Backing off from 45.5 it would go to 45.5 - 11
    const f32 x = too_close ? 34.5f : 90.5f;
    w.make("pgen", x + 0.5f, 60.0f, 2);
    w.issue(b, CommandType::Tactical, too_close ? 45.5f : x, 60.5f, true);
    w.sim.tick();
    // PrepareMove's ring is twice the footprint's side out: the place on it nearest the unit
    CHECK(b.navigator().goal().x == (too_close ? x + 2.0f : x - 2.0f));
    CHECK(b.navigator().goal().z == 60.5f);
}
