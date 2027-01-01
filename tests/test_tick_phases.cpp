// A tick's phases in Moho's order (faf-re Sim::AdvanceBeat): each army's
// economy and weapons, then every unit's orders, then the Lua threads, then the
// entities, a unit's step in Unit::MotionTick's order.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include "blueprints/blueprint_store.hpp"
#include "core/profiler.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "lua/sim_sync.hpp"
#include "map/heightmap.hpp"
#include "map/intel_grid.hpp"
#include "map/terrain.hpp"
#include "sim/anim_cache.hpp"
#include "sim/bone_data.hpp"
#include "sim/flight_math.hpp"
#include "sim/lua_bytes.hpp"
#include "sim/lua_profile.hpp"
#include "sim/manipulator.hpp"
#include "sim/projectile.hpp"
#include "sim/prop.hpp"
#include "sim/replay.hpp"
#include "sim/sca_parser.hpp"
#include "sim/script_class.hpp"
#include "sim/shield.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/state_io.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "sim/world_snapshot.hpp"
#include "support/target_bones.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using osc::f32;
using osc::sim::CommandType;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::sim::Weapon;
using osc::test::tick_until;

namespace {

struct Phases {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    Phases() {
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 3;
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        std::vector<osc::u16> heights(static_cast<size_t>(257) * 257, 1280);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");
        sim.set_game_setup(game);
        lua_State* L = state.raw();
        for (const char* bp : {
                 "{BlueprintId = 'tank', Categories = {'LAND', 'MOBILE', 'VISIBLETORECON'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1, SizeZ = 1,"
                 " Footprint = {SizeX = 1, SizeZ = 1}, Physics = {MotionType = 'RULEUMT_Land', "
                 "MaxSpeed = 1}}",
                 "{BlueprintId = 'fac', CategoriesHash = {STRUCTURE = true, FACTORY = true},"
                 " Economy = {BuildRate = 20, BuildTime = 100, BuildCostMass = 10,"
                 " BuildCostEnergy = 10, BuildableCategory = {'MOBILE TECH1'}},"
                 " Defense = {MaxHealth = 100}}",
                 "{BlueprintId = 't1', CategoriesHash = {MOBILE = true, TECH1 = true},"
                 " Economy = {BuildTime = 10, BuildCostMass = 1, BuildCostEnergy = 1},"
                 " Defense = {MaxHealth = 10}}",
                 "{BlueprintId = 'ship', Categories = {'NAVAL', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1, SizeZ = 1,"
                 " Footprint = {SizeX = 1, SizeZ = 1}, Physics = {MotionType = 'RULEUMT_Water', "
                 "MaxSpeed = 1}}",
                 "{BlueprintId = 'gen', CategoriesHash = {MOBILE = true, TECH1 = true},"
                 " Economy = {BuildTime = 10, BuildCostMass = 1, BuildCostEnergy = 1,"
                 " ProductionPerSecondEnergy = 5}, Defense = {MaxHealth = 10}}",
                 "{BlueprintId = 'healer', Categories = {'LAND', 'MOBILE'},"
                 " Defense = {MaxHealth = 100, RegenRate = 10}}",
                 "{BlueprintId = 'eng', Categories = {'LAND', 'MOBILE', 'ENGINEER'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1, SizeZ = 1,"
                 " Footprint = {SizeX = 1, SizeZ = 1}, Physics = {MotionType = 'RULEUMT_Land', "
                 "MaxSpeed = 1}, Economy = {BuildableCategory = {'fac'}}}",
                 "{BlueprintId = 'block',"
                 " CategoriesHash = {STRUCTURE = true, VISIBLETORECON = true},"
                 " Footprint = {SizeX = 2, SizeZ = 2}, Physics = {MotionType = 'RULEUMT_None'},"
                 " Defense = {MaxHealth = 100}}",
                 "{BlueprintId = 'medic', Categories = {'LAND', 'MOBILE'},"
                 " Defense = {MaxHealth = 100}, SizeX = 1, SizeZ = 1,"
                 " Footprint = {SizeX = 1, SizeZ = 1}, Physics = {MotionType = 'RULEUMT_Land', "
                 "MaxSpeed = 1},"
                 " Economy = {BuildTime = 10, BuildCostMass = 1, BuildCostEnergy = 1}}",
             }) {
            REQUIRE(state.do_string(std::string("return ") + bp).ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        }
        store.expose_to_lua(L);
        REQUIRE(run("Plain = setmetatable({}, {__index = moho.unit_methods})"
                    " Plain.__index = Plain"
                    " function Plain:CheckBuildRestriction(bp)"
                    " return self:CanBuild(bp.BlueprintId) end"
                    " function WaitTicks(n) coroutine.yield(n) end"
                    " EM = moho.entity_methods PM = moho.projectile_methods"));
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        for (const char* id :
             {"tank", "fac", "t1", "ship", "gen", "healer", "eng", "block", "medic"}) {
            lua_pushstring(L, id);
            lua_getglobal(L, "Plain");
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0);
    }

    bool run(const std::string& code) {
        auto r = state.do_string(code);
        UNSCOPED_INFO((r.ok() ? std::string() : r.error().message));
        return r.ok();
    }

    f32 number(const char* global) {
        lua_State* L = state.raw();
        lua_getglobal(L, global);
        const auto v = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        return v;
    }

    std::string text(const char* global) {
        lua_State* L = state.raw();
        lua_getglobal(L, global);
        std::string v = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
        lua_pop(L, 1);
        return v;
    }

    Unit& make(const char* global, const char* bp, int army, f32 x, f32 z) {
        REQUIRE(run(std::string(global) + " = CreateUnit('" + bp + "', " + std::to_string(army) +
                    ", " + std::to_string(x) + ", 10, " + std::to_string(z) + ")"));
        lua_State* L = state.raw();
        lua_getglobal(L, global);
        lua_pushstring(L, "_c_object");
        lua_rawget(L, -2);
        auto* u = static_cast<Unit*>(lua_touserdata(L, -1));
        lua_settop(L, 0);
        REQUIRE(u);
        return *u;
    }

    void brain(const char* global, int army) {
        lua_State* L = state.raw();
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, sim.get_army(army));
        lua_rawset(L, -3);
        lua_pushvalue(L, -1);
        sim.get_army(army)->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        lua_setglobal(L, global);
        REQUIRE(run(std::string("setmetatable(") + global + ", {__index = moho.aibrain_methods})"));
    }

    Weapon& arm(Unit& u, const char* script) {
        auto gun = std::make_unique<Weapon>();
        gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
        gun->max_range = 30.0f;
        gun->damage = 10.0f;
        gun->target_check_period = 1;
        gun->projectile_bp_id = "/shell";
        gun->projectile_physics = Weapon::ProjectilePhysics{};
        if (script) {
            lua_State* L = state.raw();
            lua_getglobal(L, script);
            gun->lua_table_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            gun->script_class = true;
        }
        u.add_weapon(std::move(gun));
        return *u.weapons().back();
    }

    void projectile_class(const char* bp, const std::string& fields) {
        REQUIRE(run("ProjClass = setmetatable({" + fields +
                    "}, {__index = moho.projectile_methods}) ProjClass.__index = ProjClass"));
        lua_State* L = state.raw();
        lua_pushstring(L, "__osc_proj_script_classes");
        lua_rawget(L, LUA_REGISTRYINDEX);
        if (!lua_istable(L, -1)) {
            lua_pop(L, 1);
            lua_newtable(L);
            lua_pushstring(L, "__osc_proj_script_classes");
            lua_pushvalue(L, -2);
            lua_rawset(L, LUA_REGISTRYINDEX);
        }
        lua_pushstring(L, bp);
        lua_getglobal(L, "ProjClass");
        lua_rawset(L, -3);
        lua_settop(L, 0);
    }

    void drop_shell() {
        REQUIRE(run("ForkThread(function()"
                    "   local shot = EM.CreateProjectile(shooter, '/shell', 0, 5, 0)"
                    "   PM.SetBallisticAcceleration(shot, 0)"
                    "   PM.SetVelocity(shot, 0, -35, 0)"
                    " end)"));
    }

    void fire_at_rival(Unit& rival) {
        osc::sim::CollisionShape box;
        box.type = osc::sim::CollisionShapeType::BOX;
        box.cy = 1.0f;
        box.sx = 1.0f;
        box.sy = 1.0f;
        box.sz = 1.0f;
        rival.set_collision_shape(box);
        REQUIRE(run("checked = 0 Plain.OnCollisionCheck = function(self, other)"
                    "   checked = GetGameTick() return true"
                    " end"));
        projectile_class("/shell", "OnImpact = function(self, kind, other)"
                                   "   hit = GetGameTick()"
                                   "   hit_x = EM.GetPosition(self)[1]"
                                   "   Damage(self, other, 10, 'Normal')"
                                   "   EM.Destroy(self)"
                                   " end");
        REQUIRE(run("hit = 0 hit_x = 0 seen = 0 seen_x = 0 ForkThread(function()"
                    "   shot = EM.CreateProjectile(shooter, '/shell', 0, 1, 0)"
                    "   PM.SetBallisticAcceleration(shot, 0)"
                    "   PM.SetVelocity(shot, 35, 0, 0)"
                    "   while not EM.BeenDestroyed(shot) do"
                    "     seen = GetGameTick() seen_x = EM.GetPosition(shot)[1]"
                    "     WaitTicks(1)"
                    "   end"
                    " end)"));
    }

    static void drive_east(Unit& u) {
        u.add_command_cap("RULEUCC_Move");
        u.set_max_speed(5.0f);
        u.set_orientation(osc::sim::euler_to_quat(1.5707964f, 0.0f, 0.0f));
        Unit::Drive drive;
        drive.max_accel = 50.0f;
        u.set_drive(drive);
        UnitCommand move;
        move.type = CommandType::Move;
        move.target_pos = {u.position().x + 30.0f, 10.0f, u.position().z};
        u.push_command(move, false);
    }

    void add_animation(const char* path) {
        osc::sim::SCAData sca;
        sca.num_frames = 2;
        sca.num_bones = 1;
        sca.duration = 1.0f;
        sca.bone_names.push_back("root");
        sca.parent_indices.push_back(-1);
        const osc::sim::Quaternion identity{0, 0, 0, 1};
        sca.frames.push_back({0.0f, {{{0, 0, 0}, identity}}});
        sca.frames.push_back({1.0f, {{{1, 0, 0}, identity}}});
        if (!sim.anim_cache()) {
            sim.set_anim_cache(std::make_unique<osc::sim::AnimCache>(nullptr));
        }
        sim.anim_cache()->inject(path, std::move(sca));
    }
};

} // namespace

TEST_CASE("A unit's weapon takes its attack order's target on the tick after the order runs",
          "[tick-phases]") {
    Phases w;
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    const Unit& rival = w.make("rival", "tank", 2, 115.0f, 100.0f);
    REQUIRE(w.run(
        "heard = {} gun = {OnGotTarget = function() table.insert(heard, GetGameTick()) end}"));
    Weapon& gun = w.arm(tank, "gun");
    gun.target_check_clock = 1000000;
    w.sim.tick();
    REQUIRE_FALSE(gun.target_entity_id);

    UnitCommand attack;
    attack.type = CommandType::Attack;
    attack.target_id = rival.entity_id();
    w.sim.route_command({tank.entity_id()}, attack, true);
    const osc::u32 issued = w.sim.tick_count() + 1;
    w.sim.tick();
    REQUIRE_FALSE(tank.command_queue().empty());
    CHECK_FALSE(gun.target_entity_id);
    CHECK(w.run("assert(table.getn(heard) == 0)"));
    w.sim.tick();
    CHECK(gun.target_entity_id == rival.entity_id());
    CHECK(
        w.run("assert(table.getn(heard) == 1 and heard[1] == " + std::to_string(issued + 1) + ")"));
}

TEST_CASE("A weapon that needs prep hears its attack order's target as the order runs",
          "[tick-phases]") {
    // Moho's CAiAttackerImpl::SetDesiredTarget: handed the order's target, a weapon whose
    // blueprint says NeedPrep is told OnGotTarget at once (UnitWeapon::NotifyOnGotTarget), so
    // its script readies it before it takes the target; it takes it on the next tick, as any
    // weapon does, and hears OnGotTarget again.
    Phases w;
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    const Unit& rival = w.make("rival", "tank", 2, 115.0f, 100.0f);
    REQUIRE(w.run(
        "heard = {} gun = {OnGotTarget = function() table.insert(heard, GetGameTick()) end}"));
    Weapon& gun = w.arm(tank, "gun");
    gun.need_prep = true;
    gun.target_check_clock = 1000000;
    w.sim.tick();

    UnitCommand attack;
    attack.type = CommandType::Attack;
    attack.target_id = rival.entity_id();
    w.sim.route_command({tank.entity_id()}, attack, true);
    const osc::u32 issued = w.sim.tick_count() + 1;
    w.sim.tick();
    CHECK_FALSE(gun.target_entity_id);
    CHECK(w.run("assert(table.getn(heard) == 1 and heard[1] == " + std::to_string(issued) + ")"));
    w.sim.tick();
    CHECK(gun.target_entity_id == rival.entity_id());
    CHECK(
        w.run("assert(table.getn(heard) == 2 and heard[2] == " + std::to_string(issued + 1) + ")"));
}

TEST_CASE("A weapon doesn't shoot a target in the tick it picks it", "[tick-phases]") {
    Phases w;
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    Weapon& gun = w.arm(tank, nullptr);
    w.sim.tick();
    w.sim.tick();
    const Unit& rival = w.make("rival", "tank", 2, 115.0f, 100.0f);
    w.sim.tick();
    REQUIRE(gun.target_entity_id == rival.entity_id());
    CHECK(gun.shots_at_target == 0);
    CHECK(gun.fire_clock == 0);
    w.sim.tick();
    CHECK(gun.shots_at_target == 1);
    CHECK(gun.fire_clock == gun.fire_period());
}

TEST_CASE("A projectile made by the thread OnFire forks is made and moves in the OnFire tick",
          "[tick-phases]") {
    Phases w;
    Unit& shooter = w.make("shooter", "tank", 1, 100.0f, 100.0f);
    w.make("rival", "tank", 2, 115.0f, 100.0f);
    REQUIRE(w.run(R"(
        fired = 0 made = 0 made_x = 0
        gun = {OnFire = function()
            fired = GetGameTick()
            ForkThread(function()
                local shot = moho.entity_methods.CreateProjectile(shooter, '/shell', 0, 1, 0)
                moho.projectile_methods.SetVelocity(shot, 10, 0, 0)
                made = GetGameTick()
                made_x = moho.entity_methods.GetPosition(shot)[1]
            end)
        end})"));
    w.arm(shooter, "gun");
    tick_until([&] { w.sim.tick(); }, "the gun fires", 10, [&] { return w.number("fired") != 0; });
    CHECK(w.number("made") == w.number("fired"));
    const osc::sim::Projectile* shot = nullptr;
    w.sim.entity_registry().for_each([&](osc::sim::Entity& e) {
        if (e.is_projectile()) {
            shot = static_cast<const osc::sim::Projectile*>(&e);
        }
    });
    REQUIRE(shot);
    CHECK(shot->position().x > w.number("made_x"));
}

TEST_CASE("Army 0's weapons fire before army 1's, whichever unit was made first", "[tick-phases]") {
    const bool rival_first = GENERATE(false, true);
    CAPTURE(rival_first);
    Phases w;
    REQUIRE(w.run("order = ''"
                  " gun1 = {OnFire = function() order = order .. '1' end}"
                  " gun2 = {OnFire = function() order = order .. '2' end}"));
    Unit* first = nullptr;
    Unit* second = nullptr;
    if (rival_first) {
        second = &w.make("b", "tank", 2, 110.0f, 100.0f);
        first = &w.make("a", "tank", 1, 100.0f, 100.0f);
    } else {
        first = &w.make("a", "tank", 1, 100.0f, 100.0f);
        second = &w.make("b", "tank", 2, 110.0f, 100.0f);
    }
    w.arm(*first, "gun1");
    w.arm(*second, "gun2");
    tick_until([&] { w.sim.tick(); }, "the guns fire", 10,
               [&] { return !w.text("order").empty(); });
    CHECK(w.text("order") == "12");
}

TEST_CASE("An IssueMove from a Lua thread runs at the next tick's orders", "[tick-phases]") {
    Phases w;
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    tank.add_command_cap("RULEUCC_Move");
    tank.set_max_speed(5.0f);
    tank.set_orientation(osc::sim::euler_to_quat(1.5707964f, 0.0f, 0.0f));
    Unit::Drive drive;
    drive.max_accel = 50.0f;
    tank.set_drive(drive);
    REQUIRE(w.run("ForkThread(function() IssueMove({tank}, {130, 10, 100}) end)"));
    const f32 x = tank.position().x;
    w.sim.tick();
    REQUIRE(tank.command_queue().size() == 1);
    CHECK_FALSE(tank.command_queue().front().begun);
    CHECK(tank.position().x == x);
    w.sim.tick();
    REQUIRE(tank.command_queue().size() == 1);
    CHECK(tank.command_queue().front().begun);
    CHECK(tank.position().x > x);
}

// faf-re cfunc_IssuePauseL; IAiCommandDispatchImpl's UNITCOMMAND_Pause.
TEST_CASE("An IssuePause from a Lua thread toggles its unit's pause at the next tick's orders",
          "[tick-phases][commands]") {
    Phases w;
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    tank.add_command_cap("RULEUCC_Pause");
    REQUIRE(
        w.run("heard = ''"
              " function tank:OnPaused() heard = heard .. 'paused ' .. GetGameTick() .. ' ' end"
              " function tank:OnUnpaused() heard = heard .. 'unpaused ' .. GetGameTick() .. ' ' end"
              " ForkThread(function() IssuePause({tank}) end)"));
    w.sim.tick();
    REQUIRE(tank.command_queue().size() == 1);
    CHECK(tank.command_queue().front().type == CommandType::Pause);
    CHECK_FALSE(tank.is_paused());
    CHECK(w.text("heard").empty());
    w.sim.tick();
    CHECK(tank.is_paused());
    CHECK(tank.command_queue().empty());
    const std::string first = std::to_string(w.sim.tick_count());
    CHECK(w.text("heard") == "paused " + first + " ");
    // Each toggles as it comes up; the order makes no task, so the next one
    // runs in the same tick
    REQUIRE(w.run("IssuePause({tank}) IssuePause({tank})"));
    REQUIRE(tank.command_queue().size() == 2);
    w.sim.tick();
    const std::string next = std::to_string(w.sim.tick_count());
    CHECK(tank.is_paused());
    CHECK(tank.command_queue().empty());
    CHECK(w.text("heard") == "paused " + first + " unpaused " + next + " paused " + next + " ");
}

namespace {

constexpr const char* kKillable = R"(
    deaths = {}
    canKill = true
    function Plain:CheckCanBeKilled(other) return canKill and other == self end
    function Plain:SetDead()
        table.insert(deaths, 'SetDead ' .. table.getn(self:GetCommandQueue()))
    end
    function Plain:OnKilled(instigator, type, overkill)
        local by = instigator == self and 'itself' or tostring(instigator)
        table.insert(deaths, 'OnKilled ' .. table.getn(self:GetCommandQueue()) .. ' by ' .. by ..
                             ' ' .. type .. ' ' .. overkill .. ' at ' .. GetGameTick())
    end
    function died() all = table.concat(deaths, ', ') end)";

std::string deaths(Phases& w) {
    REQUIRE(w.run("died()"));
    return w.text("all");
}

} // namespace

TEST_CASE("IssueKillSelf's order kills its unit as it heads the queue",
          "[tick-phases][commands][killself]") {
    Phases w;
    REQUIRE(w.run(kKillable));
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    REQUIRE(w.run("IssueKillSelf({tank})"));
    CHECK(deaths(w).empty());
    REQUIRE(tank.command_queue().size() == 1);
    CHECK(tank.command_queue().front().type == CommandType::KillSelf);
    w.sim.tick();
    CHECK(tank.is_dying());
    CHECK(tank.command_queue().empty());
    CHECK(deaths(w) ==
          "SetDead 1, OnKilled 0 by itself Damage 0 at " + std::to_string(w.sim.tick_count()));
}

TEST_CASE("A KillSelf waits behind its unit's orders", "[tick-phases][commands][killself]") {
    Phases w;
    REQUIRE(w.run(kKillable));
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    Phases::drive_east(tank);
    REQUIRE(w.run("IssueKillSelf({tank})"));
    REQUIRE(tank.command_queue().size() == 2);
    CHECK(tank.command_queue().back().type == CommandType::KillSelf);
    for (int i = 0; i < 5; ++i) {
        w.sim.tick();
    }
    CHECK_FALSE(tank.is_dying());
    CHECK(tank.command_queue().size() == 2);
    tick_until([&] { w.sim.tick(); }, "the tank's move ends and it dies", 300,
               [&] { return tank.is_dying(); });
    CHECK(tank.command_queue().empty());
}

TEST_CASE("A unit takes a KillSelf once finished, if its script's CheckCanBeKilled agrees",
          "[tick-phases][commands][killself]") {
    Phases w;
    REQUIRE(w.run(kKillable));
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    Unit& unfinished = w.make("unfinished", "tank", 1, 110.0f, 100.0f);
    unfinished.set_is_being_built(true);
    REQUIRE(w.run("canKill = false IssueKillSelf({tank, unfinished})"));
    CHECK(tank.command_queue().empty());
    CHECK(unfinished.command_queue().empty());
    REQUIRE(w.run("canKill = true IssueKillSelf({tank, unfinished})"));
    CHECK(tank.command_queue().size() == 1);
    CHECK(unfinished.command_queue().empty());
    w.sim.tick();
    CHECK(tank.is_dying());
    CHECK_FALSE(unfinished.is_dying());
}

TEST_CASE("A KillSelf whose unit may no longer be killed goes, and the next order starts",
          "[tick-phases][commands][killself]") {
    Phases w;
    REQUIRE(w.run(kKillable));
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    tank.add_command_cap("RULEUCC_Pause");
    REQUIRE(w.run("IssueKillSelf({tank}) IssuePause({tank}) canKill = false"));
    REQUIRE(tank.command_queue().size() == 2);
    w.sim.tick();
    CHECK(deaths(w).empty());
    CHECK_FALSE(tank.is_dying());
    CHECK(tank.command_queue().empty());
    CHECK(tank.is_paused());
}

TEST_CASE("A KillSelf ends the order step of a unit its script destroys at once",
          "[tick-phases][commands][killself]") {
    Phases w;
    REQUIRE(w.run(kKillable));
    const bool scripted = GENERATE(true, false);
    CAPTURE(scripted);
    REQUIRE(w.run(scripted ? "function Plain:OnKilled() self:Destroy() IssuePause({self}) end"
                           : "Plain.OnKilled = nil"));
    const osc::sim::EntityId id = w.make("tank", "tank", 1, 100.0f, 100.0f).entity_id();
    REQUIRE(w.run("IssueKillSelf({tank}) IssuePause({tank})"));
    w.sim.tick();
    w.sim.tick();
    const osc::sim::Entity* gone = w.sim.entity_registry().find(id);
    CHECK((!gone || gone->destroyed()));
}

TEST_CASE("IssueKillSelf takes its units and nothing more", "[tick-phases][commands][killself]") {
    Phases w;
    REQUIRE(w.run(kKillable));
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    CHECK_FALSE(w.state.do_string("IssueKillSelf()"));
    CHECK_FALSE(w.state.do_string("IssueKillSelf({tank}, true)"));
    CHECK_FALSE(w.state.do_string("IssueKillSelf(tank, nil)"));
    CHECK(tank.command_queue().empty());
    w.sim.tick();
    CHECK(deaths(w).empty());
    REQUIRE(w.run("IssueKillSelf({tank})"));
    CHECK(tank.command_queue().size() == 1);
}

TEST_CASE("A replay's KillSelf kills its units in its beat",
          "[tick-phases][commands][killself][replay]") {
    Phases w;
    REQUIRE(w.run(kKillable));
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    Unit& other = w.make("other", "tank", 1, 110.0f, 100.0f);
    osc::sim::Replay replay;
    osc::sim::ScheduledCommand kill;
    kill.exec_beat = 3;
    kill.clear_existing = true;
    kill.command.type = CommandType::KillSelf;
    kill.unit_ids = {tank.entity_id()};
    replay.commands.push_back(kill);
    osc::sim::Replay read;
    REQUIRE(osc::sim::Replay::deserialize(replay.serialize(), read));
    REQUIRE(read.commands.size() == 1);
    CHECK(static_cast<int>(read.commands[0].command.type) == 87);
    w.sim.queue_replay(read);
    w.sim.tick();
    w.sim.tick();
    CHECK_FALSE(tank.is_dying());
    w.sim.tick();
    CHECK(tank.is_dying());
    CHECK_FALSE(other.is_dying());
}

TEST_CASE("An IssuePause waits behind its unit's orders", "[tick-phases][commands]") {
    Phases w;
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    tank.add_command_cap("RULEUCC_Pause");
    Phases::drive_east(tank);
    REQUIRE(w.run("IssuePause({tank})"));
    REQUIRE(tank.command_queue().size() == 2);
    CHECK(tank.command_queue().back().type == CommandType::Pause);
    for (int i = 0; i < 5; ++i) {
        w.sim.tick();
    }
    CHECK_FALSE(tank.is_paused());
    REQUIRE(tank.command_queue().size() == 2);
    CHECK(tank.command_queue().front().type == CommandType::Move);
    tick_until([&] { w.sim.tick(); }, "the tank's move ends and it pauses", 300,
               [&] { return tank.is_paused(); });
    CHECK(tank.command_queue().empty());
    CHECK(tank.position().x > 125.0f);
}

namespace {

std::vector<std::string> words(const std::string& text) {
    std::istringstream in(text);
    std::vector<std::string> out;
    for (std::string word; in >> word;) {
        out.push_back(word);
    }
    return out;
}

const char* const kNotePause =
    "heard = ''"
    " function Plain:OnPaused()"
    "   heard = heard .. (self == mover and 'M' or 'S') .. GetGameTick() .. ' '"
    "   if self == stayer and stop then stop() end"
    " end"
    " Plain.OnUnpaused = Plain.OnPaused";

} // namespace

// CUnitMoveTask takes its unit's order thread off stage B; the navigator's event puts it back
// at the end (CTaskThread::Unstage).
TEST_CASE("A unit whose move ends runs its orders after the units that didn't move",
          "[tick-phases][commands]") {
    Phases w;
    Unit& mover = w.make("mover", "tank", 1, 100.0f, 100.0f);
    Unit& stayer = w.make("stayer", "tank", 1, 100.0f, 120.0f);
    mover.add_command_cap("RULEUCC_Pause");
    stayer.add_command_cap("RULEUCC_Pause");
    Phases::drive_east(mover);
    REQUIRE(
        w.run(std::string(kNotePause) +
              " IssuePause({mover})"
              " ForkThread(function() while true do IssuePause({stayer}) WaitTicks(1) end end)"));
    tick_until([&] { w.sim.tick(); }, "the mover's move ends and it pauses", 300,
               [&] { return mover.is_paused(); });
    const auto heard = words(w.text("heard"));
    REQUIRE(heard.size() >= 2);
    const std::string& paused = heard.back();
    REQUIRE(paused[0] == 'M');
    CHECK(heard[heard.size() - 2] == "S" + paused.substr(1));
}

TEST_CASE("A walking unit another unit's order stops runs its orders again at the end of the pass",
          "[tick-phases][commands]") {
    const bool clears = GENERATE(true, false);
    Phases w;
    Unit& mover = w.make("mover", "tank", 1, 100.0f, 100.0f);
    Unit& stayer = w.make("stayer", "tank", 1, 100.0f, 120.0f);
    mover.add_command_cap("RULEUCC_Pause");
    stayer.add_command_cap("RULEUCC_Pause");
    Phases::drive_east(mover);
    REQUIRE(w.run(std::string(kNotePause) +
                  " IssueClearCommands({mover}) IssueMove({mover}, {130, 10, 100})" +
                  (clears ? " function stop() IssueClearCommands({mover}) IssuePause({mover}) end"
                          : " function stop() mover:GetNavigator():AbortMove() end"
                            " IssuePause({mover})") +
                  " IssuePause({stayer})"));
    w.sim.tick();
    w.sim.tick();
    const auto heard = words(w.text("heard"));
    REQUIRE(heard.size() == 2);
    REQUIRE(heard[0][0] == 'S');
    CHECK(heard[1] == "M" + heard[0].substr(1));
}

// A rotator's SetGoal and an animator's SetRate signal its event as they set it
// (CTaskEvent::EventSetSignaled).
TEST_CASE("A thread waiting for a manipulator a thread sets done runs in that pass, last",
          "[tick-phases][threads]") {
    const auto [made, set] =
        GENERATE(std::pair{"CreateRotator(tank, 0, 'y', 90, 0)", "m:SetGoal(0)"},
                 std::pair{"CreateAnimator(tank):PlayAnim('/walk.sca', true)", "m:SetRate(0)"});
    Phases w;
    w.add_animation("/walk.sca");
    w.make("tank", "tank", 1, 100.0f, 100.0f);
    REQUIRE(w.run(std::string("heard = '' m = ") + made +
                  " ForkThread(function()"
                  "   WaitFor(m) heard = heard .. 'W' .. GetGameTick() .. ' '"
                  " end)"
                  " ForkThread(function()"
                  "   WaitTicks(2) " +
                  set +
                  " heard = heard .. 'S' .. GetGameTick() .. ' '"
                  " end)"
                  " ForkThread(function()"
                  "   WaitTicks(2) heard = heard .. 'O' .. GetGameTick() .. ' '"
                  " end)"));
    tick_until([&] { w.sim.tick(); }, "the waiter goes on", 10,
               [&] { return w.text("heard").find('W') != std::string::npos; });
    const auto heard = words(w.text("heard"));
    REQUIRE(heard.size() == 3);
    CHECK(heard[0][0] == 'S');
    CHECK(heard[1] == "O" + heard[0].substr(1));
    CHECK(heard[2] == "W" + heard[0].substr(1));
}

TEST_CASE("A woken thread waits on if its manipulator is no longer done when its turn comes",
          "[tick-phases][threads]") {
    const bool loaded = GENERATE(false, true);
    CAPTURE(loaded);
    Phases a;
    a.make("tank", "tank", 1, 100.0f, 100.0f);
    REQUIRE(a.run("heard = '' m = CreateRotator(tank, 0, 'y', 90, 0)"
                  " ForkThread(function()"
                  "   WaitFor(m) heard = heard .. 'W' .. GetGameTick() .. ' '"
                  " end)"));
    a.sim.tick();
    a.sim.tick();
    std::unique_ptr<Phases> b;
    if (loaded) {
        std::vector<osc::u8> snapshot;
        lua_settop(a.state.raw(), 0);
        REQUIRE(osc::sim::save_snapshot(a.sim, snapshot).empty());
        b = std::make_unique<Phases>();
        b->make("tank", "tank", 1, 100.0f, 100.0f);
        lua_settop(b->state.raw(), 0);
        const std::string err = osc::sim::load_snapshot(b->sim, snapshot);
        INFO(err);
        REQUIRE(err.empty());
    }
    Phases& w = loaded ? *b : a;
    REQUIRE(w.run("ForkThread(function()"
                  "   m:SetGoal(0) m:SetGoal(90) heard = heard .. 'S' .. GetGameTick() .. ' '"
                  "   WaitTicks(3) m:SetGoal(0) heard = heard .. 'D' .. GetGameTick() .. ' '"
                  " end)"));
    tick_until([&] { w.sim.tick(); }, "the waiter goes on", 10,
               [&] { return w.text("heard").find('W') != std::string::npos; });
    const auto heard = words(w.text("heard"));
    REQUIRE(heard.size() == 3);
    CHECK(heard[0][0] == 'S');
    CHECK(heard[1][0] == 'D');
    CHECK(heard[2] == "W" + heard[1].substr(1));
}

TEST_CASE("A thread waiting for a manipulator of a unit that is destroyed ends with it",
          "[tick-phases][threads]") {
    const bool reached = GENERATE(false, true);
    const bool from_thread = GENERATE(false, true);
    CAPTURE(reached, from_thread);
    Phases w;
    w.make("tank", "tank", 1, 100.0f, 100.0f);
    REQUIRE(w.run("resumed = false weak = setmetatable({}, {__mode = 'v'})"
                  " m = CreateRotator(tank, 0, 'y', 90, 0)"
                  " local held = {} weak[1] = held"
                  " ForkThread(function()"
                  "   WaitFor(m) held.done = true resumed = true"
                  " end)"));
    w.sim.tick();
    w.sim.tick();
    REQUIRE(w.run("assert(not resumed)"));
    REQUIRE(w.sim.thread_manager().active_count() == 1);

    const std::string end = std::string(reached ? "m:SetGoal(0) " : "") + "EM.Destroy(tank)";
    REQUIRE(w.run(from_thread ? "ForkThread(function() " + end + " end)" : end));
    tick_until([&] { w.sim.tick(); }, "the threads end", 3,
               [&] { return w.sim.thread_manager().active_count() == 0; });
    CHECK(w.run(reached ? "assert(resumed)" : "assert(not resumed)"));
    w.sim.tick();
    lua_setgcthreshold(w.state.raw(), 0);
    CHECK(w.run("assert(not weak[1])"));
}

TEST_CASE("Any unit takes an IssuePause; only one with RULEUCC_Pause or RULEUTC_GenericToggle "
          "pauses",
          "[tick-phases][commands]") {
    // Moho's ProcessIssuedUnitCommand lets any unit have the order; Unit::SetPaused does
    // nothing for one without either cap
    const std::string cap = GENERATE("none", "RULEUCC_Pause", "RULEUTC_GenericToggle");
    CAPTURE(cap);
    Phases w;
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    if (cap == "RULEUCC_Pause") {
        tank.add_command_cap(cap);
    } else if (cap == "RULEUTC_GenericToggle") {
        tank.add_toggle_cap(cap);
    }
    REQUIRE(w.run("heard = 0 function tank:OnPaused() heard = heard + 1 end"
                  " IssuePause({tank})"));
    REQUIRE(tank.command_queue().size() == 1);
    CHECK(tank.command_queue().front().type == CommandType::Pause);
    w.sim.tick();
    CHECK(tank.command_queue().empty());
    CHECK(tank.is_paused() == (cap != "none"));
    CHECK(w.number("heard") == (cap != "none" ? 1.0f : 0.0f));
}

TEST_CASE("IssuePause reads its one list of units as Moho's func_GetUnitList does",
          "[lua][commands]") {
    Phases w;
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    tank.add_command_cap("RULEUCC_Pause");
    w.brain("brain", 0);
    // A destroyed unit's handle: its _c_object is null
    lua_State* L = w.state.raw();
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, nullptr);
    lua_rawset(L, -3);
    lua_setglobal(L, "gone");
    const auto error_of = [&](const char* code) {
        auto r = w.state.do_string(code);
        return r.ok() ? std::string() : r.error().message;
    };
    CHECK(error_of("IssuePause()").ends_with("IssuePause\n  expected 1 args, but got 0"));
    CHECK(
        error_of("IssuePause({tank}, true)").ends_with("IssuePause\n  expected 1 args, but got 2"));
    CHECK(error_of("IssuePause(5)")
              .ends_with("Invalid unit set in IssuePause; expected a table but got a number"));
    CHECK(error_of("IssuePause(nil)")
              .ends_with("Invalid unit set in IssuePause; expected a table but got a nil"));
    constexpr const char* kNoObject =
        "Expected a game object. (Did you call with '.' instead of ':'?)";
    CHECK(error_of("IssuePause({tank, 5})").ends_with(kNoObject));
    CHECK(error_of("IssuePause({tank, {}})").ends_with(kNoObject));
    CHECK(error_of("IssuePause({tank, brain})")
              .ends_with("Incorrect type of game object.  (Did you call with '.' instead of "
                         "':'?)"));
    // The list is read whole before any unit is given the order
    CHECK(tank.command_queue().empty());
    // A destroyed unit is left out, and so are the list's other keys
    CHECK(error_of("IssuePause({gone, tank, x = 5})").empty());
    REQUIRE(tank.command_queue().size() == 1);
    CHECK(tank.command_queue().front().type == CommandType::Pause);
    // A unit on its own is a table with no entries: no units
    CHECK(error_of("IssuePause(tank)").empty());
    CHECK(tank.command_queue().size() == 1);
}

TEST_CASE("A thread OnStartBuild forks runs in the tick of OnStartBuild", "[tick-phases]") {
    Phases w;
    Unit& fac = w.make("fac", "fac", 1, 60.0f, 60.0f);
    fac.economy().production_mass = 100.0;
    fac.economy().production_energy = 100.0;
    fac.economy().production_active = true;
    REQUIRE(w.run("started = 0 ran = 0"
                  " function fac:OnStartBuild(u, order)"
                  "   started = GetGameTick()"
                  "   ForkThread(function() ran = GetGameTick() end)"
                  " end"));
    UnitCommand build;
    build.type = CommandType::BuildFactory;
    build.blueprint_id = "t1";
    fac.push_command(build, false);
    tick_until([&] { w.sim.tick(); }, "the factory starts its build", 20,
               [&] { return w.number("started") != 0; });
    CHECK(w.number("ran") == w.number("started"));
}

TEST_CASE("A unit made for a build hears OnStartBeingBuilt on its own layer before its builder's "
          "OnStartBuild, and their threads run in that order",
          "[tick-phases]") {
    const std::string builder_layer = GENERATE(as<std::string>{}, "Land", "Water");
    CAPTURE(builder_layer);
    Phases w;
    Unit& fac = w.make("fac", "fac", 1, 60.0f, 60.0f);
    fac.economy().production_mass = 100.0;
    fac.economy().production_energy = 100.0;
    fac.economy().production_active = true;
    fac.set_layer(builder_layer);
    REQUIRE(w.run("heard = {}"
                  " function fac:OnStartBuild(u, order)"
                  "   table.insert(heard, 'OnStartBuild')"
                  "   ForkThread(function() table.insert(heard, 'its thread') end)"
                  " end"
                  " function Plain:OnStartBeingBuilt(builder, layer)"
                  "   table.insert(heard, 'OnStartBeingBuilt ' .. tostring(builder == fac)"
                  "     .. ' ' .. layer .. '/' .. self:GetCurrentLayer())"
                  "   ForkThread(function() table.insert(heard, 'its own thread') end)"
                  " end"));
    UnitCommand build;
    build.type = CommandType::BuildFactory;
    build.blueprint_id = "t1";
    fac.push_command(build, false);
    tick_until([&] { w.sim.tick(); }, "both threads run", 20,
               [&] { return w.run("n = table.getn(heard)") && w.number("n") >= 4; });
    REQUIRE(w.run("said = table.concat(heard, ', ')"));
    CHECK(w.text("said") ==
          "OnStartBeingBuilt true Land/Land, OnStartBuild, its own thread, its thread");
    CHECK(fac.layer() == builder_layer);
}

TEST_CASE("A unit attached to another starts no order until it is let go", "[tick-phases]") {
    Phases w;
    const Unit& fac = w.make("fac", "fac", 1, 60.0f, 60.0f);
    Unit& tank = w.make("tank", "tank", 1, 60.0f, 60.0f);
    tank.set_max_speed(5.0f);
    tank.set_parent(fac.entity_id(), -1);
    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {90.0f, 10.0f, 60.0f};
    tank.push_command(move, false);
    w.sim.tick();
    REQUIRE(tank.command_queue().size() == 1);
    CHECK_FALSE(tank.command_queue().front().begun);
    tank.clear_parent();
    w.sim.tick();
    REQUIRE(tank.command_queue().size() == 1);
    CHECK(tank.command_queue().front().begun);
}

TEST_CASE("An attached unit that moves starts no order; an attached structure starts its build",
          "[tick-phases]") {
    const bool mobile = GENERATE(false, true);
    const bool attached = GENERATE(false, true);
    Phases w;
    w.make("host", "tank", 1, 100.0f, 100.0f);
    Unit& rider = w.make("rider", mobile ? "tank" : "fac", 1, 60.0f, 60.0f);
    rider.economy().production_mass = 100.0;
    rider.economy().production_energy = 100.0;
    rider.economy().production_active = true;
    REQUIRE(w.run("started = 0 function rider:OnStartBuild(u, order) started = GetGameTick() end"));
    if (attached) {
        REQUIRE(w.run("EM.AttachTo(rider, host, -1)"));
    }
    REQUIRE(w.run("state = tostring(rider:IsUnitState('Attached'))"));
    CHECK(w.text("state") == (mobile && attached ? "true" : "false"));
    UnitCommand order;
    if (mobile) {
        rider.set_max_speed(5.0f);
        order.type = CommandType::Move;
        order.target_pos = {90.0f, 10.0f, 60.0f};
    } else {
        order.type = CommandType::BuildFactory;
        order.blueprint_id = "t1";
    }
    rider.push_command(order, false);
    const auto started = [&] {
        if (mobile) {
            return !rider.command_queue().empty() && rider.command_queue().front().begun;
        }
        return w.number("started") > 0;
    };
    for (int t = 0; t < 3; ++t) {
        w.sim.tick();
    }
    CHECK(started() == !(mobile && attached));
    if (attached) {
        REQUIRE(w.run("EM.DetachFrom(rider) state = tostring(rider:IsUnitState('Attached'))"));
        CHECK(w.text("state") == "false");
        w.sim.tick();
        CHECK(started());
    }
}

namespace {

osc::u32 seabed_tick(f32 stun_seconds, osc::u32 stun_tick, osc::u32* stunned_in,
                     std::vector<f32>* xs = nullptr) {
    Phases w;
    std::vector<osc::u16> heights(static_cast<size_t>(257) * 257);
    for (size_t z = 0; z <= 256; ++z) {
        for (size_t x = 0; x <= 256; ++x) {
            const f32 ground = 10.0f + (128.0f - static_cast<f32>(x)) * 0.05f;
            heights[z * 257 + x] = static_cast<osc::u16>(ground * 128.0f);
        }
    }
    osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
    w.sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 10.7f, true));
    w.sim.build_pathfinding_grid();
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    tank.set_motion_type("RULEUMT_Amphibious");
    Phases::drive_east(tank);
    REQUIRE(w.run("stunned = 0"));
    tick_until(
        [&] {
            if (stun_seconds > 0 && w.sim.tick_count() + 1 == stun_tick) {
                REQUIRE(w.run("ForkThread(function() tank:SetStunned(" +
                              std::to_string(stun_seconds) + ") stunned = GetGameTick() end)"));
            }
            w.sim.tick();
            if (xs) {
                xs->resize(w.sim.tick_count() + 1);
                (*xs)[w.sim.tick_count()] = tank.position().x;
            }
        },
        "the tank reaches the seabed", 100, [&] { return tank.layer() == "Seabed"; });
    *stunned_in = static_cast<osc::u32>(w.number("stunned"));
    return w.sim.tick_count();
}

} // namespace

TEST_CASE("A stun a Lua thread sets is counted down before that tick's motion step",
          "[tick-phases]") {
    osc::u32 none = 0;
    const osc::u32 shore = seabed_tick(0.0f, 0, &none);
    REQUIRE(shore > 2);
    const osc::u32 ticks = GENERATE(1u, 10u);
    CAPTURE(ticks);
    osc::u32 stunned = 0;
    std::vector<f32> xs;
    const osc::u32 entered = seabed_tick(static_cast<f32>(ticks) / 10.0f, shore, &stunned, &xs);
    REQUIRE(stunned == shore);
    if (ticks == 1) {
        CHECK(entered == stunned);
        CHECK(xs[stunned] != xs[stunned - 1]);
    } else {
        for (osc::u32 t = stunned; t < stunned + ticks - 1; ++t) {
            CHECK(xs[t] == xs[stunned - 1]);
        }
        CHECK(entered > stunned + ticks - 1);
    }
}

TEST_CASE("A ship its step finds on land is hurt in that step", "[tick-phases]") {
    Phases w;
    Unit& ship = w.make("ship", "ship", 1, 100.0f, 100.0f);
    REQUIRE(ship.layer() == "Water");
    w.sim.tick();
    REQUIRE(ship.health() == 100.0f);
    ship.set_velocity({5.0f, 0.0f, 0.0f});
    w.sim.tick();
    REQUIRE(ship.layer() == "Land");
    CHECK(ship.health() == Catch::Approx(99.0f));
}

TEST_CASE("An animator a motion event sets going plays in that tick's pose", "[tick-phases]") {
    Phases w;
    w.add_animation("/walk.sca");
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    REQUIRE(w.run("walk = CreateAnimator(tank):PlayAnim('/walk.sca', true):SetRate(0) started = 0"
                  " function tank:OnMotionHorzEventChange(new, old)"
                  "   if old == 'Stopped' then started = GetGameTick() walk:SetRate(1) end"
                  " end"));
    Phases::drive_east(tank);
    tick_until([&] { w.sim.tick(); }, "the tank starts moving", 20,
               [&] { return w.number("started") != 0; });
    REQUIRE(w.number("started") == static_cast<f32>(w.sim.tick_count()));
    REQUIRE(w.run("played = walk:GetAnimationFraction()"));
    CHECK(w.number("played") == Catch::Approx(0.1f));
}

TEST_CASE("A walk goes by the step of its own tick and the turn of the one before",
          "[tick-phases]") {
    Phases w;
    w.add_animation("/walk.sca");
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    REQUIRE(w.run("walk = CreateAnimator(tank, true):PlayAnim('/walk.sca', true)"));
    Phases::drive_east(tank);
    const auto same = [](const osc::sim::Quaternion& a, const osc::sim::Quaternion& b) {
        return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w;
    };
    f32 played = 0.0f;
    f32 fastest = 0.0f;
    for (int tick = 0; tick < 12 && played < 0.9f; ++tick) {
        CAPTURE(tick);
        const bool turned = !same(tank.orientation(), tank.last_orientation());
        w.sim.tick();
        const osc::sim::Vector3& v = tank.tick_velocity();
        const f32 step = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
        fastest = std::max(fastest, step);
        const f32 scale = step * 10.0f / tank.max_speed();
        played += 0.1f * (turned ? std::max(scale, 0.25f) : scale);
        REQUIRE(w.run("played = walk:GetAnimationFraction()"));
        CHECK(w.number("played") == Catch::Approx(std::fmod(played, 1.0f)).margin(1e-5));
    }
    CHECK(fastest > 0.0f);
}

TEST_CASE("An animator a silo's OnSiloBuildStart sets going plays in that tick's pose",
          "[tick-phases]") {
    Phases w;
    w.add_animation("/hatch.sca");
    Unit& silo = w.make("silo", "tank", 1, 100.0f, 100.0f);
    REQUIRE(w.run("__blueprints['/nuke'] = {Economy = {BuildTime = 100, BuildCostEnergy = 1,"
                  " BuildCostMass = 1}}"
                  " hatch = CreateAnimator(silo):PlayAnim('/hatch.sca'):SetRate(0) started = 0"
                  " function silo:OnSiloBuildStart(weapon) started = GetGameTick() hatch:SetRate(1)"
                  " end"));
    Weapon& launcher = w.arm(silo, nullptr);
    launcher.counted_projectile = true;
    launcher.nuke_weapon = true;
    launcher.max_projectile_storage = 1;
    launcher.projectile_bp_id = "/nuke";
    silo.set_build_rate(10.0f);
    silo.order_silo_build(true);
    tick_until([&] { w.sim.tick(); }, "the silo starts its build", 10,
               [&] { return w.number("started") != 0; });
    REQUIRE(w.number("started") == static_cast<f32>(w.sim.tick_count()));
    REQUIRE(w.run("played = hatch:GetAnimationFraction()"));
    CHECK(w.number("played") == Catch::Approx(0.1f));
}

TEST_CASE("A stats trigger that holds from the start fires on tick 11, in its army's turn",
          "[tick-phases]") {
    Phases w;
    w.brain("brain", 0);
    REQUIRE(w.run("fired = 0 forked = 0"
                  " function brain:OnStatsTrigger(name)"
                  "   fired = GetGameTick()"
                  "   ForkThread(function() forked = GetGameTick() end)"
                  " end"));
    w.sim.get_army(0)->make_stat("Economy_Ratio_Mass");
    w.sim.get_army(0)->add_stat_trigger(
        {"Economy_Ratio_Mass", "Low", "LessThan", 0.1, std::nullopt});
    for (int t = 0; t < 15; ++t) {
        w.sim.tick();
    }
    CHECK(w.number("fired") == 11.0f);
    CHECK(w.number("forked") == 11.0f);
}

TEST_CASE("The unit-cap stats are counted after their army's triggers", "[tick-phases]") {
    Phases w;
    w.brain("brain", 0);
    REQUIRE(
        w.run("fired = 0 made = 0 function brain:OnStatsTrigger(name) fired = GetGameTick() end"));
    for (int t = 0; t < 12; ++t) {
        w.sim.tick();
    }
    const double before = w.sim.get_army(0)->get_stat("UnitCap_Current");
    w.sim.get_army(0)->add_stat_trigger(
        {"UnitCap_Current", "More", "GreaterThan", before, std::nullopt});
    REQUIRE(
        w.run("ForkThread(function() made = GetGameTick() CreateUnit('tank', 1, 50, 10, 50) end)"));
    for (int t = 0; t < 5; ++t) {
        w.sim.tick();
    }
    REQUIRE(w.number("made") > 0);
    CHECK(w.number("fired") == w.number("made") + 2);
}

TEST_CASE("Consumption a Lua thread turns on is paid at the next tick's economy and worked the "
          "tick after",
          "[tick-phases]") {
    Phases w;
    osc::sim::ArmyBrain& army = *w.sim.get_army(0);
    army.set_extra_storage(0.0, 1000.0);
    army.set_stored_resources(0.0, 500.0);
    Unit& eng = w.make("eng", "tank", 1, 100.0f, 100.0f);
    eng.economy().consumption_energy = 10.0;
    w.sim.tick();
    REQUIRE(army.economy().energy.stored == 500.0);
    REQUIRE(w.run(
        "consumed = {} ForkThread(function()"
        "   eng:SetConsumptionActive(true)"
        "   while true do WaitTicks(1) consumed[GetGameTick()] = eng:GetResourceConsumed() end"
        " end)"));
    w.sim.tick();
    const auto asked = static_cast<int>(w.sim.tick_count());
    CHECK(army.economy().energy.stored == 500.0);
    w.sim.tick();
    CHECK(army.economy().energy.stored == Catch::Approx(499.0));
    w.sim.tick();
    REQUIRE(w.run("next = consumed[" + std::to_string(asked + 1) + "] after = consumed[" +
                  std::to_string(asked + 2) + "]"));
    CHECK(w.number("next") == 0.0f);
    CHECK(w.number("after") == 1.0f);
}

TEST_CASE("A unit finished in a tick's orders is in its army's income from the next tick",
          "[tick-phases]") {
    Phases w;
    w.brain("brain", 0);
    Unit& fac = w.make("fac", "fac", 1, 60.0f, 60.0f);
    fac.economy().production_mass = 100.0;
    fac.economy().production_energy = 100.0;
    fac.economy().production_active = true;
    fac.economy().natural_producer = true;
    REQUIRE(w.run(
        "done = 0 income = {}"
        " function Plain:OnStopBeingBuilt() done = GetGameTick() end"
        " ForkThread(function()"
        "   while true do income[GetGameTick()] = brain:GetEconomyIncome('ENERGY') WaitTicks(1) end"
        " end)"));
    UnitCommand build;
    build.type = CommandType::BuildFactory;
    build.blueprint_id = "gen";
    fac.push_command(build, false);
    tick_until([&] { w.sim.tick(); }, "the generator is built", 60,
               [&] { return w.number("done") != 0; });
    const auto done = static_cast<int>(w.number("done"));
    CHECK(w.sim.get_army(0)->economy().energy.income == 100.0);
    w.sim.tick();
    REQUIRE(w.run("was = income[" + std::to_string(done) + "] next = income[" +
                  std::to_string(done + 1) + "]"));
    CHECK(w.number("was") == Catch::Approx(10.0));
    CHECK(w.number("next") == Catch::Approx(10.5));
}

namespace {

std::pair<double, double> killed_in_its_step(const char* what) {
    Phases w;
    w.brain("brain", 0);
    osc::sim::ArmyBrain& army = *w.sim.get_army(0);
    army.set_extra_storage(0.0, 100.0);
    army.set_stored_resources(0.0, 50.0);
    Unit& ship = w.make("ship", "ship", 1, 100.0f, 100.0f);
    ship.economy().production_energy = 5.0;
    ship.economy().production_active = true;
    ship.economy().storage_energy = 100.0;
    ship.economy().consumption_energy = 1.0;
    ship.economy().consumption_active = true;
    w.sim.tick();
    REQUIRE(ship.layer() == "Water");
    ship.set_health(0.5f);
    ship.set_velocity({5.0f, 0.0f, 0.0f});
    REQUIRE(w.run(std::string("seen = {} ForkThread(function()"
                              "   while true do seen[GetGameTick()] = ") +
                  what + " WaitTicks(1) end end)"));
    const osc::sim::EntityId id = ship.entity_id();
    w.sim.tick();
    REQUIRE(w.sim.tick_count() == 2);
    const auto* left = w.sim.entity_registry().find(id);
    REQUIRE((!left || left->destroyed() || static_cast<const Unit*>(left)->is_dying()));
    w.sim.tick();
    REQUIRE(w.run("at2 = seen[2] at3 = seen[3]"));
    return {w.number("at2"), w.number("at3")};
}

} // namespace

TEST_CASE("A unit its own step kills produces nothing for the next economy", "[tick-phases]") {
    const auto [before, after] = killed_in_its_step("brain:GetEconomyIncome('ENERGY')");
    CHECK(before == Catch::Approx(0.5));
    CHECK(after == 0.0);
}

TEST_CASE("A unit its own step kills takes its storage away by the next economy", "[tick-phases]") {
    const auto [before, after] = killed_in_its_step("brain:GetEconomyStoredRatio('ENERGY')");
    CHECK(before == Catch::Approx(50.0 / 200.0).epsilon(0.05));
    CHECK(after == Catch::Approx(50.0 / 100.0).epsilon(0.05));
}

TEST_CASE("A unit its own step kills reads no ResourceConsumed from the next tick",
          "[tick-phases]") {
    const auto [before, after] = killed_in_its_step("ship:GetResourceConsumed()");
    CHECK(before == 1.0);
    CHECK(after == 0.0);
}

TEST_CASE("An economy event a Lua thread makes takes its first step in its unit's step of the "
          "next tick",
          "[tick-phases]") {
    Phases w;
    osc::sim::ArmyBrain& army = *w.sim.get_army(0);
    army.set_extra_storage(0.0, 1000.0);
    army.set_stored_resources(0.0, 500.0);
    w.make("u", "tank", 1, 100.0f, 100.0f);
    w.sim.tick();
    REQUIRE(w.run(
        "made = 0 stepped = 0 waited = 0 ForkThread(function()"
        "   made = GetGameTick()"
        "   local e = CreateEconomyEvent(u, 10, 0, 0.1, function() stepped = GetGameTick() end)"
        "   WaitFor(e)"
        "   waited = GetGameTick()"
        " end)"));
    for (int t = 0; t < 5; ++t) {
        w.sim.tick();
    }
    REQUIRE(w.number("made") > 0);
    CHECK(w.number("stepped") == w.number("made") + 1);
    CHECK(w.number("waited") == w.number("made") + 2);
}

TEST_CASE("Each SetConsumptionActive(false) a Lua thread calls banks the request's grant as the "
          "next tick's income",
          "[tick-phases]") {
    const int calls = GENERATE(1, 2);
    CAPTURE(calls);
    Phases w;
    w.brain("brain", 0);
    osc::sim::ArmyBrain& army = *w.sim.get_army(0);
    army.set_extra_storage(0.0, 1000.0);
    army.set_stored_resources(0.0, 1000.0);
    Unit& u = w.make("u", "tank", 1, 100.0f, 100.0f);
    u.economy().consumption_energy = 20.0;
    u.economy().consumption_active = true;
    w.sim.tick();
    REQUIRE(w.run("calls = " + std::to_string(calls) +
                  " stopped = 0 ForkThread(function()"
                  "   WaitTicks(2)"
                  "   for i = 1, calls do u:SetConsumptionActive(false) end"
                  "   stopped = GetGameTick() WaitTicks(1)"
                  "   income = brain:GetEconomyIncome('ENERGY')"
                  " end)"));
    for (int t = 0; t < 5; ++t) {
        w.sim.tick();
    }
    REQUIRE(w.number("stopped") > 0);
    CHECK(w.number("income") == Catch::Approx(2.0 * calls));
}

TEST_CASE("A resource a Lua thread gives is income at the next economy, stored through it",
          "[tick-phases]") {
    Phases w;
    w.brain("brain", 0);
    w.sim.get_army(0)->set_extra_storage(650.0, 4000.0);
    w.sim.tick();
    REQUIRE(
        w.run("given = 0 ForkThread(function()"
              "   given = GetGameTick() brain:GiveResource('Mass', 650)"
              "   now = brain:GetEconomyStored('MASS') WaitTicks(1)"
              "   stored = brain:GetEconomyStored('MASS') income = brain:GetEconomyIncome('MASS')"
              " end)"));
    for (int t = 0; t < 3; ++t) {
        w.sim.tick();
    }
    REQUIRE(w.number("given") > 0);
    CHECK(w.number("now") == 0.0f);
    CHECK(w.number("stored") == Catch::Approx(650.0));
    CHECK(w.number("income") == Catch::Approx(650.0));
}

TEST_CASE("SetArmyEconomy is income at the next economy, stored through it, as GiveResource",
          "[tick-phases]") {
    struct Case {
        double mass, energy;
        const char* calls;
        double income_mass, income_energy;
    };
    const Case c = GENERATE(
        Case{300.0, 2000.0, "SetArmyEconomy('ARMY_1', 100, 1000)", 100.0, 1000.0},
        Case{300.0, 2000.0, "SetArmyEconomy('ARMY_1', 10, 100)", 10.0, 100.0},
        Case{300.0, 2000.0, "SetArmyEconomy('ARMY_1', -50, -500)", -50.0, -500.0},
        Case{300.0, 2000.0, "SetArmyEconomy('ARMY_1', 100, 1000) SetArmyEconomy('ARMY_1', 50, 500)",
             150.0, 1500.0},
        Case{650.0, 4000.0, "SetArmyEconomy('ARMY_1', 100, 1000)", 100.0, 1000.0});
    Phases w;
    w.brain("brain", 0);
    w.sim.get_army(0)->set_extra_storage(650.0, 4000.0);
    w.sim.get_army(0)->set_stored_resources(c.mass, c.energy);
    w.sim.tick();
    REQUIRE(w.run(std::string("called = 0 ForkThread(function()"
                              "   called = GetGameTick() ") +
                  c.calls +
                  "   nowM = brain:GetEconomyStored('MASS') nowE = brain:GetEconomyStored('ENERGY')"
                  "   WaitTicks(1)"
                  "   incM = brain:GetEconomyIncome('MASS') incE = brain:GetEconomyIncome('ENERGY')"
                  "   stM = brain:GetEconomyStored('MASS') stE = brain:GetEconomyStored('ENERGY')"
                  " end)"));
    for (int t = 0; t < 3; ++t) {
        w.sim.tick();
    }
    REQUIRE(w.number("called") > 0);
    CHECK(w.number("nowM") == Catch::Approx(c.mass));
    CHECK(w.number("nowE") == Catch::Approx(c.energy));
    CHECK(w.number("incM") == Catch::Approx(c.income_mass));
    CHECK(w.number("incE") == Catch::Approx(c.income_energy));
    CHECK(w.number("stM") == Catch::Approx(std::clamp(c.mass + c.income_mass, 0.0, 650.0)));
    CHECK(w.number("stE") == Catch::Approx(std::clamp(c.energy + c.income_energy, 0.0, 4000.0)));
}

TEST_CASE("An army's income is the float sum of what each source banks, in the order they bank",
          "[tick-phases][economy]") {
    Phases w;
    w.brain("brain", 0);
    osc::sim::ArmyBrain& army = *w.sim.get_army(0);
    army.set_extra_storage(1000.0, 1000.0);
    Unit& unit = w.make("unit", "tank", 1, 100.0f, 100.0f);
    unit.economy().production_active = true;
    unit.economy().production_mass = 0.6;
    unit.economy().reclaim_mass = 7.8f;
    w.sim.tick();
    REQUIRE(army.economy().mass.income == 0.0);

    unit.award_reclaim(&army, 1.0f, 3.0f);
    unit.economy().consumption_request.granted = {5.2f, 0.0f};
    unit.set_consumption_active(false, &army);
    REQUIRE(w.run("brain:GiveResource('MASS', 1.9) SetArmyEconomy('ARMY_1', 4.6, 0)"));
    w.sim.tick();
    REQUIRE(w.run("income = brain:GetEconomyIncome('MASS')"));

    f32 banked = 0.6f * 0.1f;
    for (const f32 tick : {7.8f * (1.0f / 3.0f), 5.2f, 1.9f, 4.6f}) {
        banked += tick;
    }
    CHECK(w.number("income") == banked);
    CHECK(army.economy().mass.stored == banked);
    CHECK(army.economy().mass.income == banked / 0.1);
}

TEST_CASE("What a tick's Lua threads give is banked before what its units produce",
          "[tick-phases][economy]") {
    Phases w;
    w.brain("brain", 0);
    w.sim.get_army(0)->set_extra_storage(1000.0, 1000.0);
    REQUIRE(w.run("ForkThread(function()"
                  "   brain:GiveResource('MASS', 4.4) SetArmyEconomy('ARMY_1', 3.3, 0)"
                  " end)"));
    Unit& unit = w.make("unit", "tank", 1, 100.0f, 100.0f);
    unit.economy().production_active = true;
    unit.economy().production_mass = 3.2;
    w.sim.tick();
    w.sim.tick();
    const f32 given = 4.4f + 3.3f;
    const f32 produced = 3.2f * 0.1f;
    REQUIRE(given + produced != produced + 4.4f + 3.3f);
    CHECK(w.sim.get_army(0)->economy().mass.stored == given + produced);
}

TEST_CASE("The brain's economy figures are the tick's own floats", "[tick-phases][economy]") {
    Phases w;
    w.brain("brain", 0);
    osc::sim::ArmyBrain& army = *w.sim.get_army(0);
    army.set_stored_resources(0.0, 1.5);
    Unit& builder = w.make("builder", "tank", 1, 100.0f, 100.0f);
    builder.economy().consumption_active = true;
    builder.economy().consumption_mass = 0.1;
    builder.economy().consumption_energy = 29.0;
    Unit& radar = w.make("radar", "tank", 1, 110.0f, 100.0f);
    radar.economy().consumption_active = true;
    radar.economy().consumption_energy = 19.0;
    REQUIRE(w.run("brain:GiveResource('MASS', 10) brain:GiveResource('ENERGY', 0.7)"));
    w.sim.tick();
    REQUIRE(w.run("income = brain:GetEconomyIncome('ENERGY')"
                  " asked = brain:GetEconomyRequested('ENERGY')"
                  " used = brain:GetEconomyUsage('ENERGY')"
                  " trend = brain:GetEconomyTrend('ENERGY')"));

    const osc::sim::GrantRatios& g = army.grant_ratios();
    REQUIRE_FALSE(g.mass_limits);
    REQUIRE(g.dual < 1.0f);
    const f32 both = 2.9f;
    const f32 one = 1.9f;
    const f32 used = both * g.dual + one * g.single;
    CHECK(w.number("income") == 0.7f);
    CHECK(w.number("asked") == both + one);
    CHECK(w.number("used") == used);
    CHECK(w.number("trend") == 0.7f - used);
}

TEST_CASE("An army's overflow reaches a higher-index ally that tick, a lower-index one the next",
          "[tick-phases]") {
    const int giver = GENERATE(0, 1);
    CAPTURE(giver);
    const int taker = 1 - giver;
    Phases w;
    w.sim.set_alliance(0, 1, osc::sim::Alliance::Ally);
    w.brain("taker", taker);
    for (int a = 0; a < 2; ++a) {
        w.sim.get_army(a)->set_extra_storage(200.0, 200.0);
    }
    w.sim.get_army(giver)->set_stored_resources(200.0, 0.0);
    Unit& producer = w.make("producer", "tank", giver + 1, 100.0f, 100.0f);
    producer.economy().production_mass = 1000.0;
    producer.economy().production_active = true;
    REQUIRE(w.run("arrived = 0 ForkThread(function()"
                  "   while arrived == 0 do"
                  "     if taker:GetEconomyStored('MASS') > 0 then arrived = GetGameTick() end"
                  "     WaitTicks(1)"
                  "   end"
                  " end)"));
    tick_until([&] { w.sim.tick(); }, "the overflow reaches the taker", 12,
               [&] { return w.number("arrived") != 0; });
    CHECK(w.number("arrived") == static_cast<f32>(2 + giver));
}

TEST_CASE("A projectile's hit is found by one step and dealt at the start of its next",
          "[tick-phases]") {
    Phases w;
    w.make("shooter", "tank", 1, 100.0f, 100.0f);
    Unit& rival = w.make("rival", "tank", 2, 110.0f, 100.0f);
    w.fire_at_rival(rival);
    osc::u32 damaged = 0;
    tick_until(
        [&] {
            w.sim.tick();
            if (damaged == 0 && rival.health() < rival.max_health()) {
                damaged = w.sim.tick_count();
            }
        },
        "the shell hits the rival", 20, [&] { return w.number("hit") != 0; });
    REQUIRE(w.number("checked") > 0);
    CHECK(w.number("hit") == w.number("checked") + 1);
    CHECK(static_cast<f32>(damaged) == w.number("hit"));
    CHECK(w.number("hit_x") == Catch::Approx(109.0f));
    CHECK(w.number("seen") == w.number("hit"));
    CHECK(w.number("seen_x") == Catch::Approx(w.number("hit_x")));
}

TEST_CASE("A scripted projectile's damage is its OnImpact's alone, however its weapon passed it",
          "[projectile][damage]") {
    const std::string passed =
        GENERATE(std::string("a table"), std::string("a metatable"), std::string("nothing"));
    CAPTURE(passed);
    Phases w;
    w.make("shooter", "tank", 1, 100.0f, 100.0f);
    Unit& rival = w.make("rival", "tank", 2, 110.0f, 100.0f);
    osc::sim::CollisionShape box;
    box.type = osc::sim::CollisionShapeType::BOX;
    box.cy = 1.0f;
    box.sx = 1.0f;
    box.sy = 1.0f;
    box.sz = 1.0f;
    rival.set_collision_shape(box);
    REQUIRE(w.run("Plain.OnCollisionCheck = function(self, other) return true end"));
    w.projectile_class("/shell", "OnImpact = function(self, kind, other)"
                                 "   local data = self.DamageData"
                                 "   if data and data.DamageAmount and other then"
                                 "     Damage(self, other, data.DamageAmount, 'Normal')"
                                 "   end"
                                 "   hit = GetGameTick()"
                                 "   EM.Destroy(self)"
                                 " end");
    std::string pass;
    if (passed == "a table") {
        pass = "shot.DamageData = {DamageAmount = 10}";
    } else if (passed == "a metatable") {
        pass = "local data = {DamageAmount = 10} data.__index = data"
               " shot.DamageData = setmetatable({}, data)";
    }
    REQUIRE(w.run("hit = 0 ForkThread(function()"
                  "   shot = EM.CreateProjectile(shooter, '/shell', 0, 1, 0)"
                  "   PM.SetDamage(shot, 10)"
                  "   PM.SetBallisticAcceleration(shot, 0)"
                  "   PM.SetVelocity(shot, 35, 0, 0) " +
                  pass + " end)"));
    const f32 full = rival.health();
    tick_until([&] { w.sim.tick(); }, "the shell hits the rival", 20,
               [&] { return w.number("hit") != 0; });
    CHECK(full - rival.health() == Catch::Approx(passed == "nothing" ? 0.0f : 10.0f));
}

TEST_CASE("A shot from a weapon with no script takes the engine's damage once",
          "[projectile][damage]") {
    const bool scripted = GENERATE(false, true);
    CAPTURE(scripted);
    Phases w;
    Unit& shooter = w.make("shooter", "tank", 1, 100.0f, 100.0f);
    Unit& rival = w.make("rival", "tank", 2, 110.0f, 100.0f);
    osc::sim::CollisionShape box;
    box.type = osc::sim::CollisionShapeType::BOX;
    box.cy = 1.0f;
    box.sx = 1.0f;
    box.sy = 1.0f;
    box.sz = 1.0f;
    rival.set_collision_shape(box);
    REQUIRE(w.run("hits = 0 Plain.OnCollisionCheck = function(self, other) return true end"));
    if (scripted) {
        w.projectile_class("/shell", "OnImpact = function(self, kind, other)"
                                     "   local data = self.DamageData"
                                     "   if data and data.DamageAmount and other then"
                                     "     Damage(self, other, data.DamageAmount, 'Normal')"
                                     "   end"
                                     "   hits = hits + 1"
                                     "   EM.Destroy(self)"
                                     " end");
    }
    Weapon& gun = w.arm(shooter, nullptr);
    gun.muzzle_velocity = 35.0f;
    const f32 full = rival.health();
    tick_until([&] { w.sim.tick(); }, "the shot damages the rival", 60,
               [&] { return rival.health() != full; });
    CHECK(full - rival.health() == Catch::Approx(10.0f));
    if (scripted) {
        CHECK(w.number("hits") == 1.0f);
    }
}

TEST_CASE("The snapshot of the tick that finds a hit holds the projectile at the impact point",
          "[tick-phases]") {
    Phases w;
    w.make("shooter", "tank", 1, 100.0f, 100.0f);
    Unit& rival = w.make("rival", "tank", 2, 110.0f, 100.0f);
    w.fire_at_rival(rival);
    osc::sim::EntityId shot_id{};
    tick_until(
        [&] {
            w.sim.tick();
            w.sim.entity_registry().for_each([&](osc::sim::Entity& e) {
                if (e.is_projectile()) {
                    shot_id = e.entity_id();
                }
            });
        },
        "the shell's collision check runs", 20, [&] { return w.number("checked") != 0; });
    REQUIRE(shot_id);
    osc::sim::WorldSnapshot snap;
    osc::sim::capture_world(w.sim, snap);
    const osc::sim::EntityRecord* shot = snap.find(shot_id);
    REQUIRE(shot);
    CHECK(shot->position.x == Catch::Approx(109.0f));
}

TEST_CASE("A fragment made in its parent's OnImpact moves in that tick", "[tick-phases]") {
    Phases w;
    w.make("shooter", "tank", 1, 100.0f, 100.0f);
    w.projectile_class("/shell", "OnImpact = function(self, kind)"
                                 "   local c = PM.CreateChildProjectile(self, '/frag')"
                                 "   PM.SetBallisticAcceleration(c, 0)"
                                 "   PM.SetCollideSurface(c, false)"
                                 "   PM.SetVelocity(c, 0, 20, 0)"
                                 "   made = GetGameTick()"
                                 "   made_y = EM.GetPosition(c)[2]"
                                 "   EM.Destroy(self)"
                                 " end");
    REQUIRE(w.run("made = 0 made_y = 0"));
    w.drop_shell();
    tick_until([&] { w.sim.tick(); }, "the shell's OnImpact makes the fragment", 20,
               [&] { return w.number("made") != 0; });
    const osc::sim::Entity* frag = nullptr;
    w.sim.entity_registry().for_each([&](osc::sim::Entity& e) {
        if (e.is_projectile() && e.blueprint_id() == "/frag") {
            frag = &e;
        }
    });
    REQUIRE(frag);
    CHECK(frag->position().y == Catch::Approx(w.number("made_y") + 2.0f));
}

TEST_CASE("A unit made during the entity walk takes its step in that tick", "[tick-phases]") {
    Phases w;
    w.make("shooter", "tank", 1, 100.0f, 100.0f);
    w.projectile_class("/shell", "OnImpact = function(self, kind)"
                                 "   made = GetGameTick()"
                                 "   healer = CreateUnit('healer', 1, 150, 10, 150)"
                                 "   EM.SetHealth(healer, healer, 50)"
                                 "   EM.Destroy(self)"
                                 " end");
    REQUIRE(w.run("made = 0"));
    w.drop_shell();
    tick_until([&] { w.sim.tick(); }, "the shell's OnImpact makes the healer", 20,
               [&] { return w.number("made") != 0; });
    lua_State* L = w.state.raw();
    lua_getglobal(L, "healer");
    lua_pushstring(L, "_c_object");
    lua_rawget(L, -2);
    const auto* healer = static_cast<const Unit*>(lua_touserdata(L, -1));
    lua_settop(L, 0);
    REQUIRE(healer);
    CHECK(healer->health() == Catch::Approx(51.0f));
}

TEST_CASE("SetLifetime(0.5) from OnLostTarget leaves a projectile six steps", "[tick-phases]") {
    Phases w;
    w.make("shooter", "tank", 1, 100.0f, 100.0f);
    w.make("rival", "tank", 2, 110.0f, 100.0f);
    w.projectile_class("/missile", "OnLostTarget = function(self)"
                                   "   lost = GetGameTick()"
                                   "   PM.SetLifetime(self, 0.5)"
                                   " end,"
                                   " OnImpact = function(self, kind)"
                                   "   hit = GetGameTick() hit_kind = kind"
                                   "   hit_x = EM.GetPosition(self)[1]"
                                   "   EM.Destroy(self)"
                                   " end");
    REQUIRE(w.run("lost = 0 hit = 0 hit_x = 0 hit_kind = '' ForkThread(function()"
                  "   local shot = EM.CreateProjectile(shooter, '/missile', 0, 50, 0)"
                  "   PM.SetBallisticAcceleration(shot, 0)"
                  "   PM.SetVelocityAlign(shot, false)"
                  "   PM.SetVelocity(shot, 10, 0, 0)"
                  "   PM.SetNewTarget(shot, rival)"
                  "   PM.TrackTarget(shot, true)"
                  "   WaitTicks(3)"
                  "   EM.Destroy(rival)"
                  " end)"));
    osc::sim::EntityId shot_id{};
    std::vector<f32> xs;
    tick_until(
        [&] {
            w.sim.tick();
            w.sim.entity_registry().for_each([&](osc::sim::Entity& e) {
                if (e.is_projectile()) {
                    shot_id = e.entity_id();
                }
            });
            const osc::sim::Entity* shot = w.sim.entity_registry().find(shot_id);
            xs.push_back(shot ? shot->position().x : 0.0f);
        },
        "the missile impacts", 40, [&] { return w.number("hit") != 0; });
    REQUIRE(w.number("lost") > 1);
    CHECK(w.text("hit_kind") == "Air");
    CHECK(w.number("hit") == w.number("lost") + 6);
    const f32 before_lost = xs[static_cast<size_t>(w.number("lost")) - 2];
    CHECK(w.number("hit_x") - before_lost == Catch::Approx(6.0f));
}

TEST_CASE("A projectile's sweep finds a shield a tenth of a step past the step's end",
          "[tick-phases]") {
    Phases w;
    auto bubble = std::make_unique<osc::sim::Shield>();
    bubble->set_position({130.0f, 30.0f, 100.0f});
    osc::sim::CollisionShape sphere;
    sphere.type = osc::sim::CollisionShapeType::SPHERE;
    sphere.sx = 13.0f;
    bubble->set_collision_shape(sphere);
    w.sim.entity_registry().register_entity(std::move(bubble));
    auto made = std::make_unique<osc::sim::Projectile>();
    made->set_position({102.825f, 30.0f, 100.0f});
    made->velocity = {35.0f, 0.0f, 0.0f};
    const osc::sim::EntityId shot_id = w.sim.entity_registry().register_entity(std::move(made));
    for (int t = 0; t < 4; ++t) {
        w.sim.tick();
    }
    const osc::sim::Entity* shot = w.sim.entity_registry().find(shot_id);
    REQUIRE(shot);
    CHECK(shot->position().x == Catch::Approx(117.0f).margin(0.001f));
}

namespace {

void give_box(Unit& u) {
    osc::sim::CollisionShape box;
    box.type = osc::sim::CollisionShapeType::BOX;
    box.cy = 1.0f;
    box.sx = 1.0f;
    box.sy = 1.0f;
    box.sz = 1.0f;
    u.set_collision_shape(box);
}

void watch_rival(Phases& w) {
    REQUIRE(w.run("rival_x = {} ForkThread(function()"
                  "   while true do"
                  "     rival_x[GetGameTick()] = EM.GetPosition(rival)[1]"
                  "     WaitTicks(1)"
                  "   end"
                  " end)"));
}

struct Meeting {
    f32 checked = 0;
    f32 hit_x = 0;
    f32 rival_x = 0;
};

Meeting shell_meets_tank(bool tank_first) {
    Phases w;
    w.make("shooter", "tank", 1, 140.0f, 100.0f);
    REQUIRE(w.run("checked = 0 hit_x = 0 Plain.OnCollisionCheck = function(self, other)"
                  "   checked = GetGameTick() return true"
                  " end"));
    w.projectile_class("/shell", "OnImpact = function(self, kind, other)"
                                 "   hit_x = EM.GetPosition(self)[1]"
                                 "   EM.Destroy(self)"
                                 " end");
    const auto shoot = [&] {
        REQUIRE(w.run("shot = EM.CreateProjectile(shooter, '/shell', 0, 1, 0)"
                      " PM.SetBallisticAcceleration(shot, 0) PM.SetVelocity(shot, -35, 0, 0)"));
    };
    if (!tank_first) {
        shoot();
    }
    Unit& tank = w.make("rival", "tank", 2, 100.0f, 100.0f);
    if (tank_first) {
        shoot();
    }
    give_box(tank);
    Phases::drive_east(tank);
    watch_rival(w);
    tick_until([&] { w.sim.tick(); }, "the shell hits the tank", 40,
               [&] { return w.number("hit_x") != 0; });
    Meeting m;
    m.checked = w.number("checked");
    m.hit_x = w.number("hit_x");
    REQUIRE(w.run("seen_x = rival_x[checked] or 0"));
    m.rival_x = w.number("seen_x");
    return m;
}

f32 blast_by_tank(bool tank_first) {
    Phases w;
    w.make("shooter", "tank", 1, 140.0f, 100.0f);
    REQUIRE(w.run("damaged = 0 Plain.OnDamage = function(self) damaged = GetGameTick() end"));
    w.projectile_class("/shell", "OnImpact = function(self, kind)"
                                 "   local at = EM.GetPosition(self)"
                                 "   local r = math.abs(rival_x[GetGameTick()] - at[1]) + 0.25"
                                 "   DamageArea(self, at, r, 10, 'Normal', false)"
                                 "   EM.Destroy(self)"
                                 " end");
    const auto shoot = [&] {
        REQUIRE(w.run("shot = EM.CreateProjectile(shooter, '/shell', -42, 5, 0)"
                      " PM.SetBallisticAcceleration(shot, 0) PM.SetVelocity(shot, 0, -35, 0)"));
    };
    if (!tank_first) {
        shoot();
    }
    Unit& tank = w.make("rival", "tank", 2, 100.0f, 100.0f);
    if (tank_first) {
        shoot();
    }
    osc::sim::CollisionShape point;
    point.type = osc::sim::CollisionShapeType::BOX;
    tank.set_collision_shape(point);
    Phases::drive_east(tank);
    watch_rival(w);
    tick_until([&] { w.sim.tick(); }, "the blast reaches the tank", 20,
               [&] { return w.number("damaged") != 0; });
    return w.number("damaged");
}

} // namespace

TEST_CASE("A projectile meets a moving unit where the unit stood as the tick began",
          "[tick-phases][committed]") {
    const bool tank_first = GENERATE(true, false);
    CAPTURE(tank_first);
    const Meeting m = shell_meets_tank(tank_first);
    REQUIRE(m.checked > 0);
    CHECK(m.hit_x == Catch::Approx(m.rival_x + 1.0f));
}

TEST_CASE("A shot meets its target and a blast reaches a unit alike whichever was made first",
          "[tick-phases][committed]") {
    const Meeting a = shell_meets_tank(true);
    const Meeting b = shell_meets_tank(false);
    REQUIRE(a.checked > 0);
    CHECK(a.checked == b.checked);
    CHECK(a.hit_x == Catch::Approx(b.hit_x));
    CHECK(blast_by_tank(true) == blast_by_tank(false));
}

TEST_CASE("A unit Warp moves is found at its new place by GetUnitsInRect in the same thread",
          "[tick-phases][committed]") {
    Phases w;
    w.sim.build_spatial_grid();
    Unit& tank = w.make("rival", "tank", 2, 100.0f, 100.0f);
    give_box(tank);
    w.sim.tick();
    REQUIRE(w.run("there = 0 here = 0 ForkThread(function()"
                  "   Warp(rival, {150, 10, 150})"
                  "   there = table.getn(GetUnitsInRect(148, 148, 152, 152) or {})"
                  "   here = table.getn(GetUnitsInRect(98, 98, 102, 102) or {})"
                  " end)"));
    w.sim.tick();
    CHECK(w.number("there") == 1.0f);
    CHECK(w.number("here") == 0.0f);
}

TEST_CASE("SetPosition from Lua moves an entity when the tick's moves are committed or at once",
          "[tick-phases][committed]") {
    const bool immediate = GENERATE(false, true);
    CAPTURE(immediate);
    Phases w;
    w.make("site", "fac", 1, 100.0f, 100.0f);
    w.sim.tick();
    REQUIRE(w.run(std::string("same = 0 next = 0 ForkThread(function()"
                              "   EM.SetPosition(site, {120, 10, 100}, ") +
                  (immediate ? "true" : "false") +
                  ")"
                  "   same = EM.GetPosition(site)[1]"
                  "   WaitTicks(1)"
                  "   next = EM.GetPosition(site)[1]"
                  " end)"));
    w.sim.tick();
    w.sim.tick();
    CHECK(w.number("same") == Catch::Approx(immediate ? 120.0f : 100.0f));
    CHECK(w.number("next") == Catch::Approx(120.0f));
}

TEST_CASE("A unit's velocity is its move between the last two commits, or its own motion's "
          "off the air layer",
          "[tick-phases][committed]") {
    Phases w;
    const Unit& site = w.make("site", "fac", 1, 100.0f, 100.0f);
    Unit& rider = w.make("rider", "tank", 1, 110.0f, 100.0f);
    w.sim.tick();
    rider.set_parent(site.entity_id(), -1);
    REQUIRE(w.run("moved = {} ForkThread(function()"
                  "   EM.SetPosition(site, {101, 10, 100})"
                  "   for i = 1, 2 do"
                  "     WaitTicks(1)"
                  "     moved[i] = moho.unit_methods.GetVelocity(site)"
                  "   end"
                  " end)"));
    for (int t = 0; t < 3; ++t) {
        w.sim.tick();
    }
    REQUIRE(w.run("moved1 = moved[1] moved2 = moved[2]"));
    CHECK(w.number("moved1") == Catch::Approx(1.0f));
    CHECK(w.number("moved2") == Catch::Approx(0.0f));
    CHECK(rider.position().x == Catch::Approx(101.0f));
    CHECK(rider.velocity().x == 0.0f);
}

namespace {

int fits_tank(lua_State* L) {
    const auto* sim =
        static_cast<const osc::sim::SimState*>(lua_touserdata(L, lua_upvalueindex(1)));
    const auto* fp =
        static_cast<const osc::blueprints::Footprint*>(lua_touserdata(L, lua_upvalueindex(2)));
    const auto x = static_cast<f32>(lua_tonumber(L, 1));
    const auto z = static_cast<f32>(lua_tonumber(L, 2));
    lua_pushboolean(L, sim->footprint_fits_at(*fp, x, z) != 0 ? 1 : 0);
    return 1;
}

} // namespace

TEST_CASE("A unit a thread destroys is found and takes its step, then hears OnDestroy as the tick "
          "ends",
          "[tick-phases][death]") {
    Phases w;
    Unit& victim = w.make("victim", "tank", 1, 100.0f, 100.0f);
    Unit& later = w.make("later", "tank", 1, 100.0f, 120.0f);
    Phases::drive_east(victim);
    Phases::drive_east(later);
    const osc::sim::EntityId victim_id = victim.entity_id();
    REQUIRE(w.run("log = {} victim.tag = 'victim' later.tag = 'later'"
                  " Plain.OnMotionHorzEventChange = function(self)"
                  "   if GetEntityById(" +
                  std::to_string(osc::sim::EntityRegistry::moho_id(victim_id)) +
                  ") == victim then"
                  "     table.insert(log, self.tag)"
                  "   end"
                  " end"
                  " Plain.OnDestroy = function(self)"
                  "   table.insert(log, 'OnDestroy ' .. self.tag)"
                  " end"
                  " ForkThread(function()"
                  "   EM.Destroy(victim)"
                  "   been = EM.BeenDestroyed(victim) gone = IsDestroyed(victim)"
                  "   table.insert(log, 'Destroy')"
                  " end)"));
    w.sim.tick();
    CHECK(w.run("assert(been and not gone)"));
    CHECK(w.run("assert(table.concat(log, ', ') == 'Destroy, victim, later, OnDestroy victim',"
                " table.concat(log, ', '))"));
    CHECK(w.sim.entity_registry().find(victim_id) == nullptr);
}

TEST_CASE("A salvo with a muzzle delay stops at the end of its unit's death tick",
          "[tick-phases][death]") {
    const bool on_a_shot = GENERATE(false, true);
    CAPTURE(on_a_shot);
    Phases w;
    Unit& shooter = w.make("shooter", "tank", 1, 100.0f, 100.0f);
    w.make("rival", "tank", 2, 115.0f, 100.0f);
    REQUIRE(w.run("shots = {} killed = 0"
                  " Plain.OnKilled = function(self) killed = GetGameTick() end"
                  " gun = {OnFire = function(self)"
                  "   if self.salvo then return end"
                  "   self.salvo = ForkThread(function()"
                  "     for i = 1, 10 do table.insert(shots, GetGameTick()) WaitTicks(3) end"
                  "   end)"
                  " end,"
                  " OnDestroy = function(self) KillThread(self.salvo) end}"));
    w.arm(shooter, "gun");
    REQUIRE(w.run(std::string("ForkThread(function()"
                              "   while table.getn(shots) < 2 do WaitTicks(1) end") +
                  (on_a_shot ? "   WaitTicks(1)" : "") +
                  "   shooter:Kill()"
                  " end)"));
    for (int t = 0; t < 60; ++t) {
        w.sim.tick();
    }
    REQUIRE(w.number("killed") > 0);
    REQUIRE(w.run("after = 0 fired = '' for _, t in shots do"
                  "   if t >= killed then after = after + 1 end"
                  "   fired = fired .. t .. ' '"
                  " end"));
    CAPTURE(w.number("killed"), w.text("fired"));
    CHECK(w.number("after") == (on_a_shot ? 1.0f : 0.0f));
}

TEST_CASE("Ground a destroyed structure stood on is free from the next tick",
          "[tick-phases][death]") {
    Phases w;
    const Unit& tank = w.make("tank", "tank", 1, 60.0f, 60.0f);
    const osc::blueprints::Footprint footprint = tank.footprint();
    w.make("block", "block", 1, 101.0f, 101.0f);
    lua_State* L = w.state.raw();
    lua_pushlightuserdata(L, &w.sim);
    lua_pushlightuserdata(L, const_cast<osc::blueprints::Footprint*>(&footprint));
    lua_pushcclosure(L, fits_tank, 2);
    lua_setglobal(L, "fits");
    w.sim.tick();
    REQUIRE_FALSE(w.run("assert(fits(101, 101))"));
    REQUIRE(w.run("same = 0 next = 0"
                  " ForkThread(function() EM.Destroy(block) end)"
                  " ForkThread(function()"
                  "   same = fits(101, 101) and 1 or 0"
                  "   WaitTicks(1)"
                  "   next = fits(101, 101) and 1 or 0"
                  " end)"));
    w.sim.tick();
    w.sim.tick();
    CHECK(w.number("same") == 0.0f);
    CHECK(w.number("next") == 1.0f);
}

TEST_CASE("Kill takes a unit's adjacency and cargo away before its OnKilled, and counts it after",
          "[tick-phases][death]") {
    Phases w;
    w.brain("brain", 0);
    Unit& a = w.make("a", "block", 1, 101.0f, 101.0f);
    Unit& b = w.make("b", "block", 1, 103.0f, 101.0f);
    a.add_adjacent(b.entity_id());
    b.add_adjacent(a.entity_id());
    Unit& carrier = w.make("t", "tank", 1, 120.0f, 100.0f);
    Unit& cargo = w.make("c", "tank", 1, 120.0f, 100.0f);
    carrier.add_cargo(cargo.entity_id());
    cargo.set_transport_id(carrier.entity_id());
    cargo.set_unit_state("Attached", true);
    REQUIRE(w.run("log = {} a.tag = 'a' b.tag = 'b' t.tag = 't' c.tag = 'c'"
                  " Plain.CheckCanBeKilled = function(self) return true end"
                  " Plain.OnNotAdjacentTo = function(self, other)"
                  "   table.insert(log, self.tag .. ' not ' .. other.tag)"
                  " end"
                  " Plain.OnKilled = function(self)"
                  "   table.insert(log, 'killed ' .. self.tag .. ' '"
                  "     .. brain:GetArmyStat('Units_Killed', 0).Value)"
                  " end"
                  " ForkThread(function() a:Kill() t:Kill() end)"));
    w.sim.tick();
    CHECK(w.run("assert(table.concat(log, ', ') =="
                " 'a not b, b not a, killed a 0, killed c 1, killed t 2',"
                " table.concat(log, ', '))"));
}

TEST_CASE("A killed unit's weapons hear OnDestroy at the end of its death tick and are gone from "
          "the next",
          "[tick-phases][death]") {
    Phases w;
    Unit& shooter = w.make("shooter", "tank", 1, 100.0f, 100.0f);
    REQUIRE(w.run("log = {} counts = {}"
                  " Plain.OnKilled = function(self)"
                  "   ForkThread(function() table.insert(log, 'DeathThread ' .. GetGameTick()) end)"
                  " end"
                  " gun = {OnDestroy = function(self)"
                  "   table.insert(log, 'weapon OnDestroy ' .. GetGameTick())"
                  " end}"));
    w.arm(shooter, "gun");
    REQUIRE(w.run("killed = 0 ForkThread(function()"
                  "   WaitTicks(2)"
                  "   shooter:Kill()"
                  "   killed = GetGameTick()"
                  "   table.insert(counts, tostring(moho.unit_methods.GetWeaponCount(shooter)))"
                  "   WaitTicks(1)"
                  "   table.insert(counts, tostring(moho.unit_methods.GetWeaponCount(shooter)))"
                  " end)"));
    for (int t = 0; t < 5; ++t) {
        w.sim.tick();
    }
    REQUIRE(w.number("killed") > 0);
    CHECK(w.run("local k = killed assert(table.concat(log, ', ') =="
                " 'DeathThread ' .. k .. ', weapon OnDestroy ' .. k, table.concat(log, ', '))"));
    CHECK(w.run("assert(table.concat(counts, ', ') == '1, 0', table.concat(counts, ', '))"));
}

namespace {

void script_entity(Phases& w, const char* global) {
    REQUIRE(w.run(std::string(global) + " = setmetatable({}, {__index = EM}) _c_CreateEntity(" +
                  global + ", {})"));
}

f32 lua_x(Phases& w, const char* global) {
    REQUIRE(w.run(std::string("at_x = EM.GetPosition(") + global + ")[1]"));
    return w.number("at_x");
}

void lua_handle(Phases& w, const char* global, osc::sim::Entity& e) {
    lua_State* L = w.state.raw();
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, &e);
    lua_rawset(L, -3);
    lua_pushvalue(L, -1);
    e.set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    lua_setglobal(L, global);
}

} // namespace

TEST_CASE("Reclaim is banked in the order phase", "[tick-phases]") {
    Phases w;
    w.brain("brain", 0);
    Unit& eng = w.make("eng", "tank", 1, 100.0f, 100.0f);
    eng.add_category("RECLAIM");
    eng.set_build_rate(10.0f);
    eng.set_max_build_distance(10.0f);
    REQUIRE(w.run("function Plain:GetReclaimCosts() return 1, 0, 10 end"));
    auto owned = std::make_unique<osc::sim::Prop>();
    osc::sim::Prop& wreck = *owned;
    wreck.set_position({102.0f, 10.0f, 100.0f});
    wreck.reclaimable_category = true;
    UnitCommand reclaim;
    reclaim.type = CommandType::Reclaim;
    reclaim.target_id = w.sim.entity_registry().register_entity(std::move(owned));
    lua_handle(w, "wreck", wreck);
    eng.push_command(reclaim, false);
    tick_until([&] { w.sim.tick(); }, "the reclaim takes in mass", 20,
               [&] { return w.sim.get_army(0)->economy().mass.reclaimed > 0.0f; });
    REQUIRE(w.run(
        "seen = {} killed = 0 ForkThread(function()"
        "   killed = GetGameTick() eng:Kill()"
        "   while true do WaitTicks(1) seen[GetGameTick()] = brain:GetEconomyIncome('MASS') end"
        " end)"));
    for (int t = 0; t < 3; ++t) {
        w.sim.tick();
    }
    REQUIRE(w.number("killed") > 0);
    REQUIRE(w.run("next = seen[killed + 1]"));
    CHECK(w.number("next") == Catch::Approx(1.0));
}

TEST_CASE("A chain of attached entities follows its root the tick the root moves, whichever was "
          "made first",
          "[tick-phases][walk]") {
    const bool leaf_first = GENERATE(false, true);
    Phases w;
    if (leaf_first) {
        script_entity(w, "leaf");
        w.make("mid", "tank", 1, 100.0f, 100.0f);
        w.make("root", "fac", 1, 100.0f, 100.0f);
    } else {
        w.make("root", "fac", 1, 100.0f, 100.0f);
        w.make("mid", "tank", 1, 100.0f, 100.0f);
        script_entity(w, "leaf");
    }
    REQUIRE(w.run("EM.AttachTo(mid, root, -1) EM.AttachTo(leaf, mid, -1)"));
    w.sim.tick();
    REQUIRE(w.run("EM.SetPosition(root, {104, 10, 100})"));
    w.sim.tick();
    INFO("leaf_first " << leaf_first);
    CHECK(lua_x(w, "mid") == Catch::Approx(104.0f));
    CHECK(lua_x(w, "leaf") == Catch::Approx(104.0f));
}

TEST_CASE("A factory's frame, and an entity on it, follow the factory the tick it moves",
          "[tick-phases][walk]") {
    Phases w;
    Unit& fac = w.make("fac", "fac", 1, 60.0f, 60.0f);
    REQUIRE(w.run("framed = 0"
                  " function fac:OnStartBuild(u, order)"
                  "   frame = u framed = GetGameTick()"
                  "   EM.AttachBoneTo(u, -2, self, -1)"
                  "   fx = setmetatable({}, {__index = EM}) _c_CreateEntity(fx, {})"
                  "   EM.AttachTo(fx, u, -1)"
                  " end"));
    UnitCommand build;
    build.type = CommandType::BuildFactory;
    build.blueprint_id = "t1";
    fac.push_command(build, false);
    tick_until([&] { w.sim.tick(); }, "the factory starts its build", 20,
               [&] { return w.number("framed") != 0; });
    w.sim.tick();
    REQUIRE(w.run("EM.SetPosition(fac, {64, 10, 60})"));
    w.sim.tick();
    CHECK(lua_x(w, "frame") == Catch::Approx(64.0f));
    CHECK(lua_x(w, "fx") == Catch::Approx(64.0f));
}

TEST_CASE("Cargo and a carrier's stored unit take their own step as they ride: their stun runs "
          "down and they regenerate",
          "[tick-phases][walk]") {
    const bool stored = GENERATE(false, true);
    Phases w;
    Unit& rider = w.make("rider", "healer", 1, 100.0f, 100.0f);
    Unit& carrier = w.make("carrier", "tank", 1, 100.0f, 100.0f);
    if (stored) {
        carrier.add_to_storage(rider, w.sim.entity_registry(), w.state.raw());
    } else {
        rider.attach_to_transport(&carrier, w.sim.entity_registry(), w.state.raw());
    }
    w.sim.tick();
    rider.set_health(50.0f);
    rider.set_stunned(0.5);
    REQUIRE(w.run("EM.SetPosition(carrier, {104, 10, 100})"));
    w.sim.tick();
    INFO("stored " << stored);
    CHECK(rider.position().x == Catch::Approx(104.0f));
    CHECK(rider.health() == Catch::Approx(51.0f));
    CHECK(rider.stun_ticks() == 4);
}

TEST_CASE("A tree a shot's impact knocks over leans in the tick of the hit",
          "[tick-phases][walk]") {
    Phases w;
    // Made before the shot, so it has taken its step when the impact comes. A shot passes a
    // prop (Moho's line gather walks none): this one stands beside what the shot hits, as a
    // blast's Force damage fells a tree (retail's Tree.OnDamage).
    auto owned = std::make_unique<osc::sim::Prop>();
    osc::sim::Prop& tree = *owned;
    tree.set_position({115.0f, 10.0f, 103.0f});
    osc::sim::CollisionShape box;
    box.type = osc::sim::CollisionShapeType::BOX;
    box.cy = 1.0f;
    box.sx = 1.0f;
    box.sy = 1.0f;
    box.sz = 1.0f;
    tree.set_collision_shape(box);
    w.sim.entity_registry().register_entity(std::move(owned));
    lua_handle(w, "tree", tree);
    w.make("shooter", "tank", 1, 100.0f, 100.0f);
    give_box(w.make("target", "tank", 1, 115.0f, 100.0f));
    // As retail's Unit.lua answers (none is no collision, as Moho's)
    REQUIRE(w.run("function target:OnCollisionCheck(other) return true end"));
    w.projectile_class("/shell", "OnImpact = function(self, kind, other)"
                                 "   hit = GetGameTick() hit_kind = kind"
                                 "   moho.prop_methods.FallDown(tree):Whack(1, 0, 0, 0.25, true)"
                                 "   EM.Destroy(self)"
                                 " end");
    REQUIRE(w.run("hit = 0 hit_kind = ''"
                  " shot = EM.CreateProjectile(shooter, '/shell', 0, 1, 0)"
                  " PM.SetBallisticAcceleration(shot, 0) PM.SetVelocity(shot, 35, 0, 0)"));
    tick_until([&] { w.sim.tick(); }, "the shell hits the target", 40,
               [&] { return w.number("hit") != 0; });
    REQUIRE(w.text("hit_kind") == "Unit");
    const osc::sim::Vector3 up = osc::sim::quat_rotate(tree.orientation(), {0.0f, 1.0f, 0.0f});
    CHECK(up.x == Catch::Approx(std::sin(0.25f)));
}

TEST_CASE("A beam deals its damage at its place in the entity walk, after its unit's step",
          "[tick-phases][walk]") {
    const bool beam_first = GENERATE(false, true);
    Phases w;
    Unit& launcher = w.make("launcher", "tank", 1, 100.0f, 100.0f);
    Weapon& gun = w.arm(launcher, nullptr);
    w.make("shooter", "tank", 1, 90.0f, 110.0f);
    give_box(w.make("target", "tank", 1, 100.0f, 110.0f));
    // As retail's Unit.lua answers (none is no collision, as Moho's)
    REQUIRE(w.run("function target:OnCollisionCheck(other) return true end"));
    lua_State* L = w.state.raw();
    lua_newtable(L);
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, &gun);
    lua_rawset(L, -3);
    lua_pushstring(L, "unit");
    lua_getglobal(L, "launcher");
    lua_rawset(L, -3);
    lua_setglobal(L, "gun");
    w.projectile_class("/shell", "OnImpact = function(self, kind, other)"
                                 "   shell = GetGameTick() after_beam = beamed == shell"
                                 "   EM.Destroy(self)"
                                 " end");
    const auto beam = [&] {
        REQUIRE(w.run("beamed = 0 beam = setmetatable({OnImpact = function(self, kind, other)"
                      "   beamed = GetGameTick()"
                      " end}, {__index = moho.CollisionBeamEntity})"
                      " moho.CollisionBeamEntity.__init(beam, {Weapon = gun,"
                      "   CollisionCheckInterval = 0})"
                      " moho.CollisionBeamEntity.Enable(beam)"));
    };
    const auto shoot = [&] {
        REQUIRE(w.run("shell = 0 after_beam = false"
                      " shot = EM.CreateProjectile(shooter, '/shell', 0, 1, 0)"
                      " PM.SetBallisticAcceleration(shot, 0) PM.SetVelocity(shot, 35, 0, 0)"));
    };
    if (beam_first) {
        beam();
        shoot();
    } else {
        shoot();
        beam();
    }
    tick_until([&] { w.sim.tick(); }, "the shell hits the target", 40,
               [&] { return w.number("shell") != 0; });
    REQUIRE(w.number("beamed") == w.number("shell"));
    INFO("beam_first " << beam_first);
    CHECK(w.run(std::string("assert(after_beam == ") + (beam_first ? "true" : "false") + ")"));
}

namespace {

struct BeamScene : Phases {
    Weapon* gun = nullptr;

    BeamScene() {
        Unit& launcher = make("launcher", "tank", 1, 100.0f, 100.0f);
        gun = &arm(launcher, nullptr);
        make("shooter", "tank", 1, 90.0f, 110.0f);
        give_box(make("target", "tank", 1, 100.0f, 110.0f));
        REQUIRE(run("function target:OnCollisionCheck(other) return true end"
                    " Beam = moho.CollisionBeamEntity struck = {} started = 0"));
        lua_State* L = state.raw();
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, gun);
        lua_rawset(L, -3);
        lua_pushstring(L, "unit");
        lua_getglobal(L, "launcher");
        lua_rawset(L, -3);
        lua_setglobal(L, "gun");
    }

    osc::sim::Entity& beam(int interval, const std::string& on_enable,
                           const std::string& on_impact = "") {
        REQUIRE(run("beam = setmetatable({OnImpact = function(self, kind, other)"
                    "   table.insert(struck, tostring(GetGameTick())) " +
                    on_impact + " end, OnEnable = function(self) " + on_enable +
                    " end}, {__index = Beam})"
                    " Beam.__init(beam, {Weapon = gun, CollisionCheckInterval = " +
                    std::to_string(interval) + "})"));
        lua_State* L = state.raw();
        lua_getglobal(L, "beam");
        lua_pushstring(L, "_c_object");
        lua_rawget(L, -2);
        auto* e = static_cast<osc::sim::Entity*>(lua_touserdata(L, -1));
        lua_settop(L, 0);
        REQUIRE(e);
        return *e;
    }

    std::vector<int> struck_since(int from) {
        REQUIRE(run("listed = table.concat(struck, ' ')"));
        std::istringstream in(text("listed"));
        std::vector<int> out;
        for (int t = 0; in >> t;) {
            out.push_back(t - from);
        }
        return out;
    }
};

} // namespace

TEST_CASE("A beam enabled with SetBeamFx's check checks at once, and again in its next step",
          "[tick-phases][walk]") {
    const bool checks = GENERATE(false, true);
    const bool stepped = GENERATE(false, true);
    CAPTURE(checks, stepped);
    BeamScene w;
    // The shell enables it: made before the beam, ahead of the beam's step; made after, behind it
    w.projectile_class("/shell", "OnImpact = function(self, kind, other)"
                                 "   started = GetGameTick() Beam.Enable(beam) EM.Destroy(self)"
                                 " end");
    const auto shoot = [&] {
        REQUIRE(w.run("shot = EM.CreateProjectile(shooter, '/shell', 0, 1, 0)"
                      " PM.SetBallisticAcceleration(shot, 0) PM.SetVelocity(shot, 35, 0, 0)"));
    };
    if (!stepped) {
        shoot();
    }
    w.beam(2, std::string("Beam.SetBeamFx(self, {}, ") + (checks ? "true" : "false") + ")");
    if (stepped) {
        shoot();
    }
    tick_until([&] { w.sim.tick(); }, "the shell enables the beam", 40,
               [&] { return w.number("started") != 0; });
    for (int i = 0; i < 7; ++i) {
        w.sim.tick();
    }
    std::vector<int> expected = stepped ? std::vector<int>{1, 4, 7} : std::vector<int>{0, 3, 6};
    if (checks) {
        expected.insert(expected.begin(), 0);
    }
    CHECK(w.struck_since(static_cast<int>(w.number("started"))) == expected);
}

TEST_CASE("SetBeamFx's check on a beam already on leaves its countdown as it was",
          "[tick-phases][walk]") {
    const bool checks = GENERATE(false, true);
    CAPTURE(checks);
    BeamScene w;
    const osc::sim::Entity& beam = w.beam(4, "");
    REQUIRE(w.run("Beam.Enable(beam)"));
    w.sim.tick();
    const auto first = static_cast<int>(w.sim.tick_count());
    w.sim.tick();
    REQUIRE(w.struck_since(first) == std::vector<int>{0});
    REQUIRE(beam.beam_setup().check_clock == 3);
    REQUIRE(w.run(std::string("Beam.SetBeamFx(beam, {}, ") + (checks ? "true" : "false") + ")"));
    CHECK(beam.beam_setup().check_clock == 3);
    for (int i = 0; i < 4; ++i) {
        w.sim.tick();
    }
    CHECK(w.struck_since(first) == (checks ? std::vector<int>{0, 1, 5} : std::vector<int>{0, 5}));
}

TEST_CASE("A beam's OnImpact during SetBeamFx's check may destroy the beam or its launcher",
          "[tick-phases][walk]") {
    const std::string gone = GENERATE("", "self", "launcher");
    CAPTURE(gone);
    BeamScene w;
    w.beam(0, "Beam.SetBeamFx(self, {}, true)", gone.empty() ? "" : "EM.Destroy(" + gone + ")");
    REQUIRE(w.run("ForkThread(function() started = GetGameTick() Beam.Enable(beam) end)"));
    for (int i = 0; i < 3; ++i) {
        w.sim.tick();
    }
    const std::vector<int> struck = w.struck_since(static_cast<int>(w.number("started")));
    CHECK(struck == (gone.empty() ? std::vector<int>{0, 0, 1, 2} : std::vector<int>{0}));
}

TEST_CASE("A downed aircraft's OnImpact runs in its own step: a shot it makes moves that tick",
          "[tick-phases][walk]") {
    Phases w;
    Unit& plane = w.make("plane", "tank", 1, 100.0f, 100.0f);
    REQUIRE(w.run("made = 0 made_y = 0"
                  " function plane:OnImpact(kind)"
                  "   made = GetGameTick()"
                  "   shot = EM.CreateProjectile(self, '/shell', 0, 5, 0)"
                  "   PM.SetBallisticAcceleration(shot, 0)"
                  "   PM.SetCollideSurface(shot, false)"
                  "   PM.SetVelocity(shot, 0, 20, 0)"
                  "   made_y = EM.GetPosition(shot)[2]"
                  " end"));
    w.projectile_class("/shell", "");
    plane.set_layer("Air");
    plane.set_motion_type("RULEUMT_Air"); // a flier: only one falls (Moho's CalcMoveAir)
    plane.set_position({100.0f, 11.0f, 100.0f});
    plane.place_now();
    plane.begin_dying();
    tick_until([&] { w.sim.tick(); }, "the plane's OnImpact makes its shot", 40,
               [&] { return w.number("made") != 0; });
    REQUIRE(w.run("shot_y = EM.GetPosition(shot)[2]"));
    CHECK(w.number("shot_y") == Catch::Approx(w.number("made_y") + 2.0f));
}

TEST_CASE("An entity attached to a unit pushed out of another's way follows the push",
          "[tick-phases][walk]") {
    Phases w;
    Unit& still = w.make("still", "tank", 1, 100.0f, 100.0f);
    Unit& pushed = w.make("pushed", "tank", 1, 100.5f, 100.0f);
    for (Unit* u : {&still, &pushed}) {
        u->set_max_speed(5.0f);
        give_box(*u);
    }
    script_entity(w, "rider");
    REQUIRE(w.run("EM.AttachTo(rider, pushed, -1)"));
    w.sim.tick();
    w.sim.tick();
    REQUIRE(pushed.position().x != Catch::Approx(100.5f));
    CHECK(lua_x(w, "rider") == Catch::Approx(pushed.position().x));
}

namespace {

struct Recon : Phases {
    int armies;

    explicit Recon(int count) : armies(count) {
        for (int a = 2; a < count; ++a) {
            const std::string name = "ARMY_" + std::to_string(a + 1);
            sim.add_army(name, name);
        }
        sim.set_fog_of_war("explored");
        REQUIRE(run("gone = {} BlipClass = setmetatable({OnDestroy = function(self)"
                    "   table.insert(gone, GetGameTick())"
                    " end}, {__index = moho.blip_methods}) BlipClass.__index = BlipClass"
                    " function import(path) return {Blip = BlipClass} end"));
        for (int a = 0; a < count; ++a) {
            brain(("B" + std::to_string(a)).c_str(), a);
        }
    }

    Unit& eye(const char* global, int army, f32 x, f32 z, const char* intel, f32 radius) {
        Unit& u = make(global, "tank", army + 1, x, z);
        u.add_intel(intel, radius);
        u.set_intel_radius(intel, radius);
        u.enable_intel(intel);
        return u;
    }

    int turn_after(int tick, int army) const {
        const int from = std::max(tick, 1);
        return from + ((army - from) % armies + armies) % armies;
    }

    void tick_to(int tick) {
        while (static_cast<int>(sim.tick_count()) < tick) {
            sim.tick();
        }
    }

    std::vector<int> ticks(const char* global) {
        REQUIRE(run(std::string("listed = '' for _, t in ipairs(") + global +
                    ") do listed = listed .. t .. ' ' end"));
        std::istringstream in(text("listed"));
        std::vector<int> out;
        for (int t = 0; in >> t;) {
            out.push_back(t);
        }
        return out;
    }
};

} // namespace

TEST_CASE("An army hears OnIntelChange only in its recon tick, when the tick modulo the army "
          "count is its index",
          "[tick-phases][recon]") {
    const int armies = GENERATE(2, 3, 4);
    const int viewer = GENERATE_COPY(range(0, armies));
    Recon w(armies);
    w.eye("eye", viewer, 100.0f, 100.0f, "Vision", 20.0f);
    const int rival = (viewer + 1) % armies;
    REQUIRE(w.run("made = {} seen = {} B" + std::to_string(viewer) +
                  ".OnIntelChange = function(self, blip, kind, on)"
                  "   if kind == 'LOSNow' and on then table.insert(seen, GetGameTick()) end"
                  " end"
                  " ForkThread(function()"
                  "   for i = 1, " +
                  std::to_string(2 * armies) +
                  " do"
                  "     CreateUnit('tank', " +
                  std::to_string(rival + 1) +
                  ", 94 + 1.5 * i, 10, 105)"
                  "     table.insert(made, GetGameTick())"
                  "     WaitTicks(1)"
                  "   end"
                  " end)"));
    w.tick_to(4 * armies);
    std::vector<int> expected;
    for (const int made : w.ticks("made")) {
        expected.push_back(w.turn_after(made, viewer));
    }
    REQUIRE(expected.size() == static_cast<size_t>(2 * armies));
    CHECK(w.ticks("seen") == expected);
}

TEST_CASE("An army's recon tick meets the units it sees by their army, then as made",
          "[tick-phases][recon]") {
    Recon w(3);
    w.eye("eye", 0, 100.0f, 100.0f, "Vision", 20.0f);
    w.make("third", "tank", 3, 105.0f, 100.0f);
    w.make("second", "tank", 2, 95.0f, 100.0f);
    REQUIRE(w.run("met = {} B0.OnIntelChange = function(self, blip, kind, on)"
                  "   if kind == 'LOSNow' and on then"
                  "     table.insert(met, blip:GetSource() == third and 3 or 2)"
                  "   end"
                  " end"));
    w.tick_to(7);
    CHECK(w.ticks("met") == std::vector<int>{2, 3});
}

TEST_CASE("IsSeenNow and the UI read their army's last recon tick, not where the unit is now",
          "[tick-phases][recon]") {
    const int armies = GENERATE(2, 3);
    const int viewer = GENERATE_COPY(range(0, armies));
    Recon w(armies);
    w.eye("eye", viewer, 100.0f, 100.0f, "Vision", 20.0f);
    const osc::sim::EntityId tank =
        w.make("tank", "tank", (viewer + 1) % armies + 1, 105.0f, 100.0f).entity_id();
    const int away = w.turn_after(2 * armies + 1, (viewer + 1) % armies);
    const int back = away + 2 * armies + 1;
    const int last = back + 2 * armies;
    REQUIRE(w.run("at = {} reads = {} ForkThread(function()"
                  "   local blip = tank:GetBlip(" +
                  std::to_string(viewer + 1) +
                  ")"
                  "   while GetGameTick() < " +
                  std::to_string(last) +
                  " do"
                  "     local t = GetGameTick()"
                  "     if t == " +
                  std::to_string(away) +
                  " then Warp(tank, {200, 10, 200}) end"
                  "     if t == " +
                  std::to_string(back) +
                  " then Warp(tank, {105, 10, 100}) end"
                  "     if blip == nil then blip = tank:GetBlip(" +
                  std::to_string(viewer + 1) +
                  ") end"
                  "     table.insert(at, t)"
                  "     table.insert(reads, (blip and blip:IsSeenNow(" +
                  std::to_string(viewer + 1) +
                  ")) and 1 or 0)"
                  "     WaitTicks(1)"
                  "   end"
                  " end)"));
    const auto in_sight_after = [&](int t) {
        const int recon = t - ((t - viewer) % armies + armies) % armies;
        return recon >= 1 && (recon < away || recon >= back);
    };
    std::vector<int> drawn;
    std::vector<int> drawn_expected;
    while (static_cast<int>(w.sim.tick_count()) <= last) {
        w.sim.tick();
        osc::sim::WorldSnapshot snap;
        osc::sim::capture_world(w.sim, snap);
        const osc::sim::EntityRecord* r = snap.find(tank);
        drawn.push_back(r && ((r->los_now >> viewer) & 1u) != 0 ? 1 : 0);
        drawn_expected.push_back(in_sight_after(static_cast<int>(w.sim.tick_count())) ? 1 : 0);
    }
    std::vector<int> expected;
    for (const int t : w.ticks("at")) {
        expected.push_back(in_sight_after(t - 1) ? 1 : 0);
    }
    CHECK(w.ticks("reads") == expected);
    CHECK(drawn == drawn_expected);
}

TEST_CASE("A jammer's fakes are made, and known fake, only in the recon tick of the army that "
          "holds them, the cycle after its blip",
          "[tick-phases][recon]") {
    const int armies = GENERATE(2, 3);
    const int viewer = GENERATE_COPY(range(0, armies));
    Recon w(armies);
    Unit& radar = w.eye("radar", viewer, 100.0f, 100.0f, "Radar", 80.0f);
    const int rival = (viewer + 1) % armies;
    const int made = w.turn_after(2 * armies + 1, rival);
    w.tick_to(made - 1);
    Unit& jammer = w.make("jammer", "tank", rival + 1, 120.0f, 100.0f);
    jammer.set_jammer(2, 5.0f, 10.0f);
    jammer.add_intel("Jammer", 0.0f);
    jammer.enable_intel("Jammer");
    const osc::sim::EntityId id = jammer.entity_id();
    int blip = 0;
    int fakes = 0;
    const auto note_blip_and_fakes = [&] {
        w.sim.tick();
        const auto* recon = w.sim.entity_recon(id);
        if (blip == 0 && recon && (*recon)[static_cast<size_t>(viewer)].radar) {
            blip = static_cast<int>(w.sim.tick_count());
        }
        if (!w.sim.held_fakes(viewer).empty()) {
            fakes = static_cast<int>(w.sim.tick_count());
        }
    };
    tick_until(note_blip_and_fakes, "the viewer holds the jammer's fakes", 6 * armies,
               [&] { return fakes != 0; });
    const int first = w.turn_after(made, viewer);
    CHECK(blip == first);
    CHECK(fakes == first + armies);

    const int omni = w.turn_after(fakes + 1, rival);
    w.tick_to(omni - 1);
    radar.add_intel("Omni", 80.0f);
    radar.enable_intel("Omni");
    int known = 0;
    int hidden = 0;
    const auto note_known_and_hidden = [&] {
        w.sim.tick();
        const auto held = w.sim.held_fakes(viewer);
        if (known == 0 && !held.empty() &&
            std::all_of(held.begin(), held.end(), [](const auto& f) { return f.known_fake; })) {
            known = static_cast<int>(w.sim.tick_count());
        }
        osc::sim::WorldSnapshot snap;
        osc::sim::capture_world(w.sim, snap);
        if (hidden == 0 &&
            std::none_of(snap.fake_blips.begin(), snap.fake_blips.end(),
                         [&](const osc::sim::FakeBlipRecord& f) { return f.viewer == viewer; })) {
            hidden = static_cast<int>(w.sim.tick_count());
        }
    };
    tick_until(note_known_and_hidden, "the viewer knows the fakes fake and the snapshot drops them",
               4 * armies, [&] { return known != 0 && hidden != 0; });
    CHECK(known == w.turn_after(omni, viewer));
    CHECK(hidden == known);
}

TEST_CASE("A unit destroyed in a tick lights its army's recon tick until it goes, and its blip "
          "goes in the next recon tick of the army that holds it",
          "[tick-phases][recon]") {
    const int armies = GENERATE(2, 3);
    const int viewer = GENERATE_COPY(range(0, armies));
    const int rival = (viewer + 1) % armies;
    Recon w(armies);
    w.eye("eye", viewer, 100.0f, 100.0f, "Vision", 20.0f);
    w.eye("x", rival, 110.0f, 100.0f, "Vision", 25.0f);
    w.make("y", "tank", viewer + 1, 88.0f, 100.0f);
    const int doomed = w.turn_after(3 * armies, rival);
    REQUIRE(w.run("lost = 0 B" + std::to_string(rival) +
                  ".OnIntelChange = function(self, blip, kind, on)"
                  "   if kind == 'LOSNow' and not on and blip:GetSource() == y then"
                  "     lost = GetGameTick()"
                  "   end"
                  " end"
                  " reads = {} ForkThread(function()"
                  "   while GetGameTick() < " +
                  std::to_string(doomed) +
                  " do WaitTicks(1) end"
                  "   xb = x:GetBlip(" +
                  std::to_string(viewer + 1) +
                  ")"
                  "   EM.Destroy(x)"
                  "   for i = 0, " +
                  std::to_string(2 * armies) +
                  " do"
                  "     table.insert(reads, xb:IsSeenNow(" +
                  std::to_string(viewer + 1) +
                  ") and 1 or 0)"
                  "     WaitTicks(1)"
                  "   end"
                  " end)"));
    w.tick_to(doomed + 3 * armies);
    const int forgotten = w.turn_after(doomed, viewer);
    std::vector<int> expected;
    for (int t = doomed; t <= doomed + 2 * armies; ++t) {
        expected.push_back(t <= forgotten ? 1 : 0);
    }
    CHECK(w.ticks("reads") == expected);
    CHECK(w.ticks("gone") == std::vector<int>{forgotten});
    CHECK(w.number("lost") == static_cast<f32>(doomed + armies));
}

TEST_CASE("A unit's blip is one entity of its army's blip pool, which every army holding it shares "
          "and its own army has none of",
          "[tick-phases][recon][blip]") {
    Recon w(3);
    w.sim.set_alliance(1, 2, osc::sim::Alliance::Ally);
    w.eye("eye", 0, 100.0f, 100.0f, "Vision", 20.0f);
    w.make("t", "tank", 2, 105.0f, 100.0f);
    w.tick_to(7);
    CHECK(w.run("b = t:GetBlip(1)"
                " assert(b, 'no blip') assert(b == t:GetBlip(3), 'not shared')"
                " assert(t:GetBlip(2) == nil, 'its own army has one')"
                " assert(b:IsSeenNow(1) and b:IsSeenNow(3))"
                " assert(b:GetSource() == t and b:GetArmy() == 2)"
                " local id = tonumber(b:GetEntityId())"
                " assert(id == 806354944, tostring(id))"));
}

TEST_CASE("Blip ids go in the order an army's recon tick meets the units, and one given back is "
          "taken again only 99 ticks on",
          "[tick-phases][recon][blip]") {
    Recon w(2);
    w.eye("eye", 0, 100.0f, 100.0f, "Vision", 30.0f);
    REQUIRE(w.run("Plain.OnKilled = function(self) EM.Destroy(self) end"));
    w.make("ua", "tank", 2, 105.0f, 100.0f);
    w.make("ub", "tank", 2, 100.0f, 105.0f);
    w.make("uc", "tank", 2, 95.0f, 100.0f);
    const auto serial = [&](const std::string& unit) {
        REQUIRE(w.run("s = " + unit + ":GetBlip(1):GetEntityId()"));
        return std::stoll(w.text("s")) - 806354944;
    };
    w.tick_to(4);
    CHECK(serial("ua") == 0);
    CHECK(serial("ub") == 1);
    CHECK(serial("uc") == 2);
    REQUIRE(w.run("ub:Kill()"));
    w.tick_to(8);
    w.make("ud", "tank", 2, 100.0f, 95.0f);
    w.tick_to(12);
    CHECK(serial("ud") == 3);
    w.tick_to(120);
    w.make("ue", "tank", 2, 104.0f, 104.0f);
    w.tick_to(124);
    CHECK(serial("ue") == 1);
}

TEST_CASE("A blip outlives its unit's leaving sight, and goes in the recon tick of the last army "
          "that held it once the unit is dead",
          "[tick-phases][recon][blip]") {
    Recon w(3);
    w.eye("e0", 0, 100.0f, 100.0f, "Vision", 20.0f);
    w.eye("e2", 2, 110.0f, 100.0f, "Vision", 20.0f);
    w.make("t", "tank", 2, 105.0f, 100.0f);
    REQUIRE(w.run("Plain.OnKilled = function(self) EM.Destroy(self) end"));
    w.tick_to(7);
    REQUIRE(w.run("b = t:GetBlip(1) assert(b and b == t:GetBlip(3))"
                  " Warp(t, {200, 10, 200})"));
    w.tick_to(11);
    CHECK(w.run("assert(t:GetBlip(1) == nil and t:GetBlip(3) == nil)"
                " assert(not b:BeenDestroyed() and not b:IsSeenNow(1) and not b:IsSeenNow(3))"
                " Warp(t, {105, 10, 100})"));
    w.tick_to(15);
    CHECK(w.run("assert(t:GetBlip(1) == b and t:GetBlip(3) == b)"));
    const int doomed = w.turn_after(16, 1);
    REQUIRE(w.run("ForkThread(function()"
                  "   while GetGameTick() < " +
                  std::to_string(doomed) +
                  " do WaitTicks(1) end"
                  "   t:Kill()"
                  " end)"));
    w.tick_to(doomed + 6);
    CHECK(w.ticks("gone") == std::vector<int>{doomed + 2});
    CHECK(w.run("assert(b:BeenDestroyed() and b:GetSource() == nil)"));
}

TEST_CASE("A structure's blip stays after it dies unseen, maybe dead, until its army sees the "
          "place",
          "[tick-phases][recon][blip]") {
    Recon w(2);
    w.eye("eye", 0, 100.0f, 100.0f, "Vision", 20.0f);
    w.make("s", "block", 2, 110.0f, 100.0f);
    REQUIRE(w.run("Plain.OnKilled = function(self) EM.Destroy(self) end"));
    w.tick_to(5);
    REQUIRE(w.run("b = s:GetBlip(1) assert(b and b:IsSeenNow(1) and b:IsSeenEver(1))"
                  " Warp(eye, {200, 10, 200})"));
    w.tick_to(9);
    CHECK(w.run("assert(s:GetBlip(1) == b and not b:IsSeenNow(1) and b:IsSeenEver(1))"
                " assert(not b:IsMaybeDead(1))"
                " s:Kill()"));
    w.tick_to(13);
    CHECK(w.run("assert(not b:BeenDestroyed() and b:IsMaybeDead(1) and b:IsSeenEver(1))"
                " Warp(eye, {100, 10, 100})"));
    w.tick_to(17);
    CHECK(w.run("assert(b:BeenDestroyed())"));
}

TEST_CASE("A unit without VISIBLETORECON is given no blip and hears no OnDetectedBy",
          "[tick-phases][recon][blip]") {
    Recon w(2);
    w.eye("eye", 0, 100.0f, 100.0f, "Vision", 20.0f);
    w.make("t", "tank", 2, 105.0f, 100.0f);
    w.make("m", "medic", 2, 95.0f, 100.0f);
    REQUIRE(w.run("met = {} Plain.OnDetectedBy = function(self, army)"
                  "   table.insert(met, self == t and 't' or 'm')"
                  " end"));
    w.tick_to(5);
    CHECK(w.run("assert(table.concat(met) == 't', table.concat(met))"
                " assert(t:GetBlip(1) and m:GetBlip(1) == nil)"));
}

TEST_CASE("A unit's Stopped event repaints its intel where it stands and starts its timers on "
          "that tick",
          "[tick-phases][recon]") {
    Recon w(2);
    Unit& eye = w.eye("eye", 0, 100.0f, 100.0f, "Radar", 45.0f);
    REQUIRE(w.run("stopped = 0 function eye:OnMotionHorzEventChange(new, old)"
                  "   if new == 'Stopped' then"
                  "     local at = EM.GetPosition(self)"
                  "     stopped, ax, ay, az = GetGameTick(), at[1], at[2], at[3]"
                  "   end"
                  " end"));
    Phases::drive_east(eye);
    tick_until([&] { w.sim.tick(); }, "the eye stops", 300,
               [&] { return w.number("stopped") != 0; });
    const osc::sim::IntelHandle& radar =
        eye.painted_intel().handles[static_cast<size_t>(osc::sim::IntelSource::Radar)];
    CHECK(radar.last_tick == static_cast<osc::u32>(w.number("stopped")));
    CHECK(radar.pos.x == w.number("ax"));
    CHECK(radar.pos.y == w.number("ay"));
    CHECK(radar.pos.z == w.number("az"));
}

TEST_CASE("A warp repaints the intel of what has no motion at once, and not of a unit with one",
          "[tick-phases][recon]") {
    const int kind = GENERATE(0, 1, 2);
    INFO((kind == 0 ? "a tank" : kind == 1 ? "a structure" : "a script entity"));
    Recon w(2);
    if (kind == 2) {
        auto owned = std::make_unique<osc::sim::Entity>();
        owned->set_position({100.0f, 10.0f, 100.0f});
        osc::sim::Entity* const marker = owned.get();
        const osc::sim::EntityId id = w.sim.entity_registry().register_entity(std::move(owned));
        auto& intel = w.sim.entity_intel(id);
        intel.army = 0;
        intel.sources["Radar"] = {45, true};
        lua_State* L = w.state.raw();
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, marker);
        lua_rawset(L, -3);
        lua_setglobal(L, "subject");
    } else {
        Unit& u = w.make("subject", kind == 0 ? "tank" : "block", 1, 100.0f, 100.0f);
        u.add_intel("Radar", 45.0f);
        u.set_intel_radius("Radar", 45.0f);
        u.enable_intel("Radar");
    }
    w.tick_to(10);
    const osc::map::IntelGrid& grid = w.sim.intel_grids()->grid(0, osc::map::IntelLayer::Radar);
    const std::vector<osc::i8> before = grid.cells();
    REQUIRE(w.run("Warp(subject, {105, 10, 100})"));
    CHECK((grid.cells() == before) == (kind == 0));
    const std::vector<osc::i8> warped = grid.cells();
    w.tick_to(13);
    CHECK(grid.cells() == warped);
}

TEST_CASE("A jammer's fakes are shared by the armies holding its blip, and its allies know them "
          "fake",
          "[tick-phases][recon][blip]") {
    Recon w(3);
    w.sim.set_alliance(1, 2, osc::sim::Alliance::Ally);
    w.eye("radar", 0, 100.0f, 100.0f, "Radar", 80.0f);
    Unit& jammer = w.make("j", "tank", 2, 120.0f, 100.0f);
    jammer.set_jammer(2, 5.0f, 10.0f);
    jammer.add_intel("Jammer", 0.0f);
    jammer.enable_intel("Jammer");
    w.tick_to(10);
    const auto enemy = w.sim.held_fakes(0);
    const auto ally = w.sim.held_fakes(2);
    REQUIRE(enemy.size() == 2);
    REQUIRE(ally.size() == 2);
    for (size_t i = 0; i < 2; ++i) {
        CHECK_FALSE(enemy[i].known_fake);
        CHECK(ally[i].known_fake);
        CHECK(enemy[i].position.x == ally[i].position.x);
        CHECK(enemy[i].position.z == ally[i].position.z);
    }
}

namespace {

void callbacks_module(Phases& w) {
    REQUIRE(
        w.run("modules = modules or {}"
              " modules['/lua/SimCallbacks.lua'] = {DoCallback = function(name, data, units)"
              "   _G[name](data, units)"
              " end}"
              " function import(path) return modules[path] or error('no module ' .. path) end"));
}

osc::sim::SimCallbackEntry callback(const char* name) {
    osc::sim::SimCallbackEntry cb;
    cb.func_name = name;
    return cb;
}

UnitCommand order(CommandType type, osc::sim::EntityId target_id) {
    UnitCommand c;
    c.type = type;
    c.target_id = target_id;
    return c;
}

} // namespace

TEST_CASE("A SimCallback runs before its beat's tick: GetGameTick is the last tick's",
          "[tick-phases][commands]") {
    Phases w;
    callbacks_module(w);
    REQUIRE(w.run("seen = 0 forked = 0"
                  " function Note()"
                  "   seen = GetGameTick()"
                  "   ForkThread(function() forked = GetGameTick() end)"
                  " end"));
    w.sim.tick();
    w.sim.tick();
    w.sim.submit_callback(callback("Note"));
    w.sim.tick();
    CHECK(w.number("seen") == 2.0f);
    CHECK(w.number("forked") == 3.0f);
    CHECK(w.sim.tick_count() == 3);
}

TEST_CASE("A Lua thread's IssueClearCommands ends a unit's task inside the call",
          "[tick-phases][commands]") {
    const std::string task = GENERATE("reclaim", "repair", "capture", "script");
    CAPTURE(task);
    Phases w;
    Unit& eng = w.make("eng", "tank", 1, 100.0f, 100.0f);
    eng.set_build_rate(10.0f);
    eng.set_max_build_distance(10.0f);
    REQUIRE(
        w.run("stopped = 0"
              " function Plain:OnStopReclaim() stopped = GetGameTick() end"
              " function Plain:OnStopBuild() stopped = GetGameTick() end"
              " function Plain:OnFailedCapture() stopped = GetGameTick() end"
              " function Plain:GetReclaimCosts() return 100, 0, 30 end"
              " Wait = {TaskTick = function() return 1 end,"
              "   OnDestroy = function() stopped = GetGameTick() end}"
              " Wait.__index = Wait"
              " modules = {['/lua/sim/tasks/Wait.lua'] = {Wait = Wait}}"
              " function import(path) return modules[path] or error('no module ' .. path) end"));
    if (task == "reclaim") {
        eng.add_category("RECLAIM");
        auto wreck = std::make_unique<osc::sim::Prop>();
        wreck->set_position({102.0f, 10.0f, 100.0f});
        wreck->reclaim_mass_max = 30.0f;
        wreck->reclaimable_category = true;
        const osc::sim::EntityId id = w.sim.entity_registry().register_entity(std::move(wreck));
        eng.push_command(order(CommandType::Reclaim, id), false);
    } else if (task == "repair" || task == "capture") {
        Unit& target = w.make("target", "t1", task == "repair" ? 1 : 2, 102.0f, 100.0f);
        target.set_health(5.0f);
        eng.push_command(order(task == "repair" ? CommandType::Repair : CommandType::Capture,
                               target.entity_id()),
                         false);
    } else {
        lua_State* L = w.state.raw();
        REQUIRE(w.run("args = {TaskName = 'Wait'}"));
        lua_getglobal(L, "args");
        UnitCommand script;
        script.type = CommandType::Script;
        const auto bytes = osc::sim::lua_to_bytes(L, -1);
        lua_pop(L, 1);
        REQUIRE(bytes);
        script.script_args = *bytes;
        eng.push_command(script, false);
    }
    const auto working = [&] {
        return eng.is_reclaiming() || eng.is_repairing() || eng.is_capturing() ||
               eng.has_script_task();
    };
    tick_until([&] { w.sim.tick(); }, "the engineer starts its task", 10, working);
    REQUIRE(w.number("stopped") == 0.0f);
    REQUIRE(w.run("cleared = 0 after = 0 ForkThread(function()"
                  "   IssueClearCommands({eng})"
                  "   cleared = GetGameTick()"
                  "   after = stopped"
                  " end)"));
    w.sim.tick();
    CHECK(w.number("cleared") > 0.0f);
    CHECK(w.number("after") == w.number("cleared"));
    CHECK_FALSE(working());
}

TEST_CASE("A reclaim, repair or capture under way ends as its order is moved to another target, "
          "and a reclaim or capture tells its script of the new focus",
          "[tick-phases][commands]") {
    const std::string task = GENERATE("reclaim", "repair", "capture");
    CAPTURE(task);
    Phases w;
    Unit& eng = w.make("eng", "tank", 1, 100.0f, 100.0f);
    eng.set_build_rate(10.0f);
    eng.set_max_build_distance(10.0f);
    REQUIRE(w.run("stopped = 0"
                  " function Plain:OnStopReclaim() stopped = GetGameTick() end"
                  " function Plain:OnStopBuild() stopped = GetGameTick() end"
                  " function Plain:OnFailedCapture() stopped = GetGameTick() end"
                  " function Plain:GetReclaimCosts() return 100, 0, 30 end"
                  " focused = 0"
                  " function Plain:OnAssignedFocusEntity() focused = focused + 1 end"));
    std::vector<osc::sim::EntityId> targets;
    for (const f32 x : {102.0f, 140.0f}) {
        if (task == "reclaim") {
            eng.add_category("RECLAIM");
            auto wreck = std::make_unique<osc::sim::Prop>();
            wreck->set_position({x, 10.0f, 100.0f});
            wreck->reclaim_mass_max = 30.0f;
            wreck->reclaimable_category = true;
            targets.push_back(w.sim.entity_registry().register_entity(std::move(wreck)));
        } else {
            Unit& target = w.make("target", "t1", task == "repair" ? 1 : 2, x, 100.0f);
            target.set_health(5.0f);
            targets.push_back(target.entity_id());
        }
    }
    UnitCommand work = order(task == "reclaim"  ? CommandType::Reclaim
                             : task == "repair" ? CommandType::Repair
                                                : CommandType::Capture,
                             targets[0]);
    work.command_id = 7;
    eng.push_command(work, false);
    const auto working = [&] {
        return eng.is_reclaiming() || eng.is_repairing() || eng.is_capturing();
    };
    tick_until([&] { w.sim.tick(); }, "the engineer starts its task", 10, working);
    REQUIRE(w.number("stopped") == 0.0f);

    osc::sim::SimCallbackEntry moved;
    moved.func_name = osc::sim::kSetCommandTargetCallback;
    moved.args["Command"] = 7.0;
    moved.args["Target"] = static_cast<double>(targets[1].key());
    moved.unit_ids = {eng.entity_id()};
    REQUIRE(w.run("now = GetGameTick() before = focused"));
    w.sim.run_sim_callback(moved);
    CHECK(w.number("stopped") == w.number("now"));
    CHECK(w.number("focused") - w.number("before") == (task == "repair" ? 0.0f : 1.0f));
    CHECK_FALSE(working());
    REQUIRE_FALSE(eng.command_queue().empty());
    CHECK(eng.command_queue().front().target_id == targets[1]);
}

namespace {

void command(Phases& w, const char* name) {
    w.sim.set_pause_holds(true);
    w.sim.schedule_callback(0, callback(name));
}

void player_stop(Phases& w, const Unit& unit) {
    UnitCommand stop;
    stop.type = CommandType::Stop;
    w.sim.set_human_input_active(true);
    w.sim.route_command({unit.entity_id()}, stop, true);
    w.sim.set_human_input_active(false);
}

} // namespace

TEST_CASE("A pause requested by a command of a beat stops that beat's tick",
          "[tick-phases][beats]") {
    Phases w;
    REQUIRE(w.run("ran = {} ForkThread(function()"
                  "   while true do table.insert(ran, GetGameTick()) WaitTicks(1) end"
                  " end)"));
    w.sim.tick();
    w.sim.tick();
    command(w, osc::sim::kRequestPauseCallback);
    for (int b = 0; b < 3; ++b) {
        w.sim.tick();
    }
    CHECK(w.sim.paused());
    CHECK(w.sim.tick_count() == 2);
    CHECK(w.sim.beat_count() == 5);
    CHECK(w.run("assert(table.getn(ran) == 2 and ran[2] == 2)"));
}

TEST_CASE("A Stop given to a building engineer while paused ends its build before the game resumes",
          "[tick-phases][beats]") {
    Phases w;
    Unit& eng = w.make("eng", "eng", 1, 100.0f, 100.0f);
    eng.add_category("ENGINEER");
    eng.set_build_rate(10.0f);
    eng.set_max_build_distance(10.0f);
    REQUIRE(w.run("started = 0 stopped = 0"
                  " function Plain:OnStartBuild() started = GetGameTick() end"
                  " function Plain:OnStopBuild() stopped = GetGameTick() end"));
    UnitCommand build;
    build.type = CommandType::BuildMobile;
    build.blueprint_id = "fac";
    build.target_pos = {104.0f, 10.0f, 100.0f};
    eng.push_command(build, false);
    tick_until([&] { w.sim.tick(); }, "the engineer starts its build", 20,
               [&] { return w.number("started") != 0; });
    REQUIRE(eng.build_target_id());
    command(w, osc::sim::kRequestPauseCallback);
    w.sim.tick();
    REQUIRE(w.sim.paused());
    const osc::u32 held = w.sim.tick_count();
    player_stop(w, eng);
    w.sim.tick();
    CHECK(w.sim.paused());
    CHECK(w.sim.tick_count() == held);
    CHECK(w.number("stopped") == static_cast<f32>(held));
    CHECK_FALSE(eng.build_target_id());
    CHECK(eng.command_queue().empty());
    command(w, osc::sim::kResumeCallback);
    w.sim.tick();
    CHECK_FALSE(w.sim.paused());
    CHECK(w.sim.tick_count() == held + 1);
}

TEST_CASE("A unit a command destroys while paused hears OnDestroy in that beat",
          "[tick-phases][beats]") {
    Phases w;
    callbacks_module(w);
    const osc::sim::EntityId id = w.make("victim", "tank", 1, 100.0f, 100.0f).entity_id();
    REQUIRE(w.run("gone = -1 function Plain:OnDestroy() gone = GetGameTick() end"
                  " function Doom() EM.Destroy(victim) end"));
    w.sim.tick();
    command(w, osc::sim::kRequestPauseCallback);
    w.sim.tick();
    REQUIRE(w.sim.paused());
    const osc::u32 held = w.sim.tick_count();
    w.sim.submit_callback(callback("Doom"));
    w.sim.tick();
    CHECK(w.sim.paused());
    CHECK(w.sim.tick_count() == held);
    CHECK(w.number("gone") == static_cast<f32>(held));
    CHECK(w.sim.entity_registry().find(id) == nullptr);
}

TEST_CASE("A single step runs the tick of its beat, and the game stays paused",
          "[tick-phases][beats]") {
    Phases w;
    w.sim.tick();
    command(w, osc::sim::kRequestPauseCallback);
    w.sim.tick();
    REQUIRE(w.sim.paused());
    const osc::u32 held = w.sim.tick_count();
    command(w, osc::sim::kSingleStepCallback);
    w.sim.tick();
    CHECK(w.sim.tick_count() == held + 1);
    w.sim.tick();
    w.sim.tick();
    CHECK(w.sim.paused());
    CHECK(w.sim.tick_count() == held + 1);
}

TEST_CASE("After the game ends its beats apply commands and destroy without a tick",
          "[tick-phases][beats]") {
    Phases w;
    callbacks_module(w);
    w.make("victim", "tank", 1, 100.0f, 100.0f);
    REQUIRE(w.run("gone = -1 called = -1 function Plain:OnDestroy() gone = GetGameTick() end"
                  " function Doom() called = GetGameTick() EM.Destroy(victim) end"));
    w.sim.tick();
    w.sim.set_game_ended(true);
    w.sim.tick();
    REQUIRE(w.sim.game_over());
    const osc::u32 over = w.sim.tick_count();
    w.sim.submit_callback(callback("Doom"));
    w.sim.tick();
    w.sim.tick();
    CHECK(w.sim.tick_count() == over);
    CHECK(w.number("called") == static_cast<f32>(over));
    CHECK(w.number("gone") == static_cast<f32>(over));
}

TEST_CASE("Paused on a collection tick, each beat collects the Lua state", "[tick-phases][beats]") {
    Phases w;
    callbacks_module(w);
    REQUIRE(w.run("weak = setmetatable({}, {__mode = 'v'})"
                  " function Litter() weak[1] = {} end"));
    while (w.sim.tick_count() < 70) {
        w.sim.tick();
    }
    command(w, osc::sim::kRequestPauseCallback);
    w.sim.tick();
    REQUIRE(w.sim.paused());
    REQUIRE(w.sim.tick_count() == 70);
    w.sim.submit_callback(callback("Litter"));
    w.sim.tick();
    CHECK(w.run("assert(weak[1] == nil)"));
}

TEST_CASE("A source that leaves takes its pause with it", "[tick-phases][beats]") {
    Phases w;
    w.sim.begin_command_sources();
    w.sim.set_command_source(0, 0, true);
    w.sim.set_command_source(1, 1, true);
    w.sim.set_pause_holds(true);
    w.sim.request_pause(1);
    REQUIRE(w.sim.paused());
    w.sim.terminate_command_source(1);
    CHECK_FALSE(w.sim.paused());
}

TEST_CASE("The sim's beat is profiled as Sim::tick", "[tick-phases][beats]") {
    Phases w;
    auto& profiler = osc::Profiler::instance();
    profiler.set_enabled(true);
    profiler.begin_frame();
    w.sim.tick();
    const double us = profiler.frame_zone_us("Sim::tick");
    profiler.end_frame();
    profiler.set_enabled(false);
    CHECK(us > 0.0);
}

TEST_CASE("The Profiler's zones alone leave the sim's Lua unsampled", "[tick-phases][profile]") {
    // The render benchmark turns the Profiler on for its zones. The Lua
    // profile's hook runs on every Lua call and return, so only --profile
    // (lua_profile::set_enabled) attaches it: to the sim's state as it ticks,
    // and to each thread as it resumes.
    Phases w;
    REQUIRE(w.run("ForkThread(function()"
                  "  while true do"
                  "    local n = 0 for i = 1, 5000 do n = n + i end"
                  "    WaitTicks(1)"
                  "  end"
                  " end)"));
    auto& profiler = osc::Profiler::instance();
    profiler.set_enabled(true);
    profiler.begin_frame();
    const uint64_t before = osc::sim::lua_profile::total();
    w.sim.tick();
    CHECK(lua_gethook(w.state.raw()) == nullptr);
    CHECK(osc::sim::lua_profile::total() == before);

    osc::sim::lua_profile::set_enabled(true);
    w.sim.tick();
    osc::sim::lua_profile::set_enabled(false);
    profiler.end_frame();
    profiler.set_enabled(false);
    CHECK(lua_gethook(w.state.raw()) != nullptr);
    // the thread's 5,000 turns: samples, one per lua_profile::kInstructions
    CHECK(osc::sim::lua_profile::total() > before);
}

TEST_CASE("Two beats in a frame give the user two Sync tables", "[tick-phases][beats]") {
    Phases w;
    osc::lua::LuaState ui;
    REQUIRE(w.run("function ResetSyncTable() Sync = {} end ResetSyncTable()"
                  " ForkThread(function()"
                  "   while true do Sync.Tick = GetGameTick() WaitTicks(1) end"
                  " end)"));
    REQUIRE(ui.do_string("seen = ''"
                         " function OnSync() seen = seen .. tostring(Sync.Tick) .. ',' end")
                .ok());
    osc::lua::SyncQueue sync;
    w.sim.set_beat_observer(
        [&](const osc::sim::SimState& s) { sync.queue(s.lua_state(), ui.raw()); });
    w.sim.tick();
    w.sim.tick();
    for (int b = 0; b < 2; ++b) {
        sync.deliver(w.state.raw(), ui.raw());
    }
    lua_State* U = ui.raw();
    lua_getglobal(U, "seen");
    CHECK(std::string(lua_tostring(U, -1)) == "1,2,");
    lua_pop(U, 1);
}

TEST_CASE("Production reports reset before tick threads and survive paused beats",
          "[tick-phases][economy][banked]") {
    Phases w;
    Unit& producer = w.make("producer", "gen", 1, 100.0f, 100.0f);
    producer.economy().production_active = true;
    w.sim.tick();
    REQUIRE(producer.economy().energy_produced() == 5.0);
    // All four previous-tick components must disappear before Lua threads run.
    producer.economy().produced_mass = 2.0;
    producer.economy().reclaimed_mass = 3.0;
    producer.economy().reclaimed_energy = 7.0;
    REQUIRE(w.run("seen_mass = -1 seen_energy = -1 ForkThread(function()"
                  " local e = producer:GetEconData()"
                  " seen_mass = e.massProduced seen_energy = e.energyProduced end)"));
    command(w, osc::sim::kRequestPauseCallback);
    w.sim.tick();
    REQUIRE(w.sim.paused());
    CHECK(producer.economy().mass_produced() == 5.0);
    CHECK(producer.economy().energy_produced() == 12.0);
    CHECK(w.number("seen_mass") == -1.0f);
    command(w, osc::sim::kResumeCallback);
    w.sim.tick();
    CHECK_FALSE(w.sim.paused());
    CHECK(w.number("seen_mass") == 0.0f);
    CHECK(w.number("seen_energy") == 0.0f);
    CHECK(producer.economy().mass_produced() == 0.0);
    CHECK(producer.economy().energy_produced() == 5.0);
}

TEST_CASE("A special action's script hears where the order aims as it comes up, and the next "
          "order starts in the same tick",
          "[tick-phases][special-action]") {
    // IAiCommandDispatchImpl's UNITCOMMAND_SpecialAction:
    // OnSpecialAction(location), the order's CAiTarget::GetTargetPosGun(false)
    // as a vector; no task follows, so the dispatch takes the order off and
    // dispatches the next at once
    Phases w;
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    const Unit& other = w.make("other", "tank", 2, 120.0f, 100.0f);
    REQUIRE(w.run("heard = 0 vector_mt = getmetatable(EM.GetPosition(tank))"
                  " function Plain:OnSpecialAction(location, ...)"
                  "   heard = heard + 1 extra = arg.n"
                  "   at_x, at_y, at_z = location[1], location[2], location[3]"
                  "   named = vector_mt ~= nil and getmetatable(location) == vector_mt"
                  "     and location.x == at_x and location.z == at_z"
                  " end"));
    UnitCommand action;
    action.type = CommandType::SpecialAction;
    action.target_pos = {110.0f, 10.0f, 105.0f};
    tank.push_command(action, false);
    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {150.0f, 10.0f, 100.0f};
    tank.push_command(move, false);
    w.sim.tick();
    CHECK(w.number("heard") == 1.0f);
    CHECK(w.number("extra") == 0.0f);
    CHECK(w.number("at_x") == 110.0f);
    CHECK(w.number("at_y") == 10.0f);
    CHECK(w.number("at_z") == 105.0f);
    CHECK(w.run("assert(named, 'location is no vector')"));
    REQUIRE(tank.command_queue().size() == 1);
    CHECK(tank.command_queue().front().type == CommandType::Move);
    CHECK(tank.command_queue().front().begun);
    w.sim.tick();
    CHECK(w.number("heard") == 1.0f);

    // At a unit: its target point
    tank.push_command(order(CommandType::SpecialAction, other.entity_id()), true);
    w.sim.tick();
    CHECK(w.number("heard") == 2.0f);
    const osc::sim::Vector3 aim = other.target_point(-1);
    CHECK(w.number("at_x") == Catch::Approx(aim.x));
    CHECK(w.number("at_y") == Catch::Approx(aim.y));
    CHECK(w.number("at_z") == Catch::Approx(aim.z));
    CHECK(tank.command_queue().empty());
}

TEST_CASE("A weapon holds a target off its layers till its next check, not firing at it",
          "[tick-phases]") {
    Phases w;
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    const Unit& rival = w.make("rival", "tank", 2, 115.0f, 100.0f);
    REQUIRE(w.run("fired = 0 gun = {OnFire = function() fired = fired + 1 end}"));
    Weapon& gun = w.arm(tank, "gun");
    gun.rate_of_fire = 10.0f;
    tick_until([&] { w.sim.tick(); }, "the gun fires", 10, [&] { return w.number("fired") != 0; });
    REQUIRE(gun.target_entity_id == rival.entity_id());

    gun.fire_target_layer_caps = osc::sim::parse_layer_caps("Air");
    gun.target_check_period = 1000;
    gun.target_check_clock = 1000;
    const f32 fired = w.number("fired");
    for (int t = 0; t < 5; ++t) {
        w.sim.tick();
    }
    CHECK(gun.target_entity_id == rival.entity_id());
    CHECK(w.number("fired") == fired);
}

TEST_CASE("A capture, a wait for a ferry and a carrier landing make their target the unit's "
          "focus as the order comes up",
          "[tick-phases][focus]") {
    // CUnitCaptureTask's, CUnitWaitForFerryTask's and CUnitCarrierLand's
    // constructors (Unit::SetFocusEntity): OnAssignedFocusEntity, self alone,
    // in the tick the order comes up, before the task's first step
    Phases w;
    Unit& eng = w.make("eng", "tank", 1, 100.0f, 100.0f);
    eng.set_build_rate(10.0f);
    eng.set_max_build_distance(10.0f);
    REQUIRE(w.run("heard = ''"
                  " function Plain:OnAssignedFocusEntity(...)"
                  "   heard = heard .. 'focus ' .. arg.n .. ' '"
                  " end"
                  " function Plain:OnStartCapture() heard = heard .. 'start ' end"));
    SECTION("a capture") {
        const Unit& target = w.make("target", "t1", 2, 102.0f, 100.0f);
        eng.push_command(order(CommandType::Capture, target.entity_id()), false);
        w.sim.tick();
        CHECK(w.text("heard").rfind("focus 0 ", 0) == 0);
        tick_until([&] { w.sim.tick(); }, "the capture starts", 10,
                   [&] { return eng.is_capturing(); });
        CHECK(w.text("heard") == "focus 0 start ");
    }
    SECTION("a wait at a ferry beacon") {
        Unit& beacon = w.make("beacon", "block", 1, 120.0f, 100.0f);
        beacon.add_category("FERRYBEACON");
        eng.push_command(order(CommandType::WaitForFerry, beacon.entity_id()), false);
        w.sim.tick();
        CHECK(w.text("heard") == "focus 0 ");
        w.sim.tick();
        CHECK(w.text("heard") == "focus 0 ");
    }
    SECTION("a landing on a carrier") {
        // This one has no room: the landing still began, and then ends
        Unit& carrier = w.make("carrier", "tank", 1, 110.0f, 100.0f);
        carrier.add_category("CARRIER");
        eng.push_command(order(CommandType::TransportLoad, carrier.entity_id()), false);
        w.sim.tick();
        CHECK(w.text("heard") == "focus 0 ");
        CHECK(eng.command_queue().empty());
    }
}

TEST_CASE("A capture picks a target point on its target before its script hears the focus; a "
          "guard handing one out picks one more first, in the tick it hands it out",
          "[tick-phases][focus][targetpoints]") {
    const bool by_guard = GENERATE(false, true);
    const bool boned = GENERATE(false, true);
    CAPTURE(by_guard, boned);
    const osc::sim::BoneData bones = osc::test::two_target_bones();
    struct Draws {
        osc::sim::SimRandom* rng = nullptr;
        std::string seq;
    } draws;
    Phases w;
    w.sim.random().set_mt19937(true);
    w.sim.random().seed(1);
    draws.rng = &w.sim.random();
    w.sim.random().set_draw_hook(
        +[](void* ctx, osc::u64) {
            auto& d = *static_cast<Draws*>(ctx);
            d.seq += d.rng->caller() ? 'l' : 'e';
        },
        &draws);
    Unit& eng = w.make("eng", "eng", 1, 100.0f, 100.0f);
    eng.set_build_rate(10.0f);
    eng.set_max_build_distance(10.0f);
    eng.add_category("REPAIR");
    Unit& prize = w.make("prize", "t1", 2, 102.0f, 100.0f);
    if (boned) {
        prize.set_bone_data(&bones);
    }
    REQUIRE(w.run("heard = ''"
                  " function Plain:OnAssignedFocusEntity()"
                  "   heard = heard .. 'focus '"
                  "   Random()"
                  " end"));
    UnitCommand first =
        order(by_guard ? CommandType::Guard : CommandType::Capture, prize.entity_id());
    first.command_id = 1;
    if (by_guard) {
        Unit& ward = w.make("ward", "eng", 1, 100.0f, 102.0f);
        ward.set_focus_entity_id(prize.entity_id());
        first.target_id = ward.entity_id();
    }
    eng.push_command(first, false);
    bool ticked = false;
    tick_until(
        [&] {
            draws.seq.clear();
            w.sim.tick();
            ticked = true;
        },
        "the capture is made", 10,
        [&] {
            const auto& q = eng.command_queue();
            return ticked && !q.empty() && q.front().type == CommandType::Capture;
        });
    const std::string picks = boned ? (by_guard ? "ee" : "e") : "";
    CHECK(draws.seq == picks + "l");
    const std::string heard = w.text("heard");
    CHECK_FALSE(heard.empty());
    draws.seq.clear();
    w.sim.tick();
    w.sim.tick();
    CHECK(draws.seq.empty());
    CHECK(w.text("heard") == heard);
}

TEST_CASE("Units capturing one unit share the work: each tick paid adds its count of captors",
          "[tick-phases][capture]") {
    // Moho's CUnitCaptureTask (faf-re 0x006043E0): each captor's script gives
    // the costs (here 2 s and 10 energy: 20 ticks alone, half an energy a
    // tick); each tick a captor is paid its share, its progress goes up by the
    // target's count of captors (CaptorCount), and the task's end takes the
    // captor off that count (DoCallback(false))
    Phases w;
    osc::sim::ArmyBrain& army = *w.sim.get_army(0);
    army.set_extra_storage(0.0, 1000.0);
    army.set_stored_resources(0.0, 500.0);
    REQUIRE(
        w.run("heard = '' started = nil handover = true"
              " function hear(u, what, other)"
              "   heard = heard .. u.tag .. ' ' .. what .. ' ' .. (other and other.tag or 'nil')"
              "     .. ' ' .. (GetGameTick() - started) .. '; '"
              " end"
              " function Plain:GetCaptureCosts(target) return 2, 10, 0 end"
              " function Plain:OnStartCapture(t) started = started or GetGameTick() end"
              " function Plain:OnStopCapture(t) hear(self, 'stop', t) end"
              " function Plain:OnFailedCapture(t) hear(self, 'failed', t) end"
              " function Plain:OnFailedBeingCaptured(c) hear(self, 'lost', c) end"
              " function Plain:OnCaptured(c)"
              "   hear(self, 'captured', c) if handover then EM.Destroy(self) end"
              " end"));
    const osc::sim::EntityId target = w.make("target", "t1", 2, 100.0f, 100.0f).entity_id();
    Unit& a = w.make("a", "tank", 1, 102.0f, 100.0f);
    Unit& b = w.make("b", "tank", 1, 98.0f, 100.0f);
    REQUIRE(w.run("target.tag = 'T' a.tag = 'A' b.tag = 'B'"));
    const auto being_captured = [&] {
        const osc::sim::Entity* e = w.sim.entity_registry().find(target);
        return e && !e->destroyed() && static_cast<const Unit*>(e)->is_being_captured();
    };
    const auto capture = [&](std::initializer_list<Unit*> units) {
        for (Unit* u : units) u->push_command(order(CommandType::Capture, target), false);
        tick_until([&] { w.sim.tick(); }, "the capture starts", 5, being_captured);
    };
    const auto captured = [&] { return w.text("heard").find("T captured") != std::string::npos; };

    SECTION("alone, it takes 20 ticks") {
        capture({&a});
        tick_until([&] { w.sim.tick(); }, "the capture completes", 30, captured);
        CHECK(w.text("heard") == "A stop T 20; T captured A 20; ");
        CHECK(army.economy().energy.stored == Catch::Approx(490.0));
    }
    SECTION("two together take 10, paying the same between them") {
        capture({&a, &b});
        tick_until([&] { w.sim.tick(); }, "the capture completes", 30, captured);
        w.sim.tick();
        // Both complete in that tick: the second's target is gone (queued
        // for deletion) and hands over nothing
        const std::string heard = w.text("heard");
        CHECK(heard.find("A stop T 10; ") != std::string::npos);
        CHECK(heard.find("B stop T 10; ") != std::string::npos);
        CHECK(heard.find("T captured A 10; ") != std::string::npos);
        CHECK(heard.find("T captured B 10; ") != std::string::npos);
        CHECK(heard.find("failed") == std::string::npos);
        CHECK(army.economy().energy.stored == Catch::Approx(490.0));
    }
    SECTION("one of two stopping leaves the other capturing alone") {
        capture({&a, &b});
        for (int t = 0; t < 4; ++t) w.sim.tick();
        REQUIRE(w.run("IssueClearCommands({b})"));
        CHECK(being_captured());
        CHECK(w.text("heard") == "T lost B 4; B failed T 4; ");
        tick_until([&] { w.sim.tick(); }, "the capture completes", 30, captured);
        // 8 of 20 done together, the other 12 alone
        CHECK(w.text("heard") == "T lost B 4; B failed T 4; A stop T 16; T captured A 16; ");
    }
    SECTION("one of two killed stops capturing at once, though its death keeps it in the world") {
        // Moho's Kill clears the dying captor's orders, and its task's end
        // takes it off the target's count (DoCallback(false)): the other
        // carries on alone, and the dying one asks for nothing more
        REQUIRE(w.run("Plain.OnKilled = function(self) end"));
        capture({&a, &b});
        for (int t = 0; t < 4; ++t) w.sim.tick();
        REQUIRE(w.run("b:Kill()"));
        REQUIRE(b.is_dying());
        CHECK_FALSE(b.is_capturing());
        CHECK(w.text("heard") == "T lost B 4; B failed T 4; ");
        CHECK(being_captured());
        tick_until([&] { w.sim.tick(); }, "the capture completes", 30, captured);
        CHECK(w.text("heard") == "T lost B 4; B failed T 4; A stop T 16; T captured A 16; ");
        CHECK(army.economy().energy.stored == Catch::Approx(490.0));
    }
    SECTION("a target its script keeps loses its captor as the task ends") {
        REQUIRE(w.run("handover = false"));
        capture({&a});
        tick_until([&] { w.sim.tick(); }, "the capture completes", 30, captured);
        CHECK(w.text("heard") == "A stop T 20; T captured A 20; T lost A 20; A failed T 20; ");
        CHECK_FALSE(being_captured());
        CHECK_FALSE(a.is_capturing());
    }
}

namespace {

struct WorkWalk {
    Phases w;
    bool repair;
    Unit* target = nullptr;

    explicit WorkWalk(bool repair_it, f32 x = 112.8f, f32 z = 101.3f) : repair(repair_it) {
        osc::sim::ArmyBrain& army = *w.sim.get_army(0);
        army.set_extra_storage(0.0, 1000.0);
        army.set_stored_resources(0.0, 500.0);
        REQUIRE(w.run("function Plain:GetCaptureCosts(target) return 2, 10, 0 end"));
        target = &w.make("target", "medic", repair ? 1 : 2, x, z);
        target->set_health(50.0f);
    }

    Unit& worker(const char* global, f32 x) {
        Unit& u = w.make(global, "tank", 1, x, 100.5f);
        u.set_build_rate(10.0f);
        u.set_max_build_distance(5.0f);
        u.push_command(
            order(repair ? CommandType::Repair : CommandType::Capture, target->entity_id()), false);
        return u;
    }

    f32 place_x() const { return repair ? 109.5f : 110.5f; }

    bool works(const Unit& u) const { return repair ? u.is_repairing() : u.is_capturing(); }
};

} // namespace

TEST_CASE("A repairer or a captor out of reach walks to the place nearest it clear of its "
          "target's skirt, a repair's grown by a cell",
          "[tick-phases][approach]") {
    const bool repair = GENERATE(true, false);
    CAPTURE(repair);
    WorkWalk walk(repair);
    Unit& eng = walk.worker("eng", 100.5f);
    walk.w.sim.tick();
    REQUIRE(eng.navigator().busy());
    CHECK(eng.navigator().goal().x == walk.place_x());
    CHECK(eng.navigator().goal().z == 100.5f);
    tick_until([&] { walk.w.sim.tick(); }, "it works", 300, [&] { return walk.works(eng); });
}

TEST_CASE("A repairer or a captor walks on to its place when its target goes on the way, and the "
          "order ends there",
          "[tick-phases][approach]") {
    const auto [repair, change] = GENERATE(table<bool, std::string>(
        {{true, "none"}, {true, "gone"}, {true, "whole"}, {false, "none"}, {false, "gone"}}));
    CAPTURE(repair, change);
    WorkWalk walk(repair);
    Unit& eng = walk.worker("eng", 100.5f);
    walk.w.sim.tick();
    walk.w.sim.tick();
    REQUIRE(eng.navigator().busy());
    if (change == "gone") {
        REQUIRE(walk.w.run("EM.Destroy(target)"));
    } else if (change == "whole") {
        walk.target->set_health(100.0f);
    }
    walk.w.sim.tick();
    CHECK(eng.navigator().busy());
    CHECK(eng.navigator().goal().x == walk.place_x());
    CHECK(eng.command_queue().size() == 1);
    tick_until([&] { walk.w.sim.tick(); }, "the walk ends", 300,
               [&] { return !eng.navigator().busy(); });
    CHECK(std::abs(eng.position().x - walk.place_x()) < 0.5f);
    if (change == "none") {
        tick_until([&] { walk.w.sim.tick(); }, "it works", 20, [&] { return walk.works(eng); });
    } else {
        walk.w.sim.tick();
        CHECK(eng.command_queue().empty());
    }
}

TEST_CASE("Of two units sent to one target, the second keeps off the place the first reserved",
          "[tick-phases][approach]") {
    const bool repair = GENERATE(true, false);
    CAPTURE(repair);
    WorkWalk walk(repair);
    Unit& a = walk.worker("a", 100.5f);
    Unit& b = walk.worker("b", 98.5f);
    walk.w.sim.tick();
    CHECK(a.navigator().goal().x == walk.place_x());
    CHECK(a.navigator().goal().z == 100.5f);
    CHECK(b.navigator().goal().x == walk.place_x());
    CHECK(b.navigator().goal().z == 99.5f);
    CHECK(a.order_reservation().held);
    tick_until([&] { walk.w.sim.tick(); }, "the first works", 300, [&] { return walk.works(a); });
    CHECK(a.order_reservation().held == !repair);
}

TEST_CASE("A repairer's or a captor's place is no place another unit stands on",
          "[tick-phases][approach]") {
    const bool repair = GENERATE(true, false);
    const bool stands = GENERATE(false, true);
    CAPTURE(repair, stands);
    WorkWalk walk(repair);
    if (stands) {
        Unit& other = walk.w.make("other", "tank", 1, walk.place_x(), 100.5f);
        other.set_collision_shape(
            {osc::sim::CollisionShapeType::BOX, 0.0f, 0.5f, 0.0f, 0.5f, 0.5f, 0.5f});
    }
    Unit& eng = walk.worker("eng", 100.5f);
    walk.w.sim.tick();
    REQUIRE(eng.navigator().busy());
    CHECK(eng.navigator().goal().x == walk.place_x());
    CHECK(eng.navigator().goal().z == (!stands ? 100.5f : 99.5f));
}

TEST_CASE("A repairer in reach that stands where it doesn't fit walks off first",
          "[tick-phases][approach]") {
    WorkWalk walk(true, 104.5f, 100.5f);
    walk.w.make("block", "block", 1, 100.0f, 100.0f);
    Unit& eng = walk.worker("eng", 100.5f);
    walk.w.sim.tick();
    REQUIRE(eng.navigator().busy());
    CHECK(eng.navigator().goal().x == 101.5f);
    CHECK(eng.navigator().goal().z == 100.5f);
    tick_until([&] { walk.w.sim.tick(); }, "it repairs", 100, [&] { return eng.is_repairing(); });
}

TEST_CASE("An order on a blip acts on its unit, in sight or only on radar",
          "[tick-phases][recon][blip][commands]") {
    const char* sense = GENERATE("Vision", "Radar");
    Recon w(2);
    w.eye("eye", 0, 100.0f, 100.0f, sense, 40.0f);
    Unit& a = w.make("a", "tank", 1, 95.0f, 100.0f);
    w.arm(a, nullptr);
    Unit& t = w.make("t", "tank", 2, 130.0f, 100.0f);
    Unit& other = w.make("o", "tank", 2, 130.0f, 105.0f);
    w.tick_to(4);
    const osc::sim::ReconBlip* blip = w.sim.blip_of(t, 0);
    const osc::sim::ReconBlip* other_blip = w.sim.blip_of(other, 0);
    REQUIRE(blip);
    REQUIRE(other_blip);
    REQUIRE((blip->flags[0] & osc::sim::SimState::kReconLOS) == (sense[0] == 'V' ? 1 : 0));
    UnitCommand attack = order(CommandType::Attack, blip->id);
    attack.command_id = 7;
    w.sim.schedule_command(0, {a.entity_id()}, attack, true);
    w.sim.tick();
    REQUIRE_FALSE(a.command_queue().empty());
    CHECK(a.command_queue().front().target_id == t.entity_id());
    CHECK(a.command_queue().front().blip == blip->id);

    osc::sim::SimCallbackEntry retarget = callback(osc::sim::kSetCommandTargetCallback);
    retarget.args["Command"] = 7.0;
    retarget.args["Target"] = static_cast<double>(other_blip->id.key());
    retarget.unit_ids = {a.entity_id()};
    w.sim.submit_callback(retarget);
    w.sim.tick();
    REQUIRE_FALSE(a.command_queue().empty());
    CHECK(a.command_queue().front().target_id == other.entity_id());
    CHECK(a.command_queue().front().blip == other_blip->id);
}

TEST_CASE("A script's order on a blip keeps the blip, as a player's does: a unit's on its unit, a "
          "jammer's fake on itself",
          "[tick-phases][recon][blip][commands]") {
    struct Case {
        const char* issue;
        const char* cap;
        const char* category;
        const char* bp;
        bool ally;
    };
    const Case c = GENERATE(Case{"IssueAttack", "RULEUCC_Attack", "LAND", "tank", false},
                            Case{"IssueFormAttack", "RULEUCC_Attack", "LAND", "tank", false},
                            Case{"IssueTactical", "RULEUCC_Tactical", "LAND", "tank", false},
                            Case{"IssueOverCharge", "RULEUCC_Overcharge", "LAND", "tank", false},
                            Case{"IssueCapture", "RULEUCC_Capture", "CAPTURE", "tank", false},
                            Case{"IssueReclaim", "RULEUCC_Reclaim", "RECLAIM", "tank", false},
                            Case{"IssueGuard", "RULEUCC_Guard", "LAND", "tank", true},
                            Case{"IssueRepair", "RULEUCC_Repair", "REPAIR", "tank", true},
                            Case{"IssueSacrifice", "RULEUCC_Sacrifice", "REPAIR", "tank", true},
                            Case{"IssueFactoryAssist", "RULEUCC_Guard", "FACTORY", "fac", true});
    const bool fake = !c.ally && GENERATE(false, true);
    CAPTURE(c.issue, fake);
    Recon w(2);
    if (c.ally) {
        w.sim.set_alliance(0, 1, osc::sim::Alliance::Ally);
        w.sim.set_alliance(1, 0, osc::sim::Alliance::Ally);
    }
    w.eye("eye", 0, 100.0f, 100.0f, "Radar", 80.0f);
    Unit& a = w.make("a", c.bp, 1, 95.0f, 100.0f);
    a.add_command_cap(c.cap);
    a.add_category(c.category);
    Unit& t = w.make("t", c.bp, 2, 130.0f, 100.0f);
    t.add_category("VISIBLETORECON");
    t.add_category("RECLAIMABLE");
    Unit& jammer = w.make("j", "tank", 2, 125.0f, 110.0f);
    jammer.set_jammer(1, 5.0f, 10.0f);
    jammer.add_intel("Jammer", 0.0f);
    jammer.enable_intel("Jammer");
    w.tick_to(10);
    const osc::sim::ReconBlip* held = w.sim.blip_of(t, 0);
    REQUIRE(held);
    osc::sim::EntityId blip_id = held->id;
    if (fake) {
        REQUIRE(w.sim.held_fakes(0).size() == 1);
        blip_id = w.sim.held_fakes(0).front().blip;
    }
    lua_State* L = w.state.raw();
    w.sim.push_blip(L, blip_id);
    lua_setglobal(L, "b");
    REQUIRE(w.run(std::string(c.issue) + "({a}, b" +
                  (std::string(c.issue) == "IssueFormAttack" ? ", 'AttackFormation', 0)" : ")")));
    REQUIRE_FALSE(a.command_queue().empty());
    const UnitCommand& order = a.command_queue().back();
    CHECK(order.blip == blip_id);
    CHECK(order.target_id == (fake ? blip_id : t.entity_id()));
}

TEST_CASE("An order on a blip from a script or a player gives the blip in its unit's command "
          "queue, and Lua takes a blip as an entity of its own",
          "[tick-phases][recon][blip][commands]") {
    const bool fake = GENERATE(false, true);
    const bool player = GENERATE(false, true);
    CAPTURE(fake, player);
    Recon w(2);
    w.eye("eye", 0, 100.0f, 100.0f, "Radar", 80.0f);
    Unit& a = w.make("a", "tank", 1, 95.0f, 100.0f);
    a.add_command_cap("RULEUCC_Attack");
    a.add_category("DIRECTFIRE");
    w.arm(a, nullptr);
    Unit& jammer = w.make("j", "tank", 2, 125.0f, 110.0f);
    jammer.set_jammer(1, 5.0f, 10.0f);
    jammer.add_intel("Jammer", 0.0f);
    jammer.enable_intel("Jammer");
    w.tick_to(10);
    REQUIRE(w.sim.held_fakes(0).size() == 1);
    const osc::sim::EntityId blip_id =
        fake ? w.sim.held_fakes(0).front().blip : w.sim.blip_of(jammer, 0)->id;
    const osc::sim::Vector3 at = w.sim.find_blip(blip_id)->position;
    lua_State* L = w.state.raw();
    w.sim.push_blip(L, blip_id);
    lua_setglobal(L, "b");
    if (player) {
        w.sim.schedule_command(0, {a.entity_id()}, order(CommandType::Attack, blip_id), true);
        w.sim.tick();
    } else {
        REQUIRE(w.run("IssueAttack({a}, b)"));
    }
    REQUIRE(a.command_queue().size() == 1);
    REQUIRE(
        w.run("local order = a:GetCommandQueue()[1]"
              " id = order.targetId"
              " same = (order.target == b and IsBlip(order.target) == b) and 1 or 0"
              " x, z = order.x, order.z"
              " found = (GetEntityById(id) == b and IsEntity(b) and IsBlip(j) == nil) and 1 or 0"
              " px, py, pz = moho.entity_methods.GetPositionXYZ(b)"));
    CHECK(w.text("id") == std::to_string(blip_id.moho()));
    CHECK(w.number("same") != 0.0f);
    CHECK(w.number("found") != 0.0f);
    CHECK(w.number("x") == at.x);
    CHECK(w.number("z") == at.z);
    CHECK(w.number("px") == at.x);
    CHECK(w.number("pz") == at.z);
}

TEST_CASE("An attack on a blip whose unit is gone goes to the blip's place and ends there within "
          "the attacker's reach, or ends at once with no DIRECTFIRE",
          "[tick-phases][recon][blip][commands]") {
    const bool died_first = GENERATE(true, false);
    const bool direct_fire = GENERATE(true, false);
    CAPTURE(died_first, direct_fire);
    Recon w(2);
    w.eye("eye", 0, 100.0f, 100.0f, "Vision", 20.0f);
    Unit& a = w.make("a", "tank", 1, 60.0f, 100.0f);
    w.arm(a, nullptr);
    if (direct_fire) {
        a.add_category("DIRECTFIRE");
    }
    REQUIRE(w.run("Plain.OnKilled = function(self) EM.Destroy(self) end"));
    const osc::sim::EntityId target =
        w.make("s", died_first ? "block" : "tank", 2, 110.0f, 100.0f).entity_id();
    w.tick_to(5);
    osc::sim::EntityId blip_id;
    for (const auto& [id, b] : w.sim.recon_blips()) {
        if (b.source == target) {
            blip_id = id;
        }
    }
    REQUIRE(blip_id);
    if (died_first) {
        REQUIRE(w.run("Warp(eye, {200, 10, 200})"));
        w.tick_to(9);
        REQUIRE(w.run("s:Kill()"));
        w.tick_to(13);
        REQUIRE(w.sim.find_blip(blip_id));
        REQUIRE((w.sim.find_blip(blip_id)->flags[0] & osc::sim::SimState::kReconMaybeDead) != 0);
    }
    const osc::sim::Vector3 place = w.sim.find_blip(blip_id)->position;
    w.sim.schedule_command(0, {a.entity_id()}, order(CommandType::Attack, blip_id), true);
    w.sim.tick();
    if (!died_first) {
        REQUIRE_FALSE(a.command_queue().empty());
        REQUIRE(w.run("s:Kill()"));
        w.sim.tick();
    }
    REQUIRE(a.command_queue().empty() == !direct_fire);
    if (!direct_fire) {
        return;
    }
    CHECK(a.command_queue().front().target_pos.x == place.x);
    CHECK(a.command_queue().front().target_pos.z == place.z);
    tick_until([&] { w.sim.tick(); }, "the attack ends", 600,
               [&] { return a.command_queue().empty(); });
    const f32 dx = a.position().x - place.x;
    const f32 dz = a.position().z - place.z;
    CHECK(dx * dx + dz * dz < 30.0f * 30.0f);
    CHECK(dx * dx + dz * dz > 25.0f * 25.0f);
}

TEST_CASE("A DIRECTFIRE unit's attack on a blip with an order after it lasts while the blip does, "
          "its unit gone, and another's or one on the unit ends with the unit",
          "[tick-phases][recon][blip][commands]") {
    const bool on_blip = GENERATE(true, false);
    const bool direct_fire = GENERATE(true, false);
    CAPTURE(on_blip, direct_fire);
    Recon w(2);
    w.eye("eye", 0, 100.0f, 100.0f, "Vision", 20.0f);
    Unit& a = w.make("a", "tank", 1, 60.0f, 100.0f);
    w.arm(a, nullptr);
    if (direct_fire) {
        a.add_category("DIRECTFIRE");
    }
    REQUIRE(w.run("Plain.OnKilled = function(self) EM.Destroy(self) end"));
    Unit& t = w.make("t", "tank", 2, 110.0f, 100.0f);
    w.tick_to(5);
    const osc::sim::ReconBlip* blip = w.sim.blip_of(t, 0);
    REQUIRE(blip);
    const osc::sim::EntityId blip_id = blip->id;
    w.sim.schedule_command(0, {a.entity_id()},
                           order(CommandType::Attack, on_blip ? blip_id : t.entity_id()), true);
    UnitCommand move = order(CommandType::Move, {});
    move.target_pos = {60.0f, 0.0f, 140.0f};
    w.sim.schedule_command(0, {a.entity_id()}, move, false);
    w.sim.tick();
    REQUIRE(a.command_queue().size() == 2);
    REQUIRE(a.command_queue().front().type == CommandType::Attack);
    REQUIRE(w.run("t:Kill()"));
    w.sim.tick();
    CHECK(a.command_queue().front().type ==
          (on_blip && direct_fire ? CommandType::Attack : CommandType::Move));
    tick_until([&] { w.sim.tick(); }, "the move is next", 10,
               [&] { return a.command_queue().front().type == CommandType::Move; });
    if (on_blip && direct_fire) {
        CHECK_FALSE(w.sim.find_blip(blip_id));
    }
}

TEST_CASE(
    "A script's move onto a blip goes to its unit's target point, a jammer's fake to where the "
    "fake stands",
    "[tick-phases][recon][blip][targetpoints]") {
    const bool fake = GENERATE(false, true);
    osc::sim::BoneData bones;
    for (const f32 x : {0.0f, 3.0f}) {
        osc::sim::BoneInfo bone;
        bone.name = x == 0.0f ? "root" : "side";
        bone.parent_index = x == 0.0f ? -1 : 0;
        bone.local_position = bone.world_position = {x, 0, 0};
        bones.bones.push_back(bone);
    }
    bones.index_names();
    bones.target_bones = {1};
    Recon w(2);
    w.sim.random().set_mt19937(true);
    w.sim.random().seed(1);
    w.eye("eye", 0, 100.0f, 100.0f, "Radar", 40.0f);
    Unit& jammer = w.make("jammer", "tank", 2, 120.0f, 100.0f);
    jammer.set_bone_data(&bones);
    jammer.set_jammer(2, 5.0f, 10.0f);
    jammer.add_intel("Jammer", 0.0f);
    jammer.enable_intel("Jammer");
    Unit& walker = w.make("walker", "tank", 1, 95.0f, 100.0f);
    walker.add_command_cap("RULEUCC_Move");
    osc::sim::EntityId blip;
    tick_until([&] { w.sim.tick(); }, "the army holds the blip", 12,
               [&] {
                   for (const auto& [id, b] : w.sim.recon_blips()) {
                       if (b.source == jammer.entity_id() && b.fake == fake) {
                           blip = id;
                       }
                   }
                   return static_cast<bool>(blip);
               });
    lua_State* L = w.state.raw();
    lua_newtable(L);
    lua_pushstring(L, "_c_blip");
    osc::sim::push_entity_key(L, blip);
    lua_rawset(L, -3);
    lua_pushstring(L, "_c_entity_id");
    osc::sim::push_entity_key(L, jammer.entity_id());
    lua_rawset(L, -3);
    lua_setglobal(L, "blip");
    const auto before = w.sim.random().words_drawn();
    REQUIRE(w.run("IssueMove({walker}, blip)"));
    CHECK(w.sim.random().words_drawn() - before == 2);
    REQUIRE(walker.command_queue().size() == 1);
    const osc::sim::Vector3 off = w.sim.find_blip(blip)->jam_offset;
    CHECK((off.x != 0.0f || off.z != 0.0f) == fake);
    CHECK(walker.command_queue().front().target_pos.x == 123.0f + off.x);
    CHECK(walker.command_queue().front().target_pos.z == 100.0f + off.z);
}

TEST_CASE("A weapon whose target is a blip fires on the tick after the blip's unit dies; one "
          "whose target is the unit, or a unit destroyed as it dies, doesn't",
          "[tick-phases][recon][blip][weapons]") {
    const bool on_blip = GENERATE(true, false);
    const bool destroyed = GENERATE(false, true);
    CAPTURE(on_blip, destroyed);
    Recon w(2);
    w.eye("eye", 0, 100.0f, 100.0f, "Vision", 40.0f);
    Unit& a = w.make("a", "tank", 1, 95.0f, 100.0f);
    REQUIRE(w.run(std::string("shots = {} named = {} Plain.OnKilled = function(self) ") +
                  (destroyed ? "EM.Destroy(self)" : "") +
                  " end"
                  " gun = {OnFire = function(self)"
                  "   table.insert(shots, GetGameTick())"
                  "   local at = moho.weapon_methods.GetCurrentTarget(self)"
                  "   named[GetGameTick()] ="
                  "     rawget(at, '_c_blip') and moho.blip_methods.GetEntityId(at) or 'unit'"
                  " end}"));
    Weapon& gun = w.arm(a, "gun");
    lua_State* L = w.state.raw();
    lua_getglobal(L, "gun");
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, &gun);
    lua_rawset(L, -3);
    lua_settop(L, 0);
    const Unit& t = w.make("t", "tank", 2, 110.0f, 100.0f);
    w.tick_to(4);
    const osc::sim::ReconBlip* blip = w.sim.blip_of(t, 0);
    REQUIRE(blip);
    const osc::sim::EntityId blip_id = blip->id;
    w.sim.schedule_command(0, {a.entity_id()},
                           order(CommandType::Attack, on_blip ? blip_id : t.entity_id()), true);
    tick_until([&] { w.sim.tick(); }, "the gun takes the order's target", 20,
               [&] {
                   return gun.target_entity_id == t.entity_id() && !a.command_queue().empty() &&
                          a.command_queue().front().engaged;
               });
    CHECK(gun.target_blip == (on_blip ? blip_id : osc::sim::EntityId()));
    CHECK(gun.aim_spot_target == (on_blip ? blip_id : t.entity_id()));
    tick_until([&] { w.sim.tick(); }, "the gun is a tick from its next shot", 20,
               [&] { return gun.fire_clock == 1; });
    REQUIRE(w.run("t:Kill() killed = GetGameTick()"));
    for (int i = 0; i < 15; ++i) {
        w.sim.tick();
    }
    REQUIRE(w.run("after = {} for _, s in shots do"
                  "   if s > killed then table.insert(after, tostring(s)) end"
                  " end"
                  " after_text = table.concat(after, ' ')"
                  " shot_at = after[1] and named[tonumber(after[1])] or ''"));
    const std::string expected =
        on_blip && !destroyed ? std::to_string(static_cast<int>(w.number("killed")) + 1) : "";
    CHECK(w.text("after_text") == expected);
    if (!expected.empty()) {
        CHECK(w.text("shot_at") == std::to_string(static_cast<osc::i32>(blip_id.moho())));
    }
    CHECK(a.command_queue().empty());
    CHECK_FALSE(gun.target_entity_id);
    CHECK_FALSE(gun.target_blip);
}

TEST_CASE("A weapon holding a blip fires while the blip lasts, its unit dead, and holds nothing "
          "to fire at once its army loses the blip; one holding the unit stops as it dies",
          "[tick-phases][recon][blip][weapons]") {
    const bool on_blip = GENERATE(true, false);
    CAPTURE(on_blip);
    Recon w(2);
    w.eye("eye", 0, 100.0f, 100.0f, "Vision", 40.0f);
    Unit& a = w.make("a", "tank", 1, 95.0f, 100.0f);
    REQUIRE(w.run("shots = {} Plain.OnKilled = function(self) end"
                  " gun = {OnFire = function(self) table.insert(shots, GetGameTick()) end}"));
    Weapon& gun = w.arm(a, "gun");
    gun.rate_of_fire = 10.0f;
    gun.always_recheck_target = false;
    const Unit& t = w.make("t", "tank", 2, 110.0f, 100.0f);
    w.tick_to(4);
    const osc::sim::ReconBlip* blip = w.sim.blip_of(t, 0);
    REQUIRE(blip);
    const osc::sim::EntityId blip_id = blip->id;
    gun.set_target_entity(t.entity_id(), on_blip ? blip_id : osc::sim::EntityId());
    gun.target_check_clock = 1000000;
    w.sim.tick();
    REQUIRE(w.run("t:Kill() killed = GetGameTick()"));
    w.sim.tick();
    w.sim.tick();
    REQUIRE(w.sim.find_blip(blip_id));
    REQUIRE(w.run("Warp(eye, {200, 10, 200})"));
    int gone = 0;
    for (int i = 0; i < 30 && !gone; ++i) {
        w.sim.tick();
        if (!w.sim.find_blip(blip_id)) {
            gone = static_cast<int>(w.sim.tick_count());
        }
    }
    REQUIRE(gone > w.number("killed"));
    w.sim.tick();
    REQUIRE(w.run("after = 0 last = 0 for _, s in shots do"
                  "   if s > killed then after = after + 1 last = s end"
                  " end"));
    if (on_blip) {
        CHECK(w.number("after") == gone - w.number("killed"));
        CHECK(w.number("last") == gone);
        CHECK_FALSE(gun.target_entity_id);
        CHECK_FALSE(gun.target_blip);
        CHECK(gun.target_held);
    } else {
        CHECK(w.number("after") == 0.0f);
    }
}

TEST_CASE("A weapon takes the blip with another weapon's target, and passing over an attack on "
          "a blip it searches as if it held no unit",
          "[tick-phases][recon][blip][weapons]") {
    const bool closer = GENERATE(false, true);
    CAPTURE(closer);
    Recon w(2);
    w.eye("eye", 0, 100.0f, 100.0f, "Vision", 40.0f);
    Unit& a = w.make("a", "tank", 1, 95.0f, 100.0f);
    Weapon& gun = w.arm(a, nullptr);
    Weapon& second = w.arm(a, nullptr);
    second.weapon_index = 1;
    second.prefers_primary_weapon_target = true;
    const Unit& t = w.make("t", "tank", 2, 110.0f, 100.0f);
    const osc::sim::EntityId nearest =
        closer ? w.make("v", "tank", 2, 100.0f, 104.0f).entity_id() : t.entity_id();
    w.tick_to(4);
    const osc::sim::ReconBlip* blip = w.sim.blip_of(t, 0);
    REQUIRE(blip);
    const osc::sim::EntityId blip_id = blip->id;
    w.sim.schedule_command(0, {a.entity_id()}, order(CommandType::Attack, blip_id), true);
    tick_until([&] { w.sim.tick(); }, "both guns take the blip", 20,
               [&] { return gun.target_blip == blip_id && second.target_blip == blip_id; });
    CHECK(second.target_entity_id == t.entity_id());
    CHECK(gun.aim_spot_target == blip_id);
    CHECK(second.aim_spot_target == blip_id);

    Weapon copy;
    lua_State* L = w.state.raw();
    for (const auto& [name, weapon] : {std::pair{"from", &gun}, std::pair{"to", &copy}}) {
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, weapon);
        lua_rawset(L, -3);
        lua_setglobal(L, name);
    }
    REQUIRE(w.run("moho.weapon_methods.TransferTarget(from, to)"));
    CHECK(copy.target_entity_id == t.entity_id());
    CHECK(copy.target_blip == blip_id);

    gun.retarget_cooldown = 3;
    gun.target_check_clock = 0;
    w.sim.tick();
    CHECK(gun.target_entity_id == nearest);
    CHECK_FALSE(gun.target_blip);
    CHECK(gun.aim_spot_target == nearest);
    tick_until([&] { w.sim.tick(); }, "the gun takes the blip again", 10,
               [&] { return gun.target_blip == blip_id; });
}

namespace {

/// A launcher with a missile weapon of band 10 to 30, whose script sets Busy as it fires, as
/// retail's does. `heard`: what it and its weapon hear, each after the ticks since the order.
struct Launches : Phases {
    Unit& launcher;
    Weapon& gun;
    bool nuke;
    osc::u32 ordered = 0;

    Launches(bool mobile, bool nuke_)
        : launcher(make("launcher", mobile ? "tank" : "block", 1, 100.0f, 100.0f)),
          gun(add_gun(nuke_)), nuke(nuke_) {
        if (mobile) {
            launcher.set_max_speed(5.0f);
            Unit::Drive drive;
            drive.max_accel = 50.0f;
            launcher.set_drive(drive);
        }
        launcher.add_command_cap("RULEUCC_Nuke");
        launcher.add_command_cap("RULEUCC_Tactical");
        launcher.add_command_cap("RULEUCC_Move");
    }

    Weapon& add_gun(bool nuke_, bool counted = true) {
        REQUIRE(run("__blueprints['/missile'] = {Economy = {BuildTime = 1000000,"
                    " BuildCostEnergy = 1, BuildCostMass = 1}}"
                    " heard = '' ordered = 0"
                    " function hear(what) heard = heard .. (GetGameTick() - ordered) .. ':' .. what"
                    "   .. ' ' end"
                    " function Plain:OnNukeLaunched() hear('nuke') end"
                    " function Plain:OnFailedToBuild() end"
                    " gun = {OnGotTarget = function() hear('got') end,"
                    "   OnLostTarget = function() hear('lost') end,"
                    "   OnHaltFire = function() hear('halt') end,"
                    "   CanWeaponFire = function() hear('ask') return true end,"
                    "   OnFire = function() hear('fire') launcher:SetBusy(true) end}"));
        auto w = std::make_unique<Weapon>();
        w->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
        w->min_range = 10.0f;
        w->max_range = 30.0f;
        w->manual_fire = true;
        w->counted_projectile = counted;
        w->nuke_weapon = nuke_;
        w->max_projectile_storage = 5;
        w->projectile_bp_id = "/missile";
        w->fire_clock = 1000000;
        lua_State* L = state.raw();
        lua_getglobal(L, "gun");
        w->lua_table_ref = luaL_ref(L, LUA_REGISTRYINDEX);
        w->script_class = true;
        launcher.add_weapon(std::move(w));
        return *launcher.weapons().back();
    }

    void give(bool nukes) {
        nukes ? launcher.give_nuke_silo_ammo(1) : launcher.give_tactical_silo_ammo(1);
    }

    void launch(f32 x, osc::sim::EntityId target = {}, osc::sim::EntityId blip = {}) {
        UnitCommand cmd;
        cmd.type = nuke ? CommandType::Nuke : CommandType::Tactical;
        cmd.target_pos = {x, 10.0f, 100.0f};
        cmd.target_id = target;
        cmd.blip = blip;
        sim.route_command({launcher.entity_id()}, cmd, true);
        ordered = sim.tick_count() + 1;
        REQUIRE(run("heard = '' ordered = " + std::to_string(ordered)));
    }

    /// Up to `tick` ticks after the order's first.
    void to(osc::u32 tick) {
        while (sim.tick_count() < ordered + tick) {
            sim.tick();
        }
    }

    bool holds() const { return !launcher.command_queue().empty(); }

    void blips() {
        sim.set_fog_of_war("explored");
        REQUIRE(run("BlipClass = setmetatable({}, {__index = moho.blip_methods})"
                    " BlipClass.__index = BlipClass"
                    " function import(path) return {Blip = BlipClass} end"));
        brain("B0", 0);
        brain("B1", 1);
    }

    /// A radar of the launcher's army over its band.
    Unit& radar() {
        blips();
        Unit& eye = make("eye", "tank", 1, 100.0f, 130.0f);
        eye.add_intel("Radar", 80.0f);
        eye.set_intel_radius("Radar", 80.0f);
        eye.enable_intel("Radar");
        return eye;
    }
};

} // namespace

TEST_CASE("A weapon holding a blip aims at its unit's target point until the unit leaves the sim "
          "at the end of the tick it is destroyed in, then at the blip's place lifted",
          "[tick-phases][recon][blip][weapons]") {
    Recon w(2);
    w.eye("eye", 0, 100.0f, 100.0f, "Radar", 80.0f);
    Unit& a = w.make("a", "tank", 1, 95.0f, 100.0f);
    REQUIRE(w.run("gun = {}"));
    Weapon& gun = w.arm(a, "gun");
    lua_State* L = w.state.raw();
    lua_getglobal(L, "gun");
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, &gun);
    lua_rawset(L, -3);
    lua_settop(L, 0);
    Unit& site = w.make("site", "block", 2, 110.0f, 100.0f);
    const osc::sim::EntityId site_id = site.entity_id();
    w.tick_to(4);
    const osc::sim::ReconBlip* blip = w.sim.blip_of(site, 0);
    REQUIRE(blip);
    const osc::sim::EntityId blip_id = blip->id;
    gun.set_target_entity(site_id, blip_id);
    gun.target_check_clock = 1000000;
    const osc::sim::Vector3 unit_point = site.target_point(gun.current_aim_spot());
    const auto aimed = [&] {
        REQUIRE(w.run("local at = moho.weapon_methods.GetCurrentTargetPos(gun)"
                      " x, y, z = at and at[1] or 0, at and at[2] or 0, at and at[3] or 0"));
        return osc::sim::Vector3{w.number("x"), w.number("y"), w.number("z")};
    };
    REQUIRE(w.run("EM.Destroy(site)"));
    REQUIRE(w.sim.entity_registry().find(site_id));
    const osc::sim::Vector3 before = aimed();
    CHECK(before.x == unit_point.x);
    CHECK(before.y == unit_point.y);
    CHECK(before.z == unit_point.z);
    w.sim.tick();
    REQUIRE_FALSE(w.sim.entity_registry().find(site_id));
    blip = w.sim.find_blip(blip_id);
    REQUIRE(blip);
    REQUIRE(gun.target_blip == blip_id);
    const osc::sim::Vector3 after = aimed();
    CHECK(after.x == blip->position.x);
    CHECK(after.y == blip->position.y + 1.0f);
    CHECK(after.z == blip->position.z);
}

TEST_CASE("An attack on a jammer's fake closes in on the fake, and its weapons hold the fake, "
          "with the jammer, and fire at the fake's place; a formation's followers take it with "
          "their leader",
          "[tick-phases][recon][blip][weapons]") {
    const bool form = GENERATE(false, true);
    CAPTURE(form);
    Recon w(2);
    w.eye("eye", 0, 60.0f, 100.0f, "Radar", 120.0f);
    REQUIRE(w.run("function import(path) return {Blip = BlipClass, Line = function(units)"
                  " return {{-1, 0, {}, 0, true}, {1, 0, {}, 0, true}} end} end"));
    std::vector<Unit*> attackers;
    for (const char* name : {"a", "b"}) {
        Unit& u = w.make(name, "tank", 1, 60.0f, attackers.empty() ? 98.0f : 102.0f);
        u.set_max_speed(5.0f);
        Unit::Drive drive;
        drive.max_accel = 50.0f;
        u.set_drive(drive);
        u.add_command_cap("RULEUCC_Attack");
        Weapon& gun = w.arm(u, nullptr);
        gun.max_range = 20.0f;
        gun.damage = 0.0f;
        attackers.push_back(&u);
    }
    Unit& jammer = w.make("j", "tank", 2, 120.0f, 100.0f);
    jammer.set_jammer(1, 5.0f, 10.0f);
    jammer.add_intel("Jammer", 0.0f);
    jammer.enable_intel("Jammer");
    tick_until([&] { w.sim.tick(); }, "army 1 holds the fake", 20,
               [&] { return w.sim.held_fakes(0).size() == 1; });
    const osc::sim::EntityId fake = w.sim.held_fakes(0).front().blip;
    const osc::sim::Vector3 off = w.sim.find_blip(fake)->jam_offset;
    if (form) {
        lua_State* L = w.state.raw();
        w.sim.push_blip(L, fake);
        lua_setglobal(L, "f");
        REQUIRE(w.run("IssueFormAttack({a, b}, f, 'Line', 90)"));
    } else {
        w.sim.schedule_command(0, {attackers[0]->entity_id(), attackers[1]->entity_id()},
                               order(CommandType::Attack, fake), true);
    }
    const auto engaged = [](const Unit* u) {
        return !u->command_queue().empty() && u->command_queue().front().engaged;
    };
    tick_until([&] { w.sim.tick(); }, "both attacks engage", 300,
               [&] { return engaged(attackers[0]) && engaged(attackers[1]); });
    for (int i = 0; i < 2; ++i) {
        w.sim.tick();
    }
    const osc::sim::Vector3 tp = jammer.target_point(-1);
    const osc::sim::Vector3 place{tp.x + off.x, tp.y + off.y, tp.z + off.z};
    for (const Unit* u : attackers) {
        const Weapon& gun = *u->weapons().front();
        CHECK(gun.target_blip == fake);
        CHECK(gun.target_entity_id == jammer.entity_id());
        const f32 dx = u->position().x - place.x;
        const f32 dz = u->position().z - place.z;
        CHECK(dx * dx + dz * dz <= 20.0f * 20.0f);
    }
    std::set<osc::sim::EntityId> earlier;
    w.sim.entity_registry().for_each([&](osc::sim::Entity& e) {
        if (e.is_projectile()) {
            earlier.insert(e.entity_id());
        }
    });
    const osc::sim::Projectile* shot = nullptr;
    tick_until(
        [&] {
            w.sim.tick();
            w.sim.entity_registry().for_each([&](osc::sim::Entity& e) {
                if (e.is_projectile() && !earlier.contains(e.entity_id())) {
                    shot = static_cast<const osc::sim::Projectile*>(&e);
                }
            });
        },
        "a gun fires", 40, [&] { return shot != nullptr; });
    CHECK(shot->target_entity_id == jammer.entity_id());
    CHECK(shot->target_blip == fake);
    CHECK(shot->target_position.x == place.x);
    CHECK(shot->target_position.y == place.y);
    CHECK(shot->target_position.z == place.z);
    REQUIRE(w.run("Warp(j, {120, 10, 104})"));
    w.sim.tick();
    for (const Unit* u : attackers) {
        REQUIRE(engaged(u));
        const std::optional<osc::sim::Vector3> at =
            u->weapons().front()->target_point(w.sim.entity_registry());
        REQUIRE(at);
        CHECK(at->z == jammer.position().z + off.z);
    }
}

TEST_CASE("A launch in its weapon's band with a missile fires in the order's first tick, whatever "
          "its aim and fire clock, and ends by its unit's Busy",
          "[tick-phases][launch]") {
    const bool mobile = GENERATE(false, true);
    const bool nuke = GENERATE(false, true);
    CAPTURE(mobile, nuke);
    Launches w(mobile, nuke);
    auto aim = std::make_unique<osc::sim::AimManipulator>();
    aim->set_weapon(w.gun.weapon_index, "");
    w.launcher.add_manipulator(std::move(aim));
    w.give(nuke);
    const std::string shot = nuke ? "0:nuke 0:got 0:fire " : "0:got 0:fire ";
    w.launch(120.0f);
    w.to(0);
    CHECK(w.text("heard") == shot);
    CHECK(w.gun.shots_at_target == 1);
    // Processing at 2, Complete at 4 and 6
    w.to(4);
    CHECK(w.holds());
    REQUIRE(w.run("launcher:SetBusy(false)"));
    w.to(5);
    CHECK(w.holds());
    w.to(6);
    CHECK_FALSE(w.holds());
    w.to(40);
    CHECK(w.text("heard") == shot);
    CHECK(w.gun.has_ground_target);
}

TEST_CASE("A launch whose weapon's script leaves its unit free holds until it is Busy, then free",
          "[tick-phases][launch]") {
    Launches w(false, false);
    REQUIRE(w.run("gun.OnFire = function() hear('fire') end"));
    w.give(false);
    w.launch(120.0f);
    w.to(19);
    CHECK(w.holds());
    CHECK(w.text("heard") == "0:got 0:fire ");
    w.launcher.set_busy(true);
    w.to(20);
    w.launcher.set_busy(false);
    w.to(21);
    CHECK(w.holds());
    w.to(22);
    CHECK_FALSE(w.holds());
}

TEST_CASE("A launch out of its weapon's band ends for an immobile unit, and moves a mobile one",
          "[tick-phases][launch]") {
    const bool mobile = GENERATE(false, true);
    const bool held = GENERATE(false, true);
    const f32 x = GENERATE(105.0f, 140.0f);
    CAPTURE(mobile, held, x);
    Launches w(mobile, false);
    w.give(false);
    // Moho asks whether it has a motion at all (Unit::IsMobile), not SetImmobile's flag
    w.launcher.set_immobile(held);
    w.launch(x);
    w.to(0);
    CHECK(w.text("heard").empty());
    CHECK(w.holds() == mobile);
    if (!mobile) {
        return;
    }
    REQUIRE(w.launcher.navigator().busy());
    // Too close: 1.1 x 10 from the target, through the unit
    CHECK(w.launcher.navigator().goal().x == Catch::Approx(x < 110.0f ? 94.0f : 140.0f));
    CHECK(w.launcher.navigator().goal().z == Catch::Approx(100.0f));
    w.launcher.set_immobile(false);
    tick_until([&] { w.sim.tick(); }, "it fires", 200, [&] { return !w.text("heard").empty(); });
    const f32 dist = std::abs(w.launcher.position().x - x);
    CHECK(dist >= 10.0f);
    CHECK(dist <= 30.0f);
}

TEST_CASE("A launch walking to its target keeps the goal it set until its navigator is idle",
          "[tick-phases][launch]") {
    Launches w(true, false);
    Unit& rival = w.make("rival", "tank", 2, 160.0f, 100.0f);
    w.give(false);
    w.launch(160.0f, rival.entity_id());
    w.to(0);
    const osc::sim::Vector3 goal = w.launcher.navigator().goal();
    REQUIRE(goal.x == Catch::Approx(160.0f).margin(2.0));
    REQUIRE(w.run("Warp(rival, {160, 10, 140})"));
    w.to(5);
    REQUIRE(w.launcher.navigator().busy());
    CHECK(w.launcher.navigator().goal().x == goal.x);
    CHECK(w.launcher.navigator().goal().z == goal.z);
}

TEST_CASE("A launch at a target gone from the sim is in the band, and fires",
          "[tick-phases][launch]") {
    Launches w(false, false);
    Unit& rival = w.make("rival", "tank", 2, 140.0f, 100.0f);
    w.give(false);
    w.launch(140.0f, rival.entity_id());
    REQUIRE(w.run("EM.Destroy(rival)"));
    w.to(0);
    CHECK(w.text("heard") == "0:got 0:fire ");
    CHECK_FALSE(w.gun.target_entity_id);
    CHECK_FALSE(w.gun.last_order_point);
}

TEST_CASE("A launch at a blip hands its weapon the blip: a unit's with its unit, a jammer's fake "
          "with the jammer and aimed where the fake is, and one whose unit is gone aimed at its "
          "place, its blueprint's lift counted twice",
          "[tick-phases][launch][blip]") {
    const std::string at = GENERATE("unit", "fake", "unit gone");
    CAPTURE(at);
    Launches w(false, false);
    w.gun.max_range = 60.0f;
    w.radar();
    REQUIRE(w.run("Plain.OnKilled = function(self) EM.Destroy(self) end"
                  " local b = __blueprints['block'] b.SizeY = 0.8 b.CollisionOffsetX = 0.25"
                  " b.CollisionOffsetY = -0.25 b.CollisionOffsetZ = 0.5"));
    Unit& block = w.make("site", "block", 2, 120.0f, 100.0f);
    const osc::sim::EntityId site = block.entity_id();
    Unit& jammer = w.make("jammer", "tank", 2, 125.0f, 115.0f);
    jammer.set_jammer(2, 5.0f, 10.0f);
    jammer.add_intel("Jammer", 0.0f);
    jammer.enable_intel("Jammer");
    tick_until([&] { w.sim.tick(); }, "army 1 holds the blips", 20,
               [&] { return w.sim.held_fakes(0).size() == 2 && w.sim.blip_of(block, 0); });
    osc::sim::EntityId blip_id =
        at == "fake" ? w.sim.held_fakes(0).front().blip : w.sim.blip_of(block, 0)->id;
    if (at == "unit gone") {
        REQUIRE(w.run("Warp(eye, {200, 10, 200})"));
        for (int t = 0; t < 4; ++t) {
            w.sim.tick();
        }
        REQUIRE(w.run("site:Kill()"));
        tick_until([&] { w.sim.tick(); }, "the site is gone", 10,
                   [&] {
                       const osc::sim::Entity* e = w.sim.entity_registry().find(site);
                       return !e || e->destroyed();
                   });
    }
    const osc::sim::ReconBlip* blip = w.sim.find_blip(blip_id);
    REQUIRE(blip);
    osc::sim::Vector3 aim = blip->position;
    if (at == "fake") {
        const osc::sim::Vector3 tp = jammer.target_point(-1);
        aim = {tp.x + blip->jam_offset.x, tp.y + blip->jam_offset.y, tp.z + blip->jam_offset.z};
    } else if (at == "unit gone") {
        const f32 lift = -0.25f + 0.8f * 0.5f;
        aim = {aim.x + 0.25f, aim.y + lift + lift, aim.z + 0.5f};
    }
    lua_State* L = w.state.raw();
    lua_getglobal(L, "gun");
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, &w.gun);
    lua_rawset(L, -3);
    lua_settop(L, 0);
    w.give(false);
    UnitCommand cmd = order(CommandType::Tactical, blip_id);
    cmd.target_pos = blip->position;
    w.sim.schedule_command(0, {w.launcher.entity_id()}, cmd, true);
    tick_until([&] { w.sim.tick(); }, "it fires", 5,
               [&] { return w.text("heard").find("fire") != std::string::npos; });
    if (at == "unit") {
        aim = block.target_point(w.gun.current_aim_spot());
    }
    CHECK(w.gun.target_blip == blip_id);
    CHECK(w.gun.target_entity_id == (at == "unit"   ? site
                                     : at == "fake" ? jammer.entity_id()
                                                    : osc::sim::EntityId()));
    CHECK_FALSE(w.gun.has_ground_target);
    REQUIRE(w.run("local at = moho.weapon_methods.GetCurrentTargetPos(gun)"
                  " x, y, z = at[1], at[2], at[3]"
                  " local t = moho.weapon_methods.GetCurrentTarget(gun)"
                  " held = t and moho.blip_methods.GetEntityId(t) or 0"
                  " has = moho.weapon_methods.WeaponHasTarget(gun) and 1 or 0"));
    CHECK(w.number("x") == aim.x);
    CHECK(w.number("y") == aim.y);
    CHECK(w.number("z") == aim.z);
    CHECK(w.number("held") == static_cast<f32>(blip_id.moho()));
    CHECK(w.number("has") == 1.0f);
}

TEST_CASE("WeaponHasTarget is true for a weapon aimed at the ground", "[tick-phases][weapons]") {
    Phases w;
    Unit& tank = w.make("tank", "tank", 1, 100.0f, 100.0f);
    REQUIRE(w.run("gun = {}"));
    Weapon& gun = w.arm(tank, "gun");
    lua_State* L = w.state.raw();
    lua_getglobal(L, "gun");
    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, &gun);
    lua_rawset(L, -3);
    lua_settop(L, 0);
    gun.set_target_ground({110.0f, 10.0f, 100.0f});
    REQUIRE(w.run("has = moho.weapon_methods.WeaponHasTarget(gun) and 1 or 0"));
    CHECK(w.number("has") == 1.0f);
}

TEST_CASE("A launch without a missile asks its silo for one unless the silo's front build is of "
          "its kind or that kind is full, and fires with none when it is full",
          "[tick-phases][launch]") {
    const std::string silo =
        GENERATE("empty", "building it", "building the other", "it queued behind the other",
                 "full behind the other", "no storage");
    const bool nuke = GENERATE(false, true);
    CAPTURE(silo, nuke);
    Launches w(false, nuke);
    w.add_gun(!nuke);
    int asked = 1;
    if (silo == "building it") {
        w.launcher.order_silo_build(nuke);
    } else if (silo == "building the other") {
        w.launcher.order_silo_build(!nuke);
    } else if (silo == "it queued behind the other") {
        w.launcher.order_silo_build(!nuke);
        w.launcher.order_silo_build(nuke);
        asked = 2;
    } else if (silo == "full behind the other") {
        w.gun.max_projectile_storage = 1;
        w.launcher.order_silo_build(!nuke);
        w.launcher.order_silo_build(nuke);
    } else if (silo == "no storage") {
        w.gun.max_projectile_storage = 0;
        asked = 0;
    }
    w.launch(120.0f);
    w.to(0);
    CHECK(w.launcher.silo_build_count(nuke) == asked);
    CHECK(w.holds());
    const bool fires = silo == "full behind the other" || silo == "no storage";
    CHECK((w.text("heard").find("fire") != std::string::npos) == fires);
    w.to(30);
    CHECK(w.launcher.silo_build_count(nuke) == asked);
    CHECK((w.text("heard").find("fire") != std::string::npos) == fires);
}

TEST_CASE("A launch waiting for its missile looks every 9 ticks, neither follows its target nor "
          "gives up, and fires 9 ticks after it sees one",
          "[tick-phases][launch]") {
    const bool mobile = GENERATE(false, true);
    const bool nuke = GENERATE(false, true);
    CAPTURE(mobile, nuke);
    Launches w(mobile, nuke);
    Unit& rival = w.make("rival", "tank", 2, 120.0f, 100.0f);
    w.launch(120.0f, rival.entity_id());
    w.to(1);
    w.give(nuke);
    REQUIRE(w.run("Warp(rival, {170, 10, 100})"));
    w.to(18);
    CHECK(w.holds());
    CHECK(w.text("heard").empty());
    CHECK_FALSE(w.launcher.navigator().busy());
    CHECK(w.launcher.position().x == 100.0f);
    w.to(19);
    CHECK(w.text("heard") == (nuke ? "19:nuke 19:got 19:fire " : "19:got 19:fire "));
    CHECK(w.gun.target_entity_id == rival.entity_id());
}

TEST_CASE("A launch queued behind another makes its own task as that one ends, and fires",
          "[tick-phases][launch]") {
    Launches w(false, false);
    w.give(false);
    w.give(false);
    w.launch(120.0f);
    UnitCommand next;
    next.type = CommandType::Tactical;
    next.target_pos = {125.0f, 10.0f, 100.0f};
    w.sim.route_command({w.launcher.entity_id()}, next, false);
    w.to(4);
    REQUIRE(w.run("launcher:SetBusy(false)"));
    w.to(6);
    CHECK(w.text("heard") == "0:got 0:fire 6:fire ");
    CHECK(w.gun.ground_target.x == 125.0f);
    CHECK(w.launcher.command_queue().size() == 1);
}

TEST_CASE("A launch holds its shot while its unit is Busy, looking every 2 ticks",
          "[tick-phases][launch]") {
    Launches w(false, true);
    w.give(true);
    w.launcher.set_busy(true);
    w.launch(120.0f);
    w.to(2);
    w.launcher.set_busy(false);
    w.to(3);
    CHECK(w.text("heard").empty());
    w.to(4);
    CHECK(w.text("heard") == "4:nuke 4:got 4:fire ");
}

TEST_CASE("A launch by a stunned unit hands its weapon the target but doesn't fire",
          "[tick-phases][launch]") {
    Launches w(false, false);
    w.give(false);
    w.gun.fire_clock = 0;
    w.launcher.set_stunned(1.0);
    w.launch(120.0f);
    w.to(20);
    CHECK(w.text("heard") == "0:got ");
    CHECK(w.gun.shots_at_target == 0);
    CHECK(w.holds());
}

TEST_CASE("A launch takes the first ManualFire weapon of its kind, counted or not, and ends if "
          "that one is off",
          "[tick-phases][launch]") {
    const bool off = GENERATE(false, true);
    CAPTURE(off);
    Launches w(false, false);
    w.gun.counted_projectile = false;
    w.gun.enabled = !off;
    const Weapon& second = w.add_gun(false);
    w.launch(120.0f);
    w.to(0);
    CHECK(w.holds() == !off);
    CHECK(w.text("heard") == (off ? "" : "0:got 0:fire "));
    CHECK_FALSE(second.has_target());
    CHECK(w.launcher.silo_build_count(false) == 0);
}

TEST_CASE("A launch whose weapon is switched off while it waits ends when it next looks",
          "[tick-phases][launch]") {
    Launches w(false, false);
    w.launch(120.0f);
    w.to(1);
    w.gun.enabled = false;
    w.to(9);
    CHECK(w.holds());
    w.to(10);
    CHECK_FALSE(w.holds());
    CHECK(w.text("heard").empty());
}

TEST_CASE("A launch whose weapon is switched off as it walks ends, and its unit walks on to the "
          "goal the launch set",
          "[tick-phases][launch]") {
    Launches w(true, false);
    w.give(false);
    w.launch(160.0f);
    w.to(2);
    REQUIRE(w.launcher.navigator().busy());
    const osc::sim::Vector3 goal = w.launcher.navigator().goal();
    w.gun.enabled = false;
    w.to(3);
    CHECK_FALSE(w.holds());
    CHECK(w.launcher.navigator().busy());
    CHECK(w.launcher.navigator().goal().x == goal.x);
    CHECK(w.launcher.navigator().goal().z == goal.z);
    const f32 x = w.launcher.position().x;
    w.to(20);
    CHECK(w.launcher.navigator().busy());
    CHECK(w.launcher.position().x > x + 2.0f);
}

TEST_CASE("A launch taken away clears its unit's Busy; its weapon keeps its target unless the "
          "attacker is stopped",
          "[tick-phases][launch]") {
    const std::string by = GENERATE("a move", "IssueClearCommands", "no launch");
    CAPTURE(by);
    Launches w(true, false);
    w.give(false);
    if (by == "no launch") {
        w.launcher.set_busy(true);
    } else {
        w.launch(120.0f);
        w.to(1);
    }
    REQUIRE(w.launcher.busy());
    if (by == "a move") {
        UnitCommand move;
        move.type = CommandType::Move;
        move.target_pos = {100.0f, 10.0f, 100.0f};
        w.sim.route_command({w.launcher.entity_id()}, move, true);
    } else {
        REQUIRE(w.run("IssueClearCommands({launcher})"));
    }
    w.sim.tick();
    CHECK(w.launcher.busy() == (by == "no launch"));
    CHECK(w.gun.has_target() == (by == "a move"));
    CHECK(w.text("heard") == (by == "a move"      ? "0:got 0:fire "
                              : by == "no launch" ? ""
                                                  : "0:got 0:fire 1:lost "));
}

TEST_CASE("A launch moved once its task is made keeps the target it was made with",
          "[tick-phases][launch]") {
    Launches w(false, false);
    w.launch(120.0f);
    w.to(1);
    osc::sim::SimCallbackEntry cb;
    cb.func_name = osc::sim::kSetCommandTargetCallback;
    cb.args["Command"] = static_cast<double>(w.launcher.command_queue().front().command_id);
    cb.args["X"] = 80.0;
    cb.args["Y"] = 10.0;
    cb.args["Z"] = 100.0;
    cb.unit_ids = {w.launcher.entity_id()};
    w.sim.submit_callback(cb);
    w.give(false);
    w.to(19);
    REQUIRE(w.launcher.command_queue().front().target_pos.x == 80.0f);
    CHECK(w.text("heard") == "19:got 19:fire ");
    CHECK(w.gun.ground_target.x == 120.0f);
}

TEST_CASE("A launch whose scripts take its unit or its order away stops there",
          "[tick-phases][launch]") {
    const std::string hook = GENERATE("OnNukeLaunched", "OnGotTarget", "OnFire");
    const std::string act =
        GENERATE("EM.Destroy(launcher)", "launcher:Kill()", "IssueClearCommands({launcher})");
    CAPTURE(hook, act);
    Launches w(false, true);
    REQUIRE(w.run((hook == "OnNukeLaunched" ? "Plain." : "gun.") + hook +
                  " = function() hear('taken') " + act + " end"));
    w.give(true);
    w.launch(120.0f);
    const auto id = w.launcher.entity_id();
    w.to(0);
    w.sim.tick();
    w.sim.tick();
    const std::string heard = w.text("heard");
    const std::string until = hook == "OnNukeLaunched" ? "0:taken "
                              : hook == "OnGotTarget"  ? "0:nuke 0:taken "
                                                       : "0:nuke 0:got 0:taken ";
    CHECK(heard.substr(0, until.size()) == until);
    if (hook == "OnNukeLaunched") {
        CHECK(heard.find("fire") == std::string::npos);
    }
    const auto* left = static_cast<const Unit*>(w.sim.entity_registry().find(id));
    CHECK((!left || left->destroyed() || left->command_queue().empty()));
}

TEST_CASE("A launch waiting for its missile goes on after a save, at a jammer's fake too",
          "[tick-phases][launch][save]") {
    const bool fake = GENERATE(false, true);
    CAPTURE(fake);
    Launches w(false, false);
    if (fake) {
        w.gun.max_range = 60.0f;
        w.radar();
        Unit& jammer = w.make("jammer", "tank", 2, 125.0f, 115.0f);
        jammer.set_jammer(1, 5.0f, 10.0f);
        jammer.add_intel("Jammer", 0.0f);
        jammer.enable_intel("Jammer");
        tick_until([&] { w.sim.tick(); }, "army 1 holds the fake", 20,
                   [&] { return w.sim.held_fakes(0).size() == 1; });
        const osc::sim::EntityId blip = w.sim.held_fakes(0).front().blip;
        w.launch(120.0f, blip, blip);
    } else {
        w.launch(120.0f);
    }
    w.to(5);
    const auto bytes = osc::sim::save_sim_state(w.sim);
    Launches back(false, false);
    if (fake) {
        back.blips();
    }
    const std::string error = osc::sim::load_sim_state(back.sim, bytes);
    INFO(error);
    REQUIRE(error.empty());
    auto* u = static_cast<Unit*>(back.sim.entity_registry().find(w.launcher.entity_id()));
    REQUIRE(u);
    Weapon& gun = *u->weapons().front();
    gun.lua_table_ref = -1;
    gun.script_class = false;
    u->give_tactical_silo_ammo(1);
    const auto at = [&](osc::u32 tick) {
        while (back.sim.tick_count() < w.ordered + tick) {
            back.sim.tick();
        }
    };
    at(18);
    CHECK(gun.shots_at_target == 0);
    at(19);
    CHECK(gun.shots_at_target == 1);
    CHECK(gun.has_ground_target != fake);
    if (fake) {
        const osc::sim::EntityId held = back.sim.held_fakes(0).front().blip;
        const osc::sim::ReconBlip* blip = back.sim.find_blip(held);
        REQUIRE(blip);
        CHECK(gun.target_blip == held);
        const std::optional<osc::sim::Vector3> place = gun.target_point(back.sim.entity_registry());
        REQUIRE(place);
        CHECK(place->x == blip->position.x);
        CHECK(place->z == blip->position.z);
    }
}

TEST_CASE("A turret aiming at a blip leads it by the blip's last move, a tick behind the step its "
          "unit has just made; one aiming at the unit, by that step",
          "[tick-phases][recon][blip][weapons]") {
    const bool on_blip = GENERATE(true, false);
    CAPTURE(on_blip);
    Recon w(2);
    w.eye("eye", 0, 100.0f, 100.0f, "Vision", 40.0f);
    Unit& t = w.make("t", "tank", 2, 110.0f, 100.0f);
    Unit& a = w.make("a", "tank", 1, 95.0f, 100.0f);
    osc::sim::BoneData bones;
    osc::sim::BoneInfo turret;
    turret.name = "turret";
    bones.bones.push_back(turret);
    bones.index_names();
    a.set_bone_data(&bones);
    a.init_animated_bones();
    auto* aim = static_cast<osc::sim::AimManipulator*>(
        a.add_manipulator(std::make_unique<osc::sim::AimManipulator>()));
    aim->set_weapon(0, "Gun");
    aim->set_yaw_bone(0);
    aim->set_firing_arc(-180.0f, 180.0f, 3600.0f, 0.0f, 0.0f, 0.0f);
    Weapon& gun = w.arm(a, nullptr);
    gun.enabled = false;
    gun.lead_target = false;
    gun.projectile_physics.reset();
    gun.always_recheck_target = false;
    w.tick_to(4);
    const osc::sim::ReconBlip* blip = w.sim.blip_of(t, 0);
    REQUIRE(blip);
    gun.set_target_entity(t.entity_id(), on_blip ? blip->id : osc::sim::EntityId());
    gun.target_check_clock = 1000000;
    t.set_max_speed(5.0f);
    Unit::Drive drive;
    drive.max_accel = 5.0f;
    t.set_drive(drive);
    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {110.0f, 10.0f, 130.0f};
    t.push_command(move, false);
    osc::sim::Vector3 before = t.position();
    osc::sim::Vector3 last_step{};
    int compared = 0;
    for (int i = 0; i < 40 && compared < 10; ++i) {
        w.sim.tick();
        const osc::sim::Vector3 now = t.position();
        const osc::sim::Vector3 step{now.x - before.x, now.y - before.y, now.z - before.z};
        if (step.z != 0.0f) {
            const osc::sim::Vector3 lead = on_blip ? last_step : t.tick_velocity();
            const osc::sim::Vector3 at = t.target_point(-1);
            const osc::sim::Vector3& from = aim->aim_from();
            REQUIRE(osc::sim::has_direction(gun.aiming_at));
            INFO("tick " << w.sim.tick_count() << ": step " << step.z << ", the one before "
                         << last_step.z);
            CHECK(std::atan2(gun.aiming_at.x, gun.aiming_at.z) ==
                  Catch::Approx(std::atan2(at.x + lead.x - from.x, at.z + lead.z - from.z))
                      .margin(1e-4));
            ++compared;
        }
        last_step = step;
        before = now;
    }
    REQUIRE(compared == 10);
}

namespace {

osc::sim::Projectile* only_projectile(Recon& w) {
    osc::sim::Projectile* found = nullptr;
    w.sim.entity_registry().for_each([&](osc::sim::Entity& e) {
        if (e.is_projectile()) {
            found = static_cast<osc::sim::Projectile*>(&e);
        }
    });
    return found;
}

} // namespace

TEST_CASE("A homing shot at a blip goes on at it while its unit dies and once the unit is gone; "
          "one at the unit loses it as the unit dies",
          "[tick-phases][recon][blip][projectiles]") {
    const bool on_blip = GENERATE(true, false);
    CAPTURE(on_blip);
    Recon w(2);
    w.eye("eye", 0, 100.0f, 100.0f, "Vision", 40.0f);
    Unit& t = w.make("t", "block", 2, 130.0f, 100.0f);
    REQUIRE(w.run("Plain.OnKilled = function(self) end"));
    w.projectile_class("/shell", "OnLostTarget = function(self) lost = GetGameTick() end");
    w.tick_to(4);
    const osc::sim::ReconBlip* blip = w.sim.blip_of(t, 0);
    REQUIRE(blip);
    const osc::sim::EntityId blip_id = blip->id;
    REQUIRE(w.run(
        std::string("lost = 0 target = ") + (on_blip ? "t:GetBlip(1)" : "t") +
        " shot = EM.CreateProjectile(eye, '/shell', 0, 2, 0)"
        " PM.SetBallisticAcceleration(shot, 0) PM.SetVelocity(shot, 1, 0, 0)"
        " PM.SetMaxSpeed(shot, 1) PM.SetTurnRate(shot, 360)"
        " PM.SetCollideEntity(shot, false) PM.SetCollideSurface(shot, false)"
        " PM.SetLifetime(shot, 60) PM.SetNewTarget(shot, target) PM.TrackTarget(shot, true)"));
    osc::sim::Projectile* shot = only_projectile(w);
    REQUIRE(shot);
    CHECK(shot->target_blip == (on_blip ? blip_id : osc::sim::EntityId()));
    w.sim.tick();
    REQUIRE(shot->tracking);
    REQUIRE(w.run("t:Kill() killed = GetGameTick() + 1 Warp(eye, {200, 10, 200})"));
    w.sim.tick();
    CHECK(w.number("lost") == (on_blip ? 0.0f : w.number("killed")));
    CHECK(shot->tracking == on_blip);
    REQUIRE(w.run("trk = PM.GetTrackingTarget(shot) == target and 1 or 0"));
    CHECK(w.number("trk") == (on_blip ? 1.0f : 0.0f));
    REQUIRE(w.run("cx, cy, cz = PM.GetCurrentTargetPositionXYZ(shot)"));
    CHECK(w.number("cx") == t.target_point(shot->target_point).x);
    CHECK(w.number("cz") == t.target_point(shot->target_point).z);

    const osc::sim::EntityId t_id = t.entity_id();
    REQUIRE(w.run("EM.Destroy(t)"));
    for (int i = 0; i < 3; ++i) {
        w.sim.tick();
    }
    REQUIRE_FALSE(w.sim.entity_registry().find(t_id));
    REQUIRE(w.sim.find_blip(blip_id));
    CHECK(w.number("lost") == (on_blip ? 0.0f : w.number("killed")));
    CHECK(shot->tracking == on_blip);
    REQUIRE(w.run("trk = PM.GetTrackingTarget(shot) == target and 1 or 0"
                  " cx, cy, cz = PM.GetCurrentTargetPositionXYZ(shot)"
                  " known = cx == cx and 1 or 0"));
    CHECK(w.number("trk") == (on_blip ? 1.0f : 0.0f));
    CHECK(w.number("known") == (on_blip ? 1.0f : 0.0f));
    if (on_blip) {
        const osc::sim::Vector3 at =
            w.sim.blip_target_point(*w.sim.find_blip(blip_id), shot->target_point);
        CHECK(w.number("cx") == at.x);
        CHECK(w.number("cy") == at.y);
        CHECK(w.number("cz") == at.z);
    }
}

TEST_CASE("A weapon's shot takes the weapon's target: its blip with the blip's unit, or the unit",
          "[tick-phases][recon][blip][projectiles][weapons]") {
    const bool on_blip = GENERATE(true, false);
    CAPTURE(on_blip);
    Recon w(2);
    w.eye("eye", 0, 100.0f, 100.0f, "Vision", 40.0f);
    Unit& a = w.make("a", "tank", 1, 95.0f, 100.0f);
    Weapon& gun = w.arm(a, nullptr);
    gun.rate_of_fire = 10.0f;
    gun.always_recheck_target = false;
    gun.enabled = false;
    const Unit& t = w.make("t", "tank", 2, 110.0f, 100.0f);
    w.tick_to(4);
    const osc::sim::ReconBlip* blip = w.sim.blip_of(t, 0);
    REQUIRE(blip);
    const osc::sim::EntityId blip_id = blip->id;
    REQUIRE_FALSE(only_projectile(w));
    gun.set_target_entity(t.entity_id(), on_blip ? blip_id : osc::sim::EntityId());
    gun.target_check_clock = 1000000;
    gun.enabled = true;
    osc::sim::Projectile* shot = nullptr;
    tick_until([&] { w.sim.tick(); }, "the gun fires", 20,
               [&] {
                   shot = only_projectile(w);
                   return shot != nullptr;
               });
    CHECK(shot->target_entity_id == t.entity_id());
    CHECK(shot->target_blip == (on_blip ? blip_id : osc::sim::EntityId()));
}

TEST_CASE("A shot's current target position is where its target is now, at a blip or its unit, "
          "homing or not",
          "[tick-phases][recon][blip][projectiles]") {
    const bool on_blip = GENERATE(true, false);
    const bool homing = GENERATE(true, false);
    CAPTURE(on_blip, homing);
    Recon w(2);
    w.eye("eye", 0, 100.0f, 100.0f, "Vision", 40.0f);
    Unit& t = w.make("t", "tank", 2, 115.0f, 100.0f);
    w.tick_to(4);
    REQUIRE(w.sim.blip_of(t, 0));
    REQUIRE(w.run(std::string("target = ") + (on_blip ? "t:GetBlip(1)" : "t") +
                  " shot = EM.CreateProjectile(eye, '/shell', 0, 2, 0)"
                  " PM.SetBallisticAcceleration(shot, 0) PM.SetVelocity(shot, 0, 0, -1)"
                  " PM.SetCollideEntity(shot, false) PM.SetCollideSurface(shot, false)"
                  " PM.SetLifetime(shot, 60) PM.SetNewTarget(shot, target)" +
                  (homing ? " PM.TrackTarget(shot, true)" : "")));
    const osc::sim::Projectile* shot = only_projectile(w);
    REQUIRE(shot);
    for (int i = 0; i < 3; ++i) {
        REQUIRE(w.run("Warp(t, {115, 10, " + std::to_string(110 + 5 * i) + "})"));
        REQUIRE(w.run("cx, cy, cz = PM.GetCurrentTargetPositionXYZ(shot)"));
        const osc::sim::Vector3 at = t.target_point(shot->target_point);
        CHECK(w.number("cx") == at.x);
        CHECK(w.number("cz") == at.z);
        w.sim.tick();
    }
}

TEST_CASE("A homing shot at a blip leads it by the blip's own last move, at a tick's top speed; "
          "one at the unit, by the unit's velocity",
          "[tick-phases][recon][blip][projectiles]") {
    const bool on_blip = GENERATE(true, false);
    CAPTURE(on_blip);
    Recon w(2);
    w.eye("eye", 0, 100.0f, 100.0f, "Vision", 40.0f);
    Unit& t = w.make("t", "tank", 2, 115.0f, 100.0f);
    w.tick_to(4);
    REQUIRE(w.sim.blip_of(t, 0));
    const osc::sim::EntityId blip_id = w.sim.blip_of(t, 0)->id;
    const f32 top = 20.0f;
    REQUIRE(w.run(
        std::string("target = ") + (on_blip ? "t:GetBlip(1)" : "t") +
        " shot = EM.CreateProjectile(eye, '/shell', 0, 2, 0)"
        " PM.SetBallisticAcceleration(shot, 0) PM.SetVelocity(shot, 0, 0, -1)"
        " PM.SetMaxSpeed(shot, " +
        std::to_string(top) +
        ") PM.SetTurnRate(shot, 100000)"
        " PM.SetCollideEntity(shot, false) PM.SetCollideSurface(shot, false)"
        " PM.SetLifetime(shot, 60) PM.SetNewTarget(shot, target) PM.TrackTarget(shot, true)"));
    const osc::sim::Projectile* shot = only_projectile(w);
    REQUIRE(shot);
    int led = 0;
    for (int i = 0; i < 6; ++i) {
        const osc::sim::Vector3 now = t.position();
        t.set_position({now.x, now.y, now.z + 0.3f});
        const osc::sim::ReconBlip* blip = w.sim.find_blip(blip_id);
        REQUIRE(blip);
        const osc::sim::Vector3 moved{blip->position.x - blip->last_position.x,
                                      blip->position.y - blip->last_position.y,
                                      blip->position.z - blip->last_position.z};
        const osc::sim::Vector3 velocity = t.velocity();
        const osc::sim::Vector3 from = shot->position();
        w.sim.tick();
        REQUIRE(shot->tracking);
        const osc::sim::Vector3 aim0 = t.target_point(shot->target_point);
        osc::sim::Vector3 aim = aim0;
        const auto ahead = [&](const osc::sim::Vector3& at) {
            const f32 dx = from.x - at.x;
            const f32 dy = from.y - at.y;
            const f32 dz = from.z - at.z;
            if (on_blip) {
                const f32 ticks = std::sqrt((dx * dx + dz * dz) + dy * dy) * (1.0f / (top * 0.1f));
                return osc::sim::Vector3{aim0.x + moved.x * ticks, aim0.y + moved.y * ticks,
                                         aim0.z + moved.z * ticks};
            }
            const f32 seconds = std::sqrt(dx * dx + dy * dy + dz * dz) / top;
            return osc::sim::Vector3{aim0.x + velocity.x * seconds, aim0.y + velocity.y * seconds,
                                     aim0.z + velocity.z * seconds};
        };
        aim = ahead(ahead(aim0));
        if (std::abs(moved.z - velocity.z * 0.1f) > 0.1f) {
            ++led;
        }
        const osc::sim::Vector3 way{aim.x - from.x, aim.y - from.y, aim.z - from.z};
        const f32 length = std::sqrt(way.x * way.x + way.y * way.y + way.z * way.z);
        const osc::sim::Vector3 ahead_now = osc::sim::forward_moho(shot->orientation());
        CHECK(ahead_now.x == Catch::Approx(way.x / length).margin(1e-4));
        CHECK(ahead_now.z == Catch::Approx(way.z / length).margin(1e-4));
    }
    CHECK(led >= 4);
}
