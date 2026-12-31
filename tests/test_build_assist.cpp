#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include "sim/army_brain.hpp"
#include "sim/bone_data.hpp"
#include "sim/lua_sim.hpp"
#include "sim/manipulator.hpp"
#include "sim/shield.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <memory>
#include <string>

using osc::sim::AimManipulator;
using osc::sim::CommandType;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::test::tick_until;

namespace {

int set_unit_state(lua_State* L) {
    lua_pushstring(L, "_c_object");
    lua_rawget(L, 1);
    auto* unit = static_cast<Unit*>(static_cast<osc::sim::Entity*>(lua_touserdata(L, -1)));
    lua_pop(L, 1);
    unit->set_unit_state(luaL_checkstring(L, 2), lua_toboolean(L, 3) != 0);
    return 0;
}

int is_repairing(lua_State* L) {
    lua_pushstring(L, "_c_object");
    lua_rawget(L, 1);
    auto* unit = static_cast<Unit*>(static_cast<osc::sim::Entity*>(lua_touserdata(L, -1)));
    lua_pop(L, 1);
    lua_pushboolean(L, unit->has_unit_state("Repairing") ? 1 : 0);
    return 1;
}

int destroy_unit(lua_State* L) {
    auto* sim = static_cast<SimState*>(lua_touserdata(L, lua_upvalueindex(1)));
    lua_pushstring(L, "_c_object");
    lua_rawget(L, 1);
    auto* unit = static_cast<osc::sim::Entity*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    sim->entity_registry().destroy(*unit);
    return 0;
}

struct AssistSim {
    lua_State* L = lua_open();
    SimState sim{L, nullptr};
    Unit* site = nullptr;

    AssistSim() {
        luaopen_base(L);
        luaopen_table(L);
        lua_settop(L, 0);
        lua_register(L, "SetUnitState", set_unit_state);
        const char* code = R"(
            log = {}
            __blueprints = {site = {Economy = {BuildTime = 100, BuildCostMass = 10, BuildCostEnergy = 10}}}
            Builder = {
                OnStartBuild = function(self, unit, order)
                    table.insert(log, self.name .. ' start ' .. tostring(order))
                end,
                OnStopBuild = function(self, unit)
                    table.insert(log, self.name .. ' stop')
                end,
                OnPrepareArmToBuild = function(self)
                    table.insert(log, self.name .. ' arm')
                end,
            }
            Builder.__index = Builder
        )";
        REQUIRE(luaL_loadbuffer(L, code, std::string(code).size(), "stub") == 0);
        REQUIRE(lua_pcall(L, 0, 0, 0) == 0);

        auto s = std::make_unique<Unit>();
        s->set_unit_id("site");
        s->set_position({20.0f, 0.0f, 20.0f});
        s->set_max_health(100.0f);
        s->set_health(10.0f);
        s->set_fraction_complete(0.1f);
        s->set_is_being_built(true);
        site = s.get();
        sim.entity_registry().register_entity(std::move(s));
        bind(*site, nullptr);
    }
    ~AssistSim() { lua_close(L); }
    AssistSim(const AssistSim&) = delete;
    AssistSim& operator=(const AssistSim&) = delete;

    void bind(osc::sim::Entity& e, const char* name) {
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, &e);
        lua_rawset(L, -3);
        if (name) {
            lua_pushstring(L, "name");
            lua_pushstring(L, name);
            lua_rawset(L, -3);
            lua_getglobal(L, "Builder");
            lua_setmetatable(L, -2);
        }
        e.set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    }

    Unit* engineer(const char* name, osc::f32 x, bool engineer_category = true, bool arm = true) {
        auto u = std::make_unique<Unit>();
        u->set_position({x, 0.0f, 20.0f});
        u->set_build_rate(10.0f);
        u->set_max_build_distance(10.0f);
        u->add_category("REPAIR");
        if (engineer_category) {
            u->add_category("ENGINEER");
        }
        if (arm) {
            auto aim = std::make_unique<AimManipulator>();
            aim->set_builder_arm(true);
            u->add_manipulator(std::move(aim));
            u->set_builder_on_target(false);
        }
        Unit* raw = u.get();
        sim.entity_registry().register_entity(std::move(u));
        bind(*raw, name);
        return raw;
    }

    void script_sets_repairing() {
        const std::string code = R"(
            local start = Builder.OnStartBuild
            Builder.OnStartBuild = function(self, unit, order)
                if order == 'Repair' then SetUnitState(self, 'Repairing', true) end
                start(self, unit, order)
            end
        )";
        REQUIRE(luaL_loadbuffer(L, code.c_str(), code.size(), "faf") == 0);
        REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
    }

    void records_repairing() {
        lua_register(L, "IsRepairing", is_repairing);
        const std::string code = R"(
            local start = Builder.OnStartBuild
            Builder.OnStartBuild = function(self, unit, order)
                table.insert(log, self.name .. ' repairing ' .. tostring(IsRepairing(self)))
                start(self, unit, order)
            end
        )";
        REQUIRE(luaL_loadbuffer(L, code.c_str(), code.size(), "rec") == 0);
        REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
    }

    void destroys_on_stop_build(const Unit& builder, const Unit& bot) {
        lua_pushlightuserdata(L, &sim);
        lua_pushcclosure(L, destroy_unit, 1);
        lua_setglobal(L, "DestroyUnit");
        const std::string code = R"(
            local stop = Builder.OnStopBuild
            Builder.OnStopBuild = function(self, unit)
                stop(self, unit)
                if self.bot then
                    table.insert(log, self.name .. ' destroys ' .. self.bot.name)
                    DestroyUnit(self.bot)
                end
            end
        )";
        REQUIRE(luaL_loadbuffer(L, code.c_str(), code.size(), "bots") == 0);
        REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
        lua_rawgeti(L, LUA_REGISTRYINDEX, builder.lua_table_ref());
        lua_pushstring(L, "bot");
        lua_rawgeti(L, LUA_REGISTRYINDEX, bot.lua_table_ref());
        lua_rawset(L, -3);
        lua_pop(L, 1);
    }

    std::string log() {
        const std::string code = "local s = table.concat(log, ','); log = {}; return s";
        REQUIRE(luaL_loadbuffer(L, code.c_str(), code.size(), "l") == 0);
        REQUIRE(lua_pcall(L, 0, 1, 0) == 0);
        std::string v = lua_tostring(L, -1);
        lua_pop(L, 1);
        return v;
    }
};

UnitCommand order(CommandType type, const Unit& target, osc::u32 id) {
    UnitCommand c;
    c.type = type;
    c.target_id = target.entity_id();
    c.target_pos = target.position();
    c.command_id = id;
    return c;
}

void run(lua_State* L, const std::string& code) {
    REQUIRE(luaL_loadbuffer(L, code.c_str(), code.size(), "run") == 0);
    REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
}

const AimManipulator& arm_of(const Unit& u) {
    return static_cast<const AimManipulator&>(*u.manipulators().front());
}

struct ArmWork {
    const char* name;
    CommandType type;
    bool under_construction;
    bool silo_assist;
    osc::f32 aim_y;
};

constexpr std::array kArmWorks = {
    ArmWork{"repair", CommandType::Repair, false, false, 1.0f},
    ArmWork{"construction", CommandType::Repair, true, false, 1.0f},
    ArmWork{"silo", CommandType::Repair, false, true, 1.0f},
    ArmWork{"capture", CommandType::Capture, false, false, 1.0f},
    ArmWork{"reclaim", CommandType::Reclaim, false, false, 0.0f},
};

/// An engineer whose arm turns in a tick, its work 4 off: SizeY 2, its collision box 3 up.
struct ArmScene {
    osc::sim::BoneData bones;
    AssistSim w;
    Unit* eng = nullptr;
    AimManipulator* arm = nullptr;

    ArmScene(const ArmWork& work, bool faf_exe) {
        for (const char* name : {"root", "torso", "barrel"}) {
            osc::sim::BoneInfo bone;
            bone.name = name;
            bone.parent_index = static_cast<osc::i32>(bones.bones.size()) - 1;
            bones.bones.push_back(bone);
        }
        bones.index_names();
        w.sim.set_faf_exe(faf_exe);
        w.sim.set_victory_condition("sandbox");
        w.sim.add_army("ARMY_1", "ARMY_1");
        w.sim.add_army("ARMY_2", "ARMY_2");
        w.sim.get_army(0)->set_extra_storage(100000.0, 100000.0);
        w.sim.get_army(0)->set_stored_resources(100000.0, 100000.0);
        run(w.L, "function Builder:GetReclaimCosts(target) return 2, 0, 0 end");
        w.site->set_army(work.type == CommandType::Capture ? 1 : 0);
        w.site->add_category("RECLAIMABLE");
        w.site->set_size_y(2.0f);
        osc::sim::CollisionShape box;
        box.type = osc::sim::CollisionShapeType::BOX;
        box.cy = 3.0f;
        box.sx = box.sy = box.sz = 1.0f;
        w.site->set_default_collision_shape(box);
        if (!work.under_construction) {
            w.site->set_is_being_built(false);
            w.site->set_fraction_complete(1.0f);
            w.site->set_health(50.0f);
        }
        if (work.silo_assist) {
            run(w.L, "__blueprints.missile = {Economy = {BuildTime = 20, BuildCostEnergy = 1, "
                     "BuildCostMass = 1}}");
            w.site->set_build_rate(1.0f);
            auto launcher = std::make_unique<osc::sim::Weapon>();
            launcher->counted_projectile = true;
            launcher->nuke_weapon = true;
            launcher->max_projectile_storage = 5;
            launcher->projectile_bp_id = "missile";
            w.site->add_weapon(std::move(launcher));
            w.site->order_silo_build(true);
        }
        eng = w.engineer("eng", 16.0f);
        eng->set_army(0);
        eng->set_bone_data(&bones);
        eng->init_animated_bones();
        arm = static_cast<AimManipulator*>(eng->manipulators().front().get());
        arm->set_yaw_bone(1);
        arm->set_pitch_bone(2);
        arm->set_firing_arc(-180.0f, 180.0f, 7200.0f, -90.0f, 90.0f, 7200.0f);
        w.sim.tick();
        w.sim.tick();

        UnitCommand cmd = order(work.type, *w.site, 1);
        cmd.silo_assist = work.silo_assist;
        eng->push_command(cmd, true);
    }
};

} // namespace

TEST_CASE("A repair of a unit under construction aims the arm and builds it as a repair",
          "[build][assist]") {
    AssistSim w;
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    // The order aims the arm; the arm turns before the next tick's order,
    // which starts the repair (Moho's MotionTick runs after its tasks).
    w.sim.tick();
    CHECK_FALSE(eng->is_building());
    CHECK(w.log() == "eng arm");
    w.sim.tick();
    CHECK(eng->is_building());
    CHECK(w.log() == "eng start Repair");
    CHECK(arm_of(*eng).has_target());

    eng->push_command(order(CommandType::Stop, *w.site, 2), true);
    w.sim.tick();
    CHECK(w.log() == "eng stop");
    CHECK_FALSE(arm_of(*eng).has_target());
}

TEST_CASE("A guard builds its unfinished target, and its guard of a structure with nothing to do "
          "ends with the work",
          "[build][assist][guard]") {
    AssistSim w;
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Guard, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the guard starts building its target", 40,
               [&] { return eng->is_building(); });
    CHECK(eng->build_target_id() == w.site->entity_id());
    CHECK(w.log() == "eng arm,eng start Repair");
    const osc::f32 before = w.site->fraction_complete();
    w.sim.tick();
    CHECK(w.site->fraction_complete() > before);

    SECTION("completion ends the guard and the build effects once") {
        tick_until([&] { w.sim.tick(); }, "the site is built", 300,
                   [&] { return !w.site->is_being_built(); });
        CHECK(w.site->fraction_complete() == 1.0f);
        CHECK(w.log() == "eng stop");
        CHECK(eng->command_queue().empty());
        for (int tick = 0; tick < 10; ++tick) w.sim.tick();
        CHECK(w.log().empty());
        CHECK_FALSE(eng->is_building());
    }
    SECTION("replacing the guard releases the unfinished target") {
        eng->push_command(order(CommandType::Stop, *w.site, 2), true);
        w.sim.tick();
        CHECK(w.log() == "eng stop");
        CHECK_FALSE(eng->is_building());
        CHECK_FALSE(arm_of(*eng).has_target());
        CHECK(w.site->is_being_built());
    }
    SECTION("a destroyed target ends the guard and its build effects") {
        w.site->mark_destroyed();
        w.sim.tick();
        CHECK(w.log() == "eng stop");
        CHECK_FALSE(eng->is_building());
        CHECK(eng->command_queue().empty());
    }
}

TEST_CASE("A guard's help starts 6 ticks later than a repair order's, or a tick later for an "
          "engineer guarding an engineer or a factory",
          "[build][assist][guard]") {
    struct Case {
        const char* what;
        CommandType type;
        bool engineer;
        const char* guard_category;
        const char* site_category;
        int wait;
    };
    const Case c = GENERATE(
        Case{"a repair order", CommandType::Repair, true, nullptr, nullptr, 0},
        Case{"a repairer that is no engineer", CommandType::Guard, false, nullptr, nullptr, 6},
        Case{"an engineer guarding a structure", CommandType::Guard, true, nullptr, nullptr, 6},
        Case{"an engineer of no formation guarding a factory", CommandType::Guard, true,
             "NOFORMATION", "FACTORY", 6},
        Case{"a support commander guarding a factory", CommandType::Guard, true, "REBUILDER",
             "FACTORY", 6},
        Case{"an engineer guarding an engineer", CommandType::Guard, true, nullptr, "ENGINEER", 1},
        Case{"an engineer guarding a factory", CommandType::Guard, true, nullptr, "FACTORY", 1});
    CAPTURE(c.what);
    AssistSim w;
    if (c.site_category) {
        w.site->add_category(c.site_category);
    }
    Unit* eng = w.engineer("eng", 16.0f, c.engineer);
    if (c.guard_category) {
        eng->add_category(c.guard_category);
    }
    eng->push_command(order(c.type, *w.site, 1), true);
    for (int tick = 0; tick < c.wait; ++tick) {
        w.sim.tick();
        CHECK(w.log().empty());
        CHECK_FALSE(arm_of(*eng).has_target());
    }
    w.sim.tick();
    CHECK(w.log() == "eng arm");
    CHECK_FALSE(eng->is_building());
    w.sim.tick();
    CHECK(w.log() == "eng start Repair");
    CHECK(eng->is_building());
}

TEST_CASE("A repair whose target is gone stops with nil for it, and fails nothing",
          "[build][assist]") {
    AssistSim w;
    const std::string code = R"(
        function Builder:OnStopBuild(unit, order)
            table.insert(log, self.name .. ' stop ' .. tostring(unit) .. ' ' .. tostring(order))
        end
        function Builder:OnFailedToBuild() table.insert(log, self.name .. ' failed') end
    )";
    REQUIRE(luaL_loadbuffer(w.L, code.c_str(), code.size(), "stop") == 0);
    REQUIRE(lua_pcall(w.L, 0, 0, 0) == 0);
    Unit* eng = w.engineer("eng", 16.0f);
    std::string stopped = "eng stop nil Repair";
    SECTION("a repair of a unit under construction") {
        eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    }
    SECTION("a guard's help with it") {
        Unit* helper = w.engineer("helper", 14.0f);
        eng->push_command(order(CommandType::Repair, *w.site, 1), true);
        helper->push_command(order(CommandType::Guard, *eng, 2), true);
        stopped += ",helper stop nil Repair";
    }
    SECTION("a repair of a damaged unit") {
        w.site->set_is_being_built(false);
        w.site->set_fraction_complete(1.0f);
        w.site->set_health(50.0f);
        eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    }
    for (int i = 0; i < 4; ++i) {
        w.sim.tick();
    }
    REQUIRE(w.log().find("start Repair") != std::string::npos);
    const osc::sim::EntityId id = w.site->entity_id();
    w.site->mark_destroyed();
    w.sim.entity_registry().unregister_entity(id);
    w.sim.tick();
    CHECK(w.log() == stopped);
}

TEST_CASE("A repair of a unit killed under it goes on: it builds the unit, gives it no health and "
          "keeps it from decaying",
          "[build][assist]") {
    const bool unfinished = GENERATE(true, false);
    CAPTURE(unfinished);
    AssistSim w;
    w.site->set_is_being_built(unfinished);
    w.site->set_fraction_complete(unfinished ? 0.1f : 1.0f);
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    const auto repairs = [&] { return eng->is_building() || eng->is_repairing(); };
    tick_until([&] { w.sim.tick(); }, "the repair begins", 10, repairs);
    w.site->begin_dying();
    const osc::f32 health = w.site->health();
    const osc::f32 fraction = w.site->fraction_complete();
    for (int i = 0; i < 5; ++i) {
        w.sim.tick();
    }
    CHECK(repairs());
    CHECK(w.site->health() == health);
    if (unfinished) {
        CHECK(w.site->fraction_complete() > fraction);
    }
}

TEST_CASE("A guard helping a build aims its arm at what it helps build", "[build][assist]") {
    AssistSim w;
    Unit* eng = w.engineer("eng", 16.0f);
    Unit* helper = w.engineer("helper", 14.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    helper->push_command(order(CommandType::Guard, *eng, 2), true);
    // The repair starts on the second tick; the helper hands out its help
    // then, aims on the third and starts on the fourth
    for (int i = 0; i < 4; ++i) {
        w.sim.tick();
    }
    CHECK(helper->is_building());
    CHECK(arm_of(*helper).has_target());
}

TEST_CASE("A builder's arm points at the middle of the unit it repairs, helps build, helps arm or "
          "captures, and at the foot of one it reclaims",
          "[build][assist][arm]") {
    const ArmWork work = GENERATE(from_range(kArmWorks));
    const bool faf_exe = GENERATE(false, true);
    CAPTURE(work.name, faf_exe);
    ArmScene s(work, faf_exe);
    s.w.sim.tick();
    REQUIRE(s.arm->has_target());
    CHECK(s.arm->heading() == Catch::Approx(1.5707963).margin(1e-3));
    CHECK(s.arm->pitch() == Catch::Approx(std::atan2(work.aim_y, 4.0f)).margin(1e-3));
}

TEST_CASE("A builder's arm turns back in the tick its work ends", "[build][assist][arm]") {
    const ArmWork work = GENERATE(from_range(kArmWorks));
    CAPTURE(work.name);
    ArmScene s(work, false);
    s.w.sim.tick();
    REQUIRE(s.arm->has_target());
    tick_until([&] { s.w.sim.tick(); }, "the work ends", 400,
               [&] { return s.eng->command_queue().empty(); });
    CHECK_FALSE(s.arm->has_target());
    CHECK(s.arm->heading() == 0.0f);
    CHECK_FALSE(s.eng->builder_on_target());
}

TEST_CASE("A builder whose orders are cleared turns its arm back at once, its work begun or "
          "waiting for the arm",
          "[build][assist][arm]") {
    const ArmWork work = GENERATE(from_range(kArmWorks));
    const int ticks = GENERATE(1, 6);
    CAPTURE(work.name, ticks);
    ArmScene s(work, false);
    for (int i = 0; i < ticks; ++i) {
        s.w.sim.tick();
    }
    REQUIRE(s.arm->has_target());
    osc::sim::SimContext ctx = s.w.sim.sim_context();
    s.eng->clear_commands(ctx);
    CHECK_FALSE(s.arm->has_target());
    CHECK_FALSE(s.eng->has_unit_state("Repairing"));
    CHECK_FALSE(s.eng->silo_assist_id());
}

TEST_CASE("A guard's arm turns back in the tick its help ends, its guard going on",
          "[build][assist][guard][arm]") {
    AssistSim w;
    Unit* eng = w.engineer("eng", 16.0f);
    Unit* helper = w.engineer("helper", 14.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    helper->push_command(order(CommandType::Guard, *eng, 2), true);
    tick_until([&] { w.sim.tick(); }, "the guard helps", 20, [&] { return helper->is_building(); });
    REQUIRE(arm_of(*helper).has_target());
    tick_until([&] { w.sim.tick(); }, "the help ends", 200, [&] { return !helper->is_building(); });
    CHECK_FALSE(arm_of(*helper).has_target());
    REQUIRE_FALSE(helper->command_queue().empty());
    CHECK(helper->command_queue().front().type == CommandType::Guard);
}

TEST_CASE("A repairer's script clears the work it took over as its repair, or its help with a "
          "build or a missile, ends",
          "[build][assist]") {
    const ArmWork work = GENERATE(from_range(kArmWorks));
    const bool cleared = GENERATE(false, true);
    CAPTURE(work.name, cleared);
    ArmScene s(work, false);
    run(s.w.L, "function Builder:ClearWork() table.insert(log, self.name .. ' clears') end");
    for (int i = 0; i < 6; ++i) {
        s.w.sim.tick();
    }
    s.w.log();
    if (cleared) {
        osc::sim::SimContext ctx = s.w.sim.sim_context();
        s.eng->clear_commands(ctx);
    } else {
        tick_until([&] { s.w.sim.tick(); }, "the work ends", 400,
                   [&] { return s.eng->command_queue().empty(); });
    }
    CHECK(s.w.log() == (work.type == CommandType::Repair ? "eng clears,eng stop" : ""));
}

TEST_CASE("A captor's arm takes its target before its script gives the capture's costs",
          "[build][arm]") {
    AssistSim w;
    run(w.L, "Builder.GetCaptureCosts = function(self) "
             "table.insert(log, self.name .. ' costs') return 10, 10, 0 end "
             "Builder.OnStartCapture = function(self) "
             "table.insert(log, self.name .. ' start capture') end");
    w.sim.add_army("ARMY_1", "ARMY_1");
    w.sim.add_army("ARMY_2", "ARMY_2");
    w.site->set_army(1);
    w.site->set_is_being_built(false);
    w.site->set_fraction_complete(1.0f);
    Unit* eng = w.engineer("eng", 16.0f);
    eng->set_army(0);
    eng->push_command(order(CommandType::Capture, *w.site, 1), true);
    w.sim.tick();
    CHECK(w.log() == "eng arm,eng costs,eng start capture");
}

TEST_CASE("A repair of a unit under construction starts once the builder's arm is on it",
          "[build][assist][arm]") {
    AssistSim w;
    Unit* eng = w.engineer("eng", 16.0f);
    auto& arm = *eng->manipulators().front();
    arm.set_enabled(false);
    eng->set_builder_on_target(false);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    w.sim.tick();
    CHECK(w.log() == "eng arm");
    for (int i = 0; i < 3; ++i) {
        w.sim.tick();
        CHECK_FALSE(eng->is_building());
        CHECK(arm_of(*eng).has_target());
    }
    CHECK(w.log().empty());
    CHECK(w.site->fraction_complete() <= 0.1f);

    // Enabled, the arm turns after the next tick's order, and the order
    // after that finds it on target
    arm.set_enabled(true);
    w.sim.tick();
    CHECK_FALSE(eng->is_building());
    w.sim.tick();
    CHECK(eng->is_building());
    CHECK(w.log() == "eng start Repair");
}

TEST_CASE("A paused repairer of a unit under construction holds it without work",
          "[build][assist][pause]") {
    AssistSim w;
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the repair starts", 10, [&] { return eng->is_building(); });
    const osc::f32 frac = w.site->fraction_complete();
    eng->set_paused(true);
    for (int i = 0; i < 20; ++i) {
        w.sim.tick();
    }
    CHECK(eng->is_building());
    CHECK(eng->command_queue().size() == 1);
    CHECK(w.site->fraction_complete() == frac);
    eng->set_paused(false);
    w.sim.tick();
    CHECK(w.site->fraction_complete() > frac);
}

TEST_CASE("A repairer paused before it starts waits at its target until a retry after unpause",
          "[build][assist][pause]") {
    AssistSim w;
    Unit* eng = w.engineer("eng", 16.0f);
    eng->set_paused(true);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    for (int i = 0; i < 15; ++i) {
        w.sim.tick();
        CHECK_FALSE(eng->is_building());
    }
    CHECK(eng->command_queue().size() == 1);
    CHECK(arm_of(*eng).has_target());
    // On target from the second tick, the order meets the pause there and
    // retries each 9th tick: the 20th, the 5th after the unpause.
    eng->set_paused(false);
    for (int i = 0; i < 4; ++i) {
        w.sim.tick();
        CHECK_FALSE(eng->is_building());
    }
    w.sim.tick();
    CHECK(eng->is_building());
}

TEST_CASE("A guard paused before it helps a build waits until a retry after unpause",
          "[build][assist][pause]") {
    AssistSim w;
    Unit* eng = w.engineer("eng", 16.0f);
    Unit* helper = w.engineer("helper", 14.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    helper->set_paused(true);
    helper->push_command(order(CommandType::Guard, *eng, 2), true);
    for (int i = 0; i < 15; ++i) {
        w.sim.tick();
        CHECK_FALSE(helper->is_building());
    }
    // The helper's arm is on the build from the fourth tick, where it meets
    // the pause, then each 9th: the 22nd, the 7th after the unpause.
    helper->set_paused(false);
    for (int i = 0; i < 6; ++i) {
        w.sim.tick();
        CHECK_FALSE(helper->is_building());
    }
    w.sim.tick();
    CHECK(helper->is_building());
}

TEST_CASE("A guard paused before building its ward consumes its retry timer once per tick",
          "[build][assist][guard][pause]") {
    AssistSim w;
    Unit* eng = w.engineer("eng", 16.0f);
    eng->set_paused(true);
    eng->push_command(order(CommandType::Guard, *w.site, 1), true);
    for (int tick = 0; tick < 15; ++tick) {
        w.sim.tick();
        CHECK_FALSE(eng->is_building());
    }
    // Its help starts 6 ticks on, the arm arriving on tick 8, then retries
    // on ticks 17 and 26. Unpausing on tick 15 leaves two ticks to wait.
    eng->set_paused(false);
    w.sim.tick();
    CHECK_FALSE(eng->is_building());
    w.sim.tick();
    CHECK(eng->is_building());
}

TEST_CASE("A paused guard helping a build holds it and adds nothing", "[build][assist][pause]") {
    AssistSim w;
    Unit* eng = w.engineer("eng", 16.0f);
    Unit* helper = w.engineer("helper", 14.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    helper->push_command(order(CommandType::Guard, *eng, 2), true);
    tick_until([&] { w.sim.tick(); }, "the helper starts building", 10,
               [&] { return helper->is_building(); });
    helper->set_paused(true);
    const osc::f32 before = w.site->fraction_complete();
    w.sim.tick();
    const osc::f32 step = w.site->fraction_complete() - before;
    w.sim.tick();
    CHECK(helper->is_building());
    CHECK(w.site->fraction_complete() - before == Catch::Approx(2 * step));
    CHECK(step == Catch::Approx(0.01f));
}

TEST_CASE("A paused repairer of a damaged unit holds it without work", "[build][assist][pause]") {
    AssistSim w;
    w.site->set_unit_id("site");
    w.site->set_is_being_built(false);
    w.site->set_fraction_complete(1.0f);
    w.site->set_health(50.0f);
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the repair starts", 10, [&] { return eng->is_repairing(); });
    const osc::f32 hp = w.site->health();
    REQUIRE(hp > 50.0f);
    eng->set_paused(true);
    for (int i = 0; i < 5; ++i) {
        w.sim.tick();
    }
    CHECK(eng->is_repairing());
    CHECK(w.site->health() == hp);
    eng->set_paused(false);
    w.sim.tick();
    CHECK(w.site->health() > hp);
}

TEST_CASE("A builder that must face its target turns to it before it repairs",
          "[build][assist][face]") {
    AssistSim w;
    Unit* eng = w.engineer("eng", 16.0f);
    Unit::Drive drive;
    drive.turn_rate = 1.5f;
    drive.turn_degrees = 1.5f * 57.29578f;
    eng->set_drive(drive);
    eng->set_need_to_face_target_to_build(true);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    w.sim.tick();
    CHECK(w.log() == "eng arm");
    CHECK_FALSE(eng->is_building());
    const int ticks = 1 + tick_until([&] { w.sim.tick(); }, "the builder turns to it and starts",
                                     60, [&] { return eng->is_building(); });
    CHECK(ticks > 5);
    CHECK(w.log() == "eng start Repair");
    CHECK(osc::sim::quat_yaw(eng->orientation()) > 1.2f);
    CHECK(eng->attack_facing().x == 0.0f);
    CHECK(eng->attack_facing().z == 0.0f);
}

TEST_CASE("A guard that must face what it helps build turns to it first", "[build][assist][face]") {
    AssistSim w;
    Unit* eng = w.engineer("eng", 16.0f);
    Unit* helper = w.engineer("helper", 14.0f);
    Unit::Drive drive;
    drive.turn_rate = 1.5f;
    drive.turn_degrees = 1.5f * 57.29578f;
    helper->set_drive(drive);
    helper->set_need_to_face_target_to_build(true);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    helper->push_command(order(CommandType::Guard, *eng, 2), true);
    w.sim.tick();
    w.sim.tick();
    CHECK_FALSE(helper->is_building());
    tick_until([&] { w.sim.tick(); }, "the helper turns to the build and starts", 60,
               [&] { return helper->is_building(); });
    CHECK(osc::sim::quat_yaw(helper->orientation()) > 1.2f);
}

TEST_CASE("Repairing a script set goes when a repair of a damaged unit ends, done or stopped",
          "[build][assist][repair]") {
    AssistSim w;
    w.script_sets_repairing();
    w.site->set_is_being_built(false);
    w.site->set_fraction_complete(1.0f);
    w.site->set_health(50.0f);
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the repair starts", 10, [&] { return eng->is_repairing(); });
    REQUIRE(eng->has_unit_state("Repairing"));
    tick_until([&] { w.sim.tick(); }, "the repair ends", 200, [&] { return !eng->is_repairing(); });
    REQUIRE(w.site->health() == w.site->max_health());
    CHECK_FALSE(eng->has_unit_state("Repairing"));

    w.site->set_health(50.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 2), true);
    tick_until([&] { w.sim.tick(); }, "the second repair starts", 10,
               [&] { return eng->is_repairing(); });
    REQUIRE(eng->has_unit_state("Repairing"));
    eng->push_command(order(CommandType::Stop, *w.site, 3), true);
    w.sim.tick();
    REQUIRE_FALSE(eng->is_repairing());
    CHECK_FALSE(eng->has_unit_state("Repairing"));
}

TEST_CASE("Repairing a script set goes when a repair of a unit under construction ends, done or "
          "stopped",
          "[build][assist][repair]") {
    AssistSim w;
    w.script_sets_repairing();
    Unit* eng = w.engineer("eng", 16.0f);
    Unit* helper = w.engineer("helper", 14.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    helper->push_command(order(CommandType::Guard, *eng, 2), true);
    tick_until([&] { w.sim.tick(); }, "the repair and its help start", 10,
               [&] { return eng->is_building() && helper->is_building(); });
    REQUIRE(eng->has_unit_state("Repairing"));
    REQUIRE(helper->has_unit_state("Repairing"));
    eng->push_command(order(CommandType::Stop, *w.site, 3), true);
    helper->push_command(order(CommandType::Stop, *w.site, 4), true);
    tick_until([&] { w.sim.tick(); }, "the repair and its help stop", 10,
               [&] { return !eng->is_building() && !helper->is_building(); });
    CHECK_FALSE(eng->has_unit_state("Repairing"));
    CHECK_FALSE(helper->has_unit_state("Repairing"));

    eng->push_command(order(CommandType::Repair, *w.site, 5), true);
    tick_until([&] { w.sim.tick(); }, "the second repair starts", 10,
               [&] { return eng->is_building(); });
    REQUIRE(eng->has_unit_state("Repairing"));
    tick_until([&] { w.sim.tick(); }, "the second repair ends", 200,
               [&] { return !eng->is_building(); });
    REQUIRE(w.site->fraction_complete() == 1.0f);
    CHECK_FALSE(eng->has_unit_state("Repairing"));
}

TEST_CASE("A repairer's focus is the unit it repairs, and nothing once it is done or stopped",
          "[build][assist][repair]") {
    AssistSim w;
    w.site->set_is_being_built(false);
    w.site->set_fraction_complete(1.0f);
    w.site->set_health(50.0f);
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the repair starts", 10, [&] { return eng->is_repairing(); });
    CHECK(eng->focus_id() == w.site->entity_id());
    tick_until([&] { w.sim.tick(); }, "the repair ends", 200, [&] { return !eng->is_repairing(); });
    REQUIRE(w.site->health() == w.site->max_health());
    CHECK_FALSE(eng->focus_id());

    w.site->set_health(50.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 2), true);
    tick_until([&] { w.sim.tick(); }, "the second repair starts", 10,
               [&] { return eng->is_repairing(); });
    REQUIRE(eng->focus_id() == w.site->entity_id());
    eng->push_command(order(CommandType::Stop, *w.site, 3), true);
    w.sim.tick();
    CHECK_FALSE(eng->focus_id());
}

TEST_CASE("A repairer is Repairing once its OnStartBuild has run, not during it",
          "[build][assist][repair]") {
    SECTION("a damaged unit") {
        AssistSim w;
        w.records_repairing();
        w.site->set_is_being_built(false);
        w.site->set_fraction_complete(1.0f);
        w.site->set_health(50.0f);
        Unit* eng = w.engineer("eng", 16.0f);
        eng->push_command(order(CommandType::Repair, *w.site, 1), true);
        tick_until([&] { w.sim.tick(); }, "the repair starts", 10,
                   [&] { return eng->is_repairing(); });
        const std::string log = w.log();
        CHECK(log.find("eng repairing false,eng start Repair") != std::string::npos);
        CHECK(log.find("repairing true") == std::string::npos);
        CHECK(eng->has_unit_state("Repairing"));
    }
    SECTION("a unit under construction, and a guard's help with it") {
        AssistSim w;
        w.records_repairing();
        Unit* eng = w.engineer("eng", 16.0f);
        Unit* helper = w.engineer("helper", 14.0f);
        eng->push_command(order(CommandType::Repair, *w.site, 1), true);
        helper->push_command(order(CommandType::Guard, *eng, 2), true);
        tick_until([&] { w.sim.tick(); }, "the repair and its help start", 10,
                   [&] { return eng->is_building() && helper->is_building(); });
        const std::string log = w.log();
        CHECK(log.find("eng repairing false,eng start Repair") != std::string::npos);
        CHECK(log.find("helper repairing false,helper start Repair") != std::string::npos);
        CHECK(log.find("repairing true") == std::string::npos);
        CHECK(eng->has_unit_state("Repairing"));
        CHECK(helper->has_unit_state("Repairing"));
    }
}

TEST_CASE("A repair ends once its target moves, or once an aircraft is in the air",
          "[build][assist][repair]") {
    struct Case {
        const char* what;
        bool flies;
        const char* layer;
        bool being_built;
        bool moves;
        bool goes_on;
    };
    for (const Case& c : {
             Case{"a tank that moves", false, "Land", false, true, false},
             Case{"a tank that stays", false, "Land", false, false, true},
             Case{"an aircraft in the air", true, "Air", false, false, false},
             Case{"a landed aircraft that moves", true, "Land", false, true, true},
             Case{"an unfinished unit that moves", false, "Land", true, true, false},
             Case{"an unfinished aircraft in the air", true, "Air", true, false, true},
         }) {
        CAPTURE(c.what);
        AssistSim w;
        w.site->set_is_being_built(c.being_built);
        w.site->set_fraction_complete(c.being_built ? 0.1f : 1.0f);
        w.site->set_health(c.being_built ? 10.0f : 50.0f);
        Unit* eng = w.engineer("eng", 16.0f);
        eng->push_command(order(CommandType::Repair, *w.site, 1), true);
        const auto working = [&] { return eng->is_repairing() || eng->is_building(); };
        tick_until([&] { w.sim.tick(); }, "the repair starts", 10, working);
        if (c.flies) {
            w.site->set_motion_type("RULEUMT_Air");
        }
        w.site->set_layer(c.layer);
        if (c.moves) {
            w.site->set_position({20.5f, 0.0f, 20.0f});
        }
        w.sim.tick();
        w.sim.tick();
        CHECK(working() == c.goes_on);
        CHECK(eng->command_queue().empty() != c.goes_on);
    }
}

TEST_CASE("A guard repairs what it guards only while it stands still", "[build][assist][repair]") {
    AssistSim w;
    w.site->set_is_being_built(false);
    w.site->set_fraction_complete(1.0f);
    w.site->set_health(50.0f);
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Guard, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the guard repairs", 20, [&] { return eng->is_repairing(); });
    for (int i = 1; i <= 5; ++i) {
        w.site->set_position({20.0f + 0.1f * static_cast<osc::f32>(i), 0.0f, 20.0f});
        w.sim.tick();
    }
    const osc::f32 hp = w.site->health();
    w.sim.tick();
    CHECK_FALSE(eng->is_repairing());
    CHECK(w.site->health() == hp);
    REQUIRE_FALSE(eng->command_queue().empty());
    CHECK(eng->command_queue().front().type == CommandType::Guard);
    tick_until([&] { w.sim.tick(); }, "the guard repairs again once it stands", 20,
               [&] { return eng->is_repairing(); });
}

TEST_CASE("A helper with no build rate takes up the build it guards and adds no work",
          "[build][assist][guard]") {
    // Moho's build bots (ura0001, BuildRate 0): the build is their parent's,
    // their own start and stop show it (probed 2026-10-23, `buildbots`).
    AssistSim w;
    Unit* eng = w.engineer("eng", 16.0f);
    Unit* bot = w.engineer("bot", 14.0f);
    bot->set_build_rate(0.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    // The original's guard of the frame ends with it, one of its builder goes
    // on; the engine keeps both (as the test of a guard's help above pins).
    bool guards_builder = false;
    SECTION("guarding the unit under construction") {
        bot->push_command(order(CommandType::Guard, *w.site, 2), true);
    }
    SECTION("guarding its builder") {
        bot->push_command(order(CommandType::Guard, *eng, 2), true);
        guards_builder = true;
    }
    tick_until([&] { w.sim.tick(); }, "the bot takes up the build", 40,
               [&] { return bot->is_building(); });
    CHECK(bot->build_target_id() == w.site->entity_id());
    CHECK(w.log().find("bot start Repair") != std::string::npos);
    CHECK(bot->economy().consumption_mass == 0);
    CHECK(bot->economy().consumption_energy == 0);

    // The engineer's rate alone: 10 of a BuildTime of 100 a second
    const osc::f32 before = w.site->fraction_complete();
    w.sim.tick();
    CHECK(w.site->fraction_complete() - before == Catch::Approx(0.01f).margin(1e-5f));
    CHECK(bot->work_progress() == Catch::Approx(w.site->fraction_complete()).margin(0.011f));

    tick_until(
        [&] {
            w.sim.tick();
            if (w.site->is_being_built()) {
                CHECK(bot->is_building());
            }
        },
        "the site is built", 300, [&] { return !w.site->is_being_built(); });
    w.sim.tick();
    CHECK(w.log().find("bot stop") != std::string::npos);
    CHECK_FALSE(bot->is_building());
    if (guards_builder) {
        REQUIRE(bot->command_queue().size() == 1);
        CHECK(bot->command_queue().front().type == CommandType::Guard);
    }
}

TEST_CASE("A helper with no build rate leaves the build's completion to a builder that works on it",
          "[build][assist][guard]") {
    AssistSim w;
    Unit* bot = w.engineer("bot", 14.0f);
    bot->set_build_rate(0.0f);
    bot->push_command(order(CommandType::Guard, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the bot takes up the build", 40,
               [&] { return bot->is_building(); });
    w.site->set_health(100.0f);
    w.site->set_fraction_complete(1.0f);
    for (int t = 0; t < 5; ++t) {
        w.sim.tick();
        REQUIRE(w.site->is_being_built());
    }
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 2), true);
    tick_until([&] { w.sim.tick(); }, "the engineer completes it", 5,
               [&] { return !w.site->is_being_built(); });
}

TEST_CASE("A finished unit hears its creator as its builder, whoever completes it",
          "[build][assist]") {
    const bool creator_stands = GENERATE(true, false);
    CAPTURE(creator_stands);
    AssistSim w;
    run(w.L, R"(
        function hear_built(site)
            site.OnStopBeingBuilt = function(self, builder)
                table.insert(log, 'built by ' .. tostring(builder and builder.name))
            end
        end
    )");
    lua_getglobal(w.L, "hear_built");
    lua_rawgeti(w.L, LUA_REGISTRYINDEX, w.site->lua_table_ref());
    REQUIRE(lua_pcall(w.L, 1, 0, 0) == 0);
    Unit* creator = w.engineer("creator", 50.0f);
    w.site->set_creator_id(creator->entity_id());
    if (!creator_stands) {
        creator->mark_destroyed();
    }
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the site is built", 300,
               [&] { return !w.site->is_being_built(); });
    CHECK(w.log().find(creator_stands ? "built by creator" : "built by nil") != std::string::npos);
}

TEST_CASE("A guard's help with a build goes on to its end though its ward leaves it or is gone, "
          "and its script hears it stop",
          "[build][assist][guard]") {
    enum class Ward { Stops, Moves, Gone };
    const Ward ward = GENERATE(Ward::Stops, Ward::Moves, Ward::Gone);
    CAPTURE(static_cast<int>(ward));
    AssistSim w;
    Unit* eng = w.engineer("eng", 16.0f);
    Unit* helper = w.engineer("helper", 14.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    helper->push_command(order(CommandType::Guard, *eng, 2), true);
    tick_until([&] { w.sim.tick(); }, "the helper starts building", 10,
               [&] { return helper->is_building(); });
    w.log();

    if (ward == Ward::Gone) {
        const osc::sim::EntityId id = eng->entity_id();
        eng->mark_destroyed();
        w.sim.entity_registry().unregister_entity(id);
    } else {
        UnitCommand leave;
        leave.type = ward == Ward::Stops ? CommandType::Stop : CommandType::Move;
        leave.target_pos = {10.0f, 0.0f, 20.0f};
        leave.command_id = 3;
        eng->push_command(leave, true);
    }
    tick_until(
        [&] {
            w.sim.tick();
            REQUIRE(helper->is_building() == w.site->is_being_built());
        },
        "the site is built", 300, [&] { return !w.site->is_being_built(); });
    CHECK(w.log() == (ward == Ward::Gone ? "helper stop" : "eng stop,helper stop"));
    w.sim.tick();
    REQUIRE(helper->command_queue().size() == (ward == Ward::Gone ? 0u : 1u));
}

TEST_CASE("A repair of a unit under construction goes on with its damage once it is built, as the "
          "same work",
          "[build][assist][repair]") {
    const bool by_guard = GENERATE(true, false);
    const bool alone = GENERATE(true, false);
    CAPTURE(by_guard, alone);
    AssistSim w;
    w.site->set_fraction_complete(0.5f);
    w.site->set_health(30.0f);
    Unit* other = alone ? nullptr : w.engineer("other", 18.0f);
    Unit* eng = w.engineer("eng", 16.0f);
    if (other) {
        other->push_command(order(CommandType::Repair, *w.site, 1), true);
    }
    eng->push_command(order(by_guard ? CommandType::Guard : CommandType::Repair, *w.site, 2), true);
    tick_until([&] { w.sim.tick(); }, "the site is built", 100,
               [&] { return !w.site->is_being_built(); });
    REQUIRE(w.site->health() < 90.0f);
    const auto own = [&] {
        const std::string heard = w.log();
        const auto at = heard.find("eng st");
        return at == std::string::npos ? std::string() : heard.substr(at);
    };
    CHECK(own() == "eng start Repair");
    if (other) {
        other->push_command(order(CommandType::Stop, *w.site, 3), true);
    }
    tick_until(
        [&] {
            const osc::f32 before = w.site->health();
            w.sim.tick();
            if (w.site->health() < 100.0f) {
                REQUIRE(w.site->health() > before);
                REQUIRE(eng->has_unit_state("Repairing"));
                REQUIRE(own().empty());
            }
        },
        "the site is whole", 100, [&] { return w.site->health() >= 100.0f; });
    CHECK(own() == "eng stop");
    CHECK_FALSE(eng->has_unit_state("Repairing"));
}

TEST_CASE("A repairer with no build rate takes up a damaged unit's repair and heals nothing",
          "[build][assist][repair]") {
    AssistSim w;
    w.site->set_is_being_built(false);
    w.site->set_fraction_complete(1.0f);
    w.site->set_health(50.0f);
    Unit* bot = w.engineer("bot", 16.0f);
    bot->set_build_rate(0.0f);
    bot->push_command(order(CommandType::Repair, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the bot takes up the repair", 10,
               [&] { return bot->is_repairing(); });
    CHECK(w.log() == "bot arm,bot start Repair");
    for (int tick = 0; tick < 30; ++tick) {
        w.sim.tick();
        CHECK(bot->is_repairing());
    }
    CHECK(w.site->health() == 50.0f);
    CHECK(bot->focus_id() == w.site->entity_id());
    CHECK(bot->command_queue().size() == 1);
    bot->set_build_rate(10.0f);
    w.sim.tick();
    CHECK(w.site->health() > 50.0f);
}

TEST_CASE("Each build step brings a unit under construction level with its health first, so a "
          "fresh frame's first hit point counts",
          "[build][assist]") {
    AssistSim w;
    w.site->set_health(1.0f);
    w.site->set_fraction_complete(0.0f);
    Unit* eng = w.engineer("eng", 16.0f);
    const auto first_steps = [&](osc::f32 rate) {
        eng->set_build_rate(rate);
        eng->push_command(order(CommandType::Repair, *w.site, 1), true);
        tick_until([&] { w.sim.tick(); }, "the first build step", 10,
                   [&] { return w.site->fraction_complete() != 0.0f; });
    };
    SECTION("a step smaller than that hit point's share of 100 lifts it to the share") {
        first_steps(0.5f); // 0.0005 a step against 0.01
        CHECK(w.site->fraction_complete() == Catch::Approx(0.01f));
        CHECK(w.site->health() == Catch::Approx(1.05f));
        w.sim.tick();
        CHECK(w.site->fraction_complete() == Catch::Approx(0.0105f));
        CHECK(w.site->health() == Catch::Approx(1.1f));
    }
    SECTION("a larger step adds to the fraction, the health a hit point ahead") {
        first_steps(20.0f); // 0.02 a step
        CHECK(w.site->fraction_complete() == Catch::Approx(0.02f));
        CHECK(w.site->health() == Catch::Approx(3.0f));
        w.sim.tick();
        CHECK(w.site->fraction_complete() == Catch::Approx(0.04f));
        CHECK(w.site->health() == Catch::Approx(5.0f));
    }
    CHECK(eng->work_progress() == w.site->fraction_complete());
}

TEST_CASE("A slow helper's step brings the unit it helps build level with its health",
          "[build][assist][guard]") {
    AssistSim w;
    w.site->set_health(1.0f);
    w.site->set_fraction_complete(0.0f);
    Unit* eng = w.engineer("eng", 16.0f);
    eng->set_build_rate(20.0f);
    Unit* helper = w.engineer("helper", 14.0f);
    helper->set_build_rate(0.5f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    helper->push_command(order(CommandType::Guard, *eng, 2), true);
    tick_until([&] { w.sim.tick(); }, "the helper starts building", 20,
               [&] { return helper->is_building(); });
    w.sim.tick();
    w.sim.tick();
    // The helper's step of 0.0005 is the last one in front of its health
    CHECK(w.site->health() ==
          Catch::Approx(w.site->max_health() * w.site->fraction_complete() + 0.05f));
    CHECK(helper->work_progress() == w.site->fraction_complete());
}

TEST_CASE("A unit damaged while it is being built is finished with that damage",
          "[build][assist]") {
    AssistSim w;
    w.site->set_fraction_complete(0.995f);
    w.site->set_health(50.0f);
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the site is built", 10,
               [&] { return !w.site->is_being_built(); });
    CHECK(w.site->health() == Catch::Approx(51.0f));
}

namespace {

/// OnBuildProgress and OnBeingBuiltProgress, heard in `progress` as "<who> <band>": the first of
/// 0.25, 0.5 and 0.75 the call's old and new fractions straddle, " from 0" after it for an old of
/// 0.
void listen_to_progress(AssistSim& w) {
    const std::string code = R"(
        progress = {}
        local function heard(who, old, new)
            local band = 'none'
            for _, b in {0.25, 0.5, 0.75} do
                if band == 'none' and old < b and new >= b then band = tostring(b) end
            end
            table.insert(progress, who .. ' ' .. band .. (old == 0 and ' from 0' or ''))
        end
        function Builder:OnBuildProgress(unit, old, new) heard(self.name, old, new) end
        Site = {OnBeingBuiltProgress = function(self, builder, old, new)
            heard('site:' .. builder.name, old, new)
        end}
        Site.__index = Site
    )";
    REQUIRE(luaL_loadbuffer(w.L, code.c_str(), code.size(), "progress") == 0);
    REQUIRE(lua_pcall(w.L, 0, 0, 0) == 0);
    lua_rawgeti(w.L, LUA_REGISTRYINDEX, w.site->lua_table_ref());
    lua_getglobal(w.L, "Site");
    lua_setmetatable(w.L, -2);
    lua_pop(w.L, 1);
}

std::string progress(AssistSim& w) {
    const std::string code = "local s = table.concat(progress, ','); progress = {}; return s";
    REQUIRE(luaL_loadbuffer(w.L, code.c_str(), code.size(), "p") == 0);
    REQUIRE(lua_pcall(w.L, 0, 1, 0) == 0);
    std::string v = lua_tostring(w.L, -1);
    lua_pop(w.L, 1);
    return v;
}

} // namespace

TEST_CASE("A builder and what it builds hear each quarter the build passes",
          "[build][assist][build-progress]") {
    // Moho's CBuildTaskHelper::UpdateWorkProgress: crossing 0.25, 0.5 or 0.75
    // since the builder last looked, OnBuildProgress(unit, old, new) and
    // OnBeingBuiltProgress(builder, old, new). The site goes 0.01 a tick.
    AssistSim w;
    listen_to_progress(w);
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the site is built", 240,
               [&] { return !w.site->is_being_built(); });
    CHECK(progress(w) == "eng 0.25,site:eng 0.25,eng 0.5,site:eng 0.5,eng 0.75,site:eng 0.75");
}

TEST_CASE("A builder that joins a build late hears it passed the quarters behind it, from 0",
          "[build][assist][build-progress]") {
    // Its build task's fraction starts at 0: one call for the two quarters behind it
    AssistSim w;
    w.site->set_fraction_complete(0.6f);
    listen_to_progress(w);
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the builder's first step", 10,
               [&] { return w.site->fraction_complete() > 0.6f; });
    CHECK(progress(w) == "eng 0.25 from 0,site:eng 0.25 from 0");
}

TEST_CASE("A builder paused through a quarter hears it on resuming, but not on FAF's executable",
          "[build][assist][build-progress][pause]") {
    // Retail's build task keeps what a paused builder last saw; FAF's copies
    // the fraction in while it is paused.
    for (const bool faf : {false, true}) {
        CAPTURE(faf);
        AssistSim w;
        osc::sim::set_sim(w.L, &w.sim); // the sim's own state holds it, as in a game
        w.sim.set_faf_exe(faf);
        w.site->set_fraction_complete(0.3f);
        listen_to_progress(w);
        Unit* eng = w.engineer("eng", 16.0f);
        Unit* other = w.engineer("other", 24.0f);
        eng->push_command(order(CommandType::Repair, *w.site, 1), true);
        other->push_command(order(CommandType::Repair, *w.site, 2), true);
        tick_until([&] { w.sim.tick(); }, "both builders start", 10,
                   [&] { return eng->is_building() && other->is_building(); });
        REQUIRE(w.site->fraction_complete() < 0.45f);
        progress(w);
        eng->set_paused(true);
        tick_until([&] { w.sim.tick(); }, "the other builder takes it past 0.5 alone", 60,
                   [&] { return w.site->fraction_complete() >= 0.55f; });
        CHECK(progress(w) == "other 0.5,site:other 0.5");
        eng->set_paused(false);
        w.sim.tick();
        CHECK(progress(w) == (faf ? "" : "eng 0.5,site:eng 0.5"));
    }
}

TEST_CASE("A helper with no build rate still hears the quarters others build",
          "[build][assist][build-progress]") {
    // It isn't paused: Moho's UpdateWorkProgress runs with nothing consumed
    AssistSim w;
    listen_to_progress(w);
    Unit* eng = w.engineer("eng", 16.0f);
    Unit* idle = w.engineer("idle", 24.0f);
    idle->set_build_rate(0.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    idle->push_command(order(CommandType::Repair, *w.site, 2), true);
    tick_until([&] { w.sim.tick(); }, "the site is built", 240,
               [&] { return !w.site->is_being_built(); });
    const std::string heard = progress(w);
    for (const char* band : {"idle 0.25", "idle 0.5", "idle 0.75"}) {
        CAPTURE(band);
        CHECK(heard.find(band) != std::string::npos);
    }
}

TEST_CASE("A repair, and a guard's help with it, hear OnAssignedFocusEntity just before "
          "OnStartBuild",
          "[build][assist][focus]") {
    // CBuildTaskHelper::SetFocus: the focus set, OnAssignedFocusEntity (self
    // alone), then OnStartBuild; its OnStopBuild clears the focus, which
    // calls nothing
    AssistSim w;
    const std::string code = R"(
        function Builder:OnAssignedFocusEntity(...)
            table.insert(log, self.name .. ' focus ' .. arg.n)
        end
    )";
    REQUIRE(luaL_loadbuffer(w.L, code.c_str(), code.size(), "focus") == 0);
    REQUIRE(lua_pcall(w.L, 0, 0, 0) == 0);
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    w.sim.tick();
    CHECK(w.log() == "eng arm");
    w.sim.tick();
    REQUIRE(eng->is_building());
    CHECK(w.log() == "eng focus 0,eng start Repair");
    w.sim.tick();
    CHECK(w.log().find("focus") == std::string::npos);

    Unit* helper = w.engineer("helper", 14.0f);
    helper->push_command(order(CommandType::Guard, *eng, 2), true);
    std::string heard;
    tick_until(
        [&] {
            w.sim.tick();
            heard += w.log() + ",";
        },
        "the helper starts building", 10, [&] { return helper->is_building(); });
    CHECK(heard.find("helper focus 0,helper start Repair") != std::string::npos);
    CHECK(heard.find("eng focus") == std::string::npos);

    eng->push_command(order(CommandType::Stop, *w.site, 3), true);
    helper->push_command(order(CommandType::Stop, *w.site, 4), true);
    w.sim.tick();
    const std::string stopped = w.log();
    CHECK(stopped.find("eng stop") != std::string::npos);
    CHECK(stopped.find("focus") == std::string::npos);
}

TEST_CASE("A guard with an order queued ends the tick its help makes its target whole",
          "[build][assist][guard][guard_abort]") {
    const bool unfinished = GENERATE(true, false);
    CAPTURE(unfinished);
    AssistSim w;
    if (!unfinished) {
        w.site->set_is_being_built(false);
        w.site->set_fraction_complete(1.0f);
    }
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Guard, *w.site, 1), true);
    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {40.0f, 0.0f, 20.0f};
    move.command_id = 2;
    eng->push_command(move, false);
    const auto whole = [&] {
        return !w.site->is_being_built() && w.site->health() >= w.site->max_health();
    };
    tick_until(
        [&] {
            w.sim.tick();
            if (!whole()) {
                REQUIRE(eng->command_queue().front().command_id == 1);
            }
        },
        "the target is whole", 400, whole);
    const auto& queue = eng->command_queue();
    CHECK(std::none_of(queue.begin(), queue.end(),
                       [](const UnitCommand& c) { return c.command_id == 1; }));
}

TEST_CASE("A guard hands out a repair only on its task's runs: every 6 ticks guarding a unit that "
          "is no engineer, the next tick guarding an engineer",
          "[build][assist][guard]") {
    const bool ward_engineer = GENERATE(false, true);
    CAPTURE(ward_engineer);
    const auto repair_starts = [&](int damaged_after) {
        AssistSim w;
        w.site->set_is_being_built(false);
        w.site->set_fraction_complete(1.0f);
        w.site->set_health(w.site->max_health());
        if (ward_engineer) {
            w.site->add_category("ENGINEER");
        }
        Unit* eng = w.engineer("eng", 16.0f);
        eng->push_command(order(CommandType::Guard, *w.site, 1), true);
        for (int t = 1; t <= 40; ++t) {
            w.sim.tick();
            if (t == damaged_after) {
                w.site->set_health(0.5f * w.site->max_health());
            }
            if (eng->is_repairing()) {
                return t;
            }
        }
        return 0;
    };
    const int early = repair_starts(2);
    const int late = repair_starts(6);
    REQUIRE(early > 0);
    REQUIRE(late > 0);
    CHECK(late - early == (ward_engineer ? 4 : 0));
}

TEST_CASE("A repair of an enhancing unit adds to its WorkProgress at the repairer's build rate "
          "over its WorkItemBuildTime, and ends with the enhancement",
          "[build][assist][enhance]") {
    AssistSim w;
    w.site->set_is_being_built(false);
    w.site->set_fraction_complete(1.0f);
    w.site->set_health(w.site->max_health());
    w.site->set_enhancing(true);
    lua_rawgeti(w.L, LUA_REGISTRYINDEX, w.site->lua_table_ref());
    lua_pushstring(w.L, "WorkItemBuildTime");
    lua_pushnumber(w.L, 100);
    lua_rawset(w.L, -3);
    lua_pop(w.L, 1);
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the repair starts", 20, [&] { return eng->is_repairing(); });
    const osc::f32 before = w.site->work_progress();
    for (int t = 0; t < 5; ++t) {
        w.sim.tick();
    }
    CHECK(w.site->work_progress() - before == Catch::Approx(0.05).margin(1e-5));
    CHECK(w.site->health() == w.site->max_health());

    w.site->set_enhancing(false);
    w.sim.tick();
    CHECK_FALSE(eng->is_repairing());
    CHECK(eng->command_queue().empty());
}

namespace {

void works_on_enhancement(AssistSim& w, bool on) {
    w.site->set_enhancing(on);
    lua_rawgeti(w.L, LUA_REGISTRYINDEX, w.site->lua_table_ref());
    lua_pushstring(w.L, "WorkItem");
    if (on) {
        lua_pushstring(w.L, "AdvancedEngineering");
    } else {
        lua_pushnil(w.L);
    }
    lua_rawset(w.L, -3);
    lua_pushstring(w.L, "WorkItemBuildTime");
    lua_pushnumber(w.L, 100);
    lua_rawset(w.L, -3);
    lua_pop(w.L, 1);
}

Unit* enhancement_helper(AssistSim& w) {
    w.sim.set_victory_condition("sandbox");
    w.sim.add_army("ARMY_1", "ARMY_1");
    w.sim.get_army(0)->set_extra_storage(1000.0, 1000.0);
    w.sim.get_army(0)->set_stored_resources(1000.0, 1000.0);
    w.site->set_army(0);
    w.site->set_is_being_built(false);
    w.site->set_fraction_complete(1.0f);
    w.site->set_health(50.0f);
    run(w.L, "function Builder:InheritWork(target) "
             "table.insert(log, self.name .. ' inherits ' .. tostring(target.WorkItem)) end "
             "function Builder:ClearWork() table.insert(log, self.name .. ' clears') end");
    Unit* eng = w.engineer("eng", 16.0f);
    eng->set_army(0);
    eng->add_category("PATROLHELPER");
    return eng;
}

size_t occurrences(const std::string& text, const std::string& what) {
    size_t n = 0;
    for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) {
        ++n;
    }
    return n;
}

} // namespace

TEST_CASE("A repair task made for an enhancing unit takes over its work as it is made: a repair "
          "order's as the order begins, a guard's or a patrol's as it hands the help out",
          "[build][assist][enhance]") {
    const CommandType given =
        GENERATE(CommandType::Repair, CommandType::Guard, CommandType::Patrol);
    const bool enhancing = GENERATE(false, true);
    CAPTURE(static_cast<int>(given), enhancing);
    AssistSim w;
    Unit* eng = enhancement_helper(w);
    works_on_enhancement(w, enhancing);
    eng->manipulators().front()->set_enabled(false);
    if (given == CommandType::Patrol) {
        // A patrol finds what it helps by its shape in the collision cells, as in a game.
        w.sim.entity_registry().init_spatial_grid(64, 64);
        osc::sim::CollisionShape shape;
        shape.type = osc::sim::CollisionShapeType::BOX;
        shape.sx = 0.5f;
        shape.sy = 0.5f;
        shape.sz = 0.5f;
        w.site->set_collision_shape(shape);
        UnitCommand leg;
        leg.type = CommandType::Patrol;
        leg.target_pos = {0.0f, 0.0f, 20.0f};
        leg.command_id = 1;
        eng->push_command(leg, true);
    } else {
        eng->push_command(order(given, *w.site, 1), true);
    }
    w.sim.tick();
    tick_until([&] { w.sim.tick(); }, "the repair task is made", 40,
               [&] { return eng->command_queue().front().type == CommandType::Repair; });
    const std::string heard = w.log();
    CHECK_FALSE(eng->is_repairing());
    CHECK(occurrences(heard, "eng inherits AdvancedEngineering") == (enhancing ? 1 : 0));
}

TEST_CASE("A guard's help that took over its target's work clears it as it ends, its work begun "
          "or not: its orders cleared, or the enhancement over",
          "[build][assist][enhance]") {
    const bool begun = GENERATE(false, true);
    const bool cleared = GENERATE(false, true);
    CAPTURE(begun, cleared);
    AssistSim w;
    Unit* eng = enhancement_helper(w);
    w.site->set_health(w.site->max_health());
    works_on_enhancement(w, true);
    eng->manipulators().front()->set_enabled(begun);
    eng->push_command(order(CommandType::Guard, *w.site, 1), true);
    w.sim.tick();
    tick_until([&] { w.sim.tick(); }, "the guard hands out its help", 20,
               [&] { return eng->command_queue().front().type == CommandType::Repair; });
    if (begun) {
        tick_until([&] { w.sim.tick(); }, "the repair starts", 20,
                   [&] { return eng->is_repairing(); });
    }
    REQUIRE(eng->is_repairing() == begun);
    w.log();
    const auto helps = [&] {
        const auto& queue = eng->command_queue();
        return std::any_of(queue.begin(), queue.end(),
                           [](const UnitCommand& c) { return c.type == CommandType::Repair; });
    };
    if (cleared) {
        osc::sim::SimContext ctx = w.sim.sim_context();
        eng->clear_commands(ctx);
        CHECK_FALSE(helps());
    } else {
        works_on_enhancement(w, false);
        tick_until([&] { w.sim.tick(); }, "the help ends", 10, [&] { return !helps(); });
    }
    CHECK(occurrences(w.log(), "eng clears") == 1);
}

TEST_CASE("A repair order moved onto another unit goes on as the same task: its work stops with no "
          "ClearWork, the work it took over, its flag and Repairing kept, its work progress back "
          "to 0; Repairing goes as the task ends",
          "[build][assist][enhance]") {
    const bool builds = GENERATE(false, true);
    CAPTURE(builds);
    AssistSim w;
    Unit* eng = enhancement_helper(w);
    if (builds) {
        w.site->set_is_being_built(true);
        w.site->set_fraction_complete(0.1f);
        w.site->set_health(10.0f);
    } else {
        works_on_enhancement(w, true);
    }
    auto o = std::make_unique<Unit>();
    o->set_unit_id("site");
    o->set_army(0);
    o->set_position({10.0f, 0.0f, 20.0f});
    o->set_max_health(100.0f);
    o->set_health(50.0f);
    Unit* other = o.get();
    w.sim.entity_registry().register_entity(std::move(o));
    w.bind(*other, nullptr);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the work starts", 20,
               [&] { return eng->is_repairing() || eng->is_building(); });
    tick_until([&] { w.sim.tick(); }, "the work goes on", 5,
               [&] { return eng->work_progress() > 0.0f; });
    REQUIRE(eng->has_unit_state("Repairing"));
    w.log();
    eng->manipulators().front()->set_enabled(false);
    eng->set_builder_on_target(false);
    osc::sim::SimCallbackEntry cb;
    cb.func_name = osc::sim::kSetCommandTargetCallback;
    cb.args["Command"] = 1.0;
    cb.args["Target"] = static_cast<double>(other->entity_id().key());
    cb.unit_ids = {eng->entity_id()};
    w.sim.submit_callback(cb);
    w.sim.tick();
    REQUIRE(eng->command_queue().front().target_id == other->entity_id());
    CHECK_FALSE(eng->is_repairing());
    CHECK_FALSE(eng->is_building());
    const std::string heard = w.log();
    CHECK(occurrences(heard, "eng stop") == 1);
    CHECK(occurrences(heard, "eng clears") == 0);
    CHECK(eng->has_unit_state("Repairing"));
    CHECK(eng->repair_inherits_work() == !builds);
    CHECK(eng->work_progress() == 0.0f);

    osc::sim::SimContext ctx = w.sim.sim_context();
    eng->clear_commands(ctx);
    CHECK_FALSE(eng->has_unit_state("Repairing"));
    if (!builds) {
        CHECK(occurrences(w.log(), "eng clears") == 1);
    }
}

TEST_CASE("A repair task that took over its target's work, replaced by another repair order before "
          "its work began, clears that work before the next task is made",
          "[build][assist][enhance]") {
    const bool next_enhancing = GENERATE(false, true);
    CAPTURE(next_enhancing);
    AssistSim w;
    Unit* eng = enhancement_helper(w);
    works_on_enhancement(w, true);
    auto o = std::make_unique<Unit>();
    o->set_unit_id("site");
    o->set_army(0);
    o->set_position({10.0f, 0.0f, 20.0f});
    o->set_max_health(100.0f);
    o->set_health(50.0f);
    o->set_enhancing(next_enhancing);
    Unit* other = o.get();
    w.sim.entity_registry().register_entity(std::move(o));
    w.bind(*other, nullptr);
    if (next_enhancing) {
        lua_rawgeti(w.L, LUA_REGISTRYINDEX, other->lua_table_ref());
        lua_pushstring(w.L, "WorkItem");
        lua_pushstring(w.L, "RightPod");
        lua_rawset(w.L, -3);
        lua_pop(w.L, 1);
    }
    eng->manipulators().front()->set_enabled(false);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    w.sim.tick();
    REQUIRE_FALSE(eng->is_repairing());
    REQUIRE(occurrences(w.log(), "eng inherits AdvancedEngineering") == 1);
    eng->push_command(order(CommandType::Repair, *other, 2), true);
    w.sim.tick();
    const std::string heard = w.log();
    CHECK(occurrences(heard, "eng clears") == 1);
    CHECK(occurrences(heard, "eng inherits RightPod") == (next_enhancing ? 1 : 0));
    CHECK(heard.find("eng clears") < heard.find("eng inherits"));
}

TEST_CASE("A repair task ends with its target's enhancement only if the target was enhancing as "
          "the task was made; else it goes on mending it",
          "[build][assist][enhance]") {
    const bool enhancing_when_made = GENERATE(false, true);
    CAPTURE(enhancing_when_made);
    AssistSim w;
    Unit* eng = enhancement_helper(w);
    works_on_enhancement(w, enhancing_when_made);
    auto& arm = *eng->manipulators().front();
    arm.set_enabled(false);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    w.sim.tick();
    works_on_enhancement(w, true);
    arm.set_enabled(true);
    tick_until([&] { w.sim.tick(); }, "the repair starts", 20, [&] { return eng->is_repairing(); });
    w.sim.tick();
    works_on_enhancement(w, false);
    w.sim.tick();
    w.sim.tick();
    REQUIRE(w.site->health() < w.site->max_health());
    CHECK(eng->is_repairing() == !enhancing_when_made);
    CHECK(eng->command_queue().empty() == enhancing_when_made);
}

TEST_CASE("A build bot its builder's script destroys as the build is done ends its help in its own "
          "step that tick",
          "[build][assist][guard]") {
    AssistSim w;
    Unit* eng = w.engineer("eng", 16.0f);
    Unit* bot = w.engineer("bot", 14.0f);
    bot->set_build_rate(0.0f);
    w.destroys_on_stop_build(*eng, *bot);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    bot->push_command(order(CommandType::Guard, *w.site, 2), true);
    tick_until([&] { w.sim.tick(); }, "the bot takes up the build", 40,
               [&] { return bot->is_building(); });
    w.log();
    w.site->set_fraction_complete(0.995f);
    w.site->set_health(99.5f);
    w.sim.tick();
    REQUIRE_FALSE(w.site->is_being_built());
    CHECK(w.log() == "eng stop,eng destroys bot,bot stop");
}

TEST_CASE("A build bot its builder's script destroys as the builder leaves its build still keeps "
          "the build from decaying that tick",
          "[build][assist][guard]") {
    AssistSim w;
    Unit* eng = w.engineer("eng", 16.0f);
    Unit* bot = w.engineer("bot", 14.0f);
    bot->set_build_rate(0.0f);
    w.destroys_on_stop_build(*eng, *bot);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    bot->push_command(order(CommandType::Guard, *w.site, 2), true);
    tick_until([&] { w.sim.tick(); }, "the bot takes up the build", 40,
               [&] { return bot->is_building(); });
    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {40.0f, 0.0f, 20.0f};
    move.command_id = 3;
    eng->push_command(move, true);
    w.sim.tick();
    REQUIRE_FALSE(eng->is_building());
    REQUIRE(w.log().find("eng destroys bot") != std::string::npos);
    CHECK(w.site->creation_tick() == w.sim.tick_count());
}

TEST_CASE("A guard's help with a build that is done ends in that step, though its ward begins "
          "another build at once",
          "[build][assist][guard]") {
    AssistSim w;
    auto next = std::make_unique<Unit>();
    next->set_unit_id("site");
    next->set_position({24.0f, 0.0f, 20.0f});
    next->set_max_health(100.0f);
    next->set_health(10.0f);
    next->set_fraction_complete(0.1f);
    next->set_is_being_built(true);
    Unit* site2 = next.get();
    w.sim.entity_registry().register_entity(std::move(next));
    w.bind(*site2, nullptr);
    Unit* eng = w.engineer("eng", 16.0f, true, false);
    Unit* bot = w.engineer("bot", 14.0f);
    bot->set_build_rate(0.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    eng->push_command(order(CommandType::Repair, *site2, 2), false);
    bot->push_command(order(CommandType::Guard, *eng, 3), true);
    tick_until([&] { w.sim.tick(); }, "the bot takes up the build", 40,
               [&] { return bot->build_target_id() == w.site->entity_id(); });
    w.log();
    w.site->set_fraction_complete(0.995f);
    w.site->set_health(99.5f);
    w.sim.tick();
    REQUIRE_FALSE(w.site->is_being_built());
    REQUIRE(eng->build_target_id() == site2->entity_id());
    CHECK_FALSE(bot->is_building());
    CHECK_FALSE(bot->has_unit_state("Repairing"));
    CHECK(w.log().find("bot stop") != std::string::npos);
}

namespace {

/// An engineer that can walk, 4 off a unit at half its health (or built halfway), at work on it
/// under order 1.
struct Repairing {
    AssistSim w;
    Unit* eng = nullptr;

    explicit Repairing(bool under_construction = false, CommandType type = CommandType::Repair) {
        w.site->set_is_being_built(under_construction);
        w.site->set_fraction_complete(under_construction ? 0.5f : 1.0f);
        w.site->set_health(50.0f);
        eng = w.engineer("eng", 16.0f);
        eng->set_max_speed(2.0f);
        Unit::Drive drive;
        drive.turn_rate = 1.5f;
        drive.turn_degrees = 1.5f * 57.29578f;
        drive.max_accel = 50.0f;
        eng->set_drive(drive);
        eng->push_command(order(type, *w.site, 1), true);
        tick_until([&] { w.sim.tick(); }, "the work starts", 40, [&] { return works(); });
        w.sim.tick();
        w.log();
    }

    bool works() const { return eng->is_repairing() || eng->is_building(); }

    /// `next` takes the place of order 1: the queue replaced, or order 1 taken out ahead of it.
    void replace(const UnitCommand& next, bool removed) {
        if (!removed) {
            eng->push_command(next, true);
            return;
        }
        eng->push_command(next, false);
        osc::sim::SimContext ctx = w.sim.sim_context();
        eng->remove_command(1, ctx);
    }
};

} // namespace

TEST_CASE("A new Repair order of the unit under repair lets the old work go and starts afresh; one "
          "queued after it doesn't",
          "[build][assist][repair][new-order]") {
    const bool under_construction = GENERATE(false, true);
    CAPTURE(under_construction);
    SECTION("replacing it") {
        const bool removed = GENERATE(false, true);
        CAPTURE(removed);
        Repairing r(under_construction);
        r.replace(order(CommandType::Repair, *r.w.site, 2), removed);
        r.w.sim.tick();
        CHECK(r.w.log() == "eng stop,eng arm,eng start Repair");
        CHECK(r.works());
        CHECK(r.eng->has_unit_state("Repairing"));
        r.w.sim.tick();
        CHECK(r.w.log().empty());
    }
    SECTION("replacing a guard's") {
        Repairing r(under_construction, CommandType::Guard);
        r.replace(order(CommandType::Repair, *r.w.site, 2), false);
        r.w.sim.tick();
        CHECK(r.w.log() == "eng stop,eng arm,eng start Repair");
    }
    SECTION("ordered by a player, who can't repeat a unit's only order") {
        const bool only = GENERATE(true, false);
        CAPTURE(only);
        Repairing r(under_construction);
        if (!only) {
            r.eng->push_command(order(CommandType::Repair, *r.w.site, 2), false);
        }
        r.w.sim.schedule_command(0, {r.eng->entity_id()}, order(CommandType::Repair, *r.w.site, 3),
                                 true);
        r.w.sim.tick();
        CHECK(r.w.log() == (only ? "" : "eng stop,eng arm,eng start Repair"));
    }
    SECTION("queued after it") {
        Repairing r(under_construction);
        r.eng->push_command(order(CommandType::Repair, *r.w.site, 2), false);
        r.w.sim.tick();
        CHECK(r.w.log().empty());
        CHECK(r.works());
    }
}

TEST_CASE("A new Repair order checks the reach at the build distance again, where one under way "
          "has twice that",
          "[build][assist][repair][new-order]") {
    const bool under_construction = GENERATE(false, true);
    CAPTURE(under_construction);
    Repairing r(under_construction);
    r.eng->set_position({4.0f, 0.0f, 20.0f});
    r.w.sim.tick();
    REQUIRE(r.works());
    REQUIRE(r.w.log().empty());
    SECTION("a new order of the same unit walks closer first") {
        const bool removed = GENERATE(false, true);
        CAPTURE(removed);
        r.replace(order(CommandType::Repair, *r.w.site, 2), removed);
        r.w.sim.tick();
        CHECK(r.w.log() == "eng stop");
        CHECK_FALSE(r.works());
        CHECK_FALSE(r.eng->has_unit_state("Repairing"));
        tick_until([&] { r.w.sim.tick(); }, "the repair starts again", 100,
                   [&] { return r.works(); });
        CHECK(r.eng->position().x > 5.0f);
        CHECK(r.w.log() == "eng arm,eng start Repair");
    }
    SECTION("a new order of another unit leaves the old work before its walk") {
        auto other = std::make_unique<Unit>();
        other->set_unit_id("site");
        other->set_position({4.0f, 0.0f, 50.0f});
        other->set_max_health(100.0f);
        other->set_health(50.0f);
        const Unit& next = *other;
        r.w.sim.entity_registry().register_entity(std::move(other));
        r.replace(order(CommandType::Repair, next, 2), false);
        r.w.sim.tick();
        CHECK(r.w.log() == "eng stop");
        CHECK_FALSE(r.works());
    }
    SECTION("an order queued after it leaves it at work from there") {
        r.eng->push_command(order(CommandType::Repair, *r.w.site, 2), false);
        r.w.sim.tick();
        CHECK(r.w.log().empty());
        CHECK(r.works());
        CHECK(r.eng->position().x == 4.0f);
    }
}

TEST_CASE("A new Repair order waits for its arm and turns to its target again",
          "[build][assist][repair][new-order]") {
    const bool under_construction = GENERATE(false, true);
    const bool replaced = GENERATE(true, false);
    CAPTURE(under_construction, replaced);
    Repairing r(under_construction);
    const auto order_again = [&] {
        const UnitCommand again = order(CommandType::Repair, *r.w.site, 2);
        if (replaced) {
            r.replace(again, false);
        } else {
            r.eng->push_command(again, false);
        }
        r.w.sim.tick();
        CHECK(r.w.log() == (replaced ? "eng stop,eng arm" : ""));
        CHECK(r.works() == !replaced);
    };
    SECTION("the arm") {
        r.eng->set_builder_on_target(false);
        order_again();
        r.w.sim.tick();
        CHECK(r.w.log() == (replaced ? "eng start Repair" : ""));
    }
    SECTION("the turn") {
        r.eng->set_need_to_face_target_to_build(true);
        r.eng->set_orientation(osc::sim::euler_to_quat(0.0f, 0.0f, 0.0f));
        order_again();
        if (replaced) {
            const int ticks = tick_until([&] { r.w.sim.tick(); }, "it faces the unit and starts",
                                         60, [&] { return r.works(); });
            CHECK(ticks > 5);
            CHECK(osc::sim::quat_yaw(r.eng->orientation()) > 1.2f);
            CHECK(r.w.log() == "eng start Repair");
        }
    }
}

TEST_CASE("A new order to help a silo's missile lets the old help go and starts afresh",
          "[build][assist][repair][new-order]") {
    const bool replaced = GENERATE(true, false);
    CAPTURE(replaced);
    ArmScene s(kArmWorks[2], false);
    tick_until([&] { s.w.sim.tick(); }, "the help starts", 10,
               [&] { return s.eng->has_silo_assist(); });
    s.w.log();
    UnitCommand again = order(CommandType::Repair, *s.w.site, 2);
    again.silo_assist = true;
    s.eng->push_command(again, replaced);
    s.w.sim.tick();
    CHECK(s.w.log() == (replaced ? "eng stop,eng arm,eng start Repair" : ""));
    CHECK(s.eng->has_silo_assist());
}

TEST_CASE("A Repair order taken out of the queue ends its work as it goes, though a Repair is next",
          "[build][assist][repair][new-order]") {
    const bool guard = GENERATE(false, true);
    CAPTURE(guard);
    Repairing r(false, guard ? CommandType::Guard : CommandType::Repair);
    r.eng->push_command(order(CommandType::Repair, *r.w.site, 2), false);
    osc::sim::SimContext ctx = r.w.sim.sim_context();
    SECTION("the order at work") {
        r.eng->remove_command(1, ctx);
        CHECK(r.w.log() == "eng stop");
        CHECK_FALSE(r.works());
        CHECK_FALSE(r.eng->has_unit_state("Repairing"));
        r.w.sim.tick();
        CHECK(r.w.log() == "eng arm,eng start Repair");
    }
    SECTION("the one after it") {
        r.eng->remove_command(2, ctx);
        CHECK(r.w.log().empty());
        CHECK(r.works());
    }
}

TEST_CASE("A help with a silo's missile taken out of the queue ends as it goes, though another is "
          "next",
          "[build][assist][repair][new-order]") {
    ArmScene s(kArmWorks[2], false);
    tick_until([&] { s.w.sim.tick(); }, "the help starts", 10,
               [&] { return s.eng->has_silo_assist(); });
    s.w.log();
    UnitCommand again = order(CommandType::Repair, *s.w.site, 2);
    again.silo_assist = true;
    s.eng->push_command(again, false);
    osc::sim::SimContext ctx = s.w.sim.sim_context();
    s.eng->remove_command(1, ctx);
    CHECK(s.w.log() == "eng stop");
    CHECK_FALSE(s.eng->has_silo_assist());
    CHECK_FALSE(s.eng->has_unit_state("Repairing"));
}

TEST_CASE("A new Repair order whose old work's script destroys the engineer or the target starts "
          "nothing",
          "[build][assist][repair][new-order]") {
    const bool under_construction = GENERATE(false, true);
    const bool engineer_goes = GENERATE(false, true);
    CAPTURE(under_construction, engineer_goes);
    Repairing r(under_construction);
    lua_rawgeti(r.w.L, LUA_REGISTRYINDEX, r.w.site->lua_table_ref());
    lua_pushstring(r.w.L, "name");
    lua_pushstring(r.w.L, "site");
    lua_rawset(r.w.L, -3);
    lua_pop(r.w.L, 1);
    const Unit& goes = engineer_goes ? *r.eng : *r.w.site;
    const osc::sim::EntityId id = goes.entity_id();
    r.w.destroys_on_stop_build(*r.eng, goes);
    r.replace(order(CommandType::Repair, *r.w.site, 2), false);
    r.w.sim.tick();
    CHECK(r.w.log() ==
          (engineer_goes ? "eng stop,eng destroys eng" : "eng stop,eng destroys site"));
    r.w.sim.tick();
    CHECK(r.w.log().empty());
    CHECK_FALSE(r.w.sim.entity_registry().find(id));
}

namespace {

/// The site a finished aircraft on the ground, its tank filled by a hundredth a step (its
/// FuelRechargeRate 10 over its FuelUseTime 100, a tenth of a second at a time).
void land_aircraft(AssistSim& w, osc::f32 health, osc::f32 fuel) {
    w.site->set_is_being_built(false);
    w.site->set_fraction_complete(1.0f);
    w.site->set_health(health);
    w.site->set_motion_type("RULEUMT_Air");
    w.site->set_layer("Land");
    w.site->set_fuel_use_time(100.0f);
    w.site->set_fuel_recharge_rate(10.0f);
    w.site->set_fuel_ratio(fuel);
}

} // namespace

TEST_CASE("A repair fills a landed aircraft's tank, at half the pace with its healing halved while "
          "it is damaged, and ends once both are full",
          "[build][assist][repair][fuel]") {
    // Moho's CBuildTaskHelper::UpdateWorkProgress; the engineer heals 1 a step
    struct Case {
        const char* what;
        osc::f32 health;
        osc::f32 fuel;
    };
    const Case c = GENERATE(Case{"undamaged, half a tank", 100.0f, 0.5f},
                            Case{"damaged, its tank full first", 50.0f, 0.9f},
                            Case{"damaged, whole first", 90.0f, 0.5f},
                            Case{"damaged, a full tank", 50.0f, 1.0f});
    const bool guards = c.health < 100.0f && GENERATE(false, true);
    CAPTURE(c.what, guards);
    AssistSim w;
    land_aircraft(w, c.health, c.fuel);
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(guards ? CommandType::Guard : CommandType::Repair, *w.site, 1), true);
    osc::f32 health = c.health;
    osc::f32 fuel = c.fuel;
    tick_until([&] { w.sim.tick(); }, "the repair starts", 20, [&] { return eng->is_repairing(); });
    for (int step = 1;; ++step) {
        CAPTURE(step);
        const bool damaged = health < 100.0f;
        const bool refuels = fuel < 1.0f;
        if (refuels) {
            fuel = std::min(fuel + 10.0f / 100.0f * 0.1f * (damaged ? 0.5f : 1.0f), 1.0f);
        }
        health = std::min(health + (damaged && refuels ? 0.5f : 1.0f), 100.0f);
        REQUIRE(w.site->fuel_ratio() == fuel);
        REQUIRE(w.site->health() == Catch::Approx(health));
        const bool done = fuel == 1.0f && health == 100.0f;
        REQUIRE(eng->is_repairing() == !done);
        if (done) {
            break;
        }
        REQUIRE(step < 200);
        w.sim.tick();
    }
    CHECK(w.log().find("eng stop") != std::string::npos);
}

TEST_CASE("A repair of an undamaged unit with a full tank, or none, ends at once",
          "[build][assist][repair][fuel]") {
    const bool tank = GENERATE(false, true);
    CAPTURE(tank);
    AssistSim w;
    land_aircraft(w, 100.0f, 1.0f);
    if (!tank) {
        w.site->set_fuel_use_time(0.0f);
        w.site->set_fuel_ratio(-1.0f);
    }
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    w.sim.tick();
    CHECK(eng->command_queue().empty());
    CHECK(w.log().empty());
    CHECK(w.site->fuel_ratio() == (tank ? 1.0f : -1.0f));
}

TEST_CASE("A repair granted nothing, or paused, adds no fuel and goes on",
          "[build][assist][repair][fuel]") {
    const bool paused = GENERATE(false, true);
    CAPTURE(paused);
    AssistSim w;
    w.sim.add_army("ARMY_1", "ARMY_1");
    w.sim.set_victory_condition("sandbox");
    land_aircraft(w, 100.0f, 0.5f);
    w.site->set_army(0);
    Unit* eng = w.engineer("eng", 16.0f);
    eng->set_army(0);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    const auto step = [&](double stored) {
        w.sim.get_army(0)->set_stored_resources(stored, stored);
        w.sim.tick();
    };
    const double store = paused ? 100.0 : 0.0;
    tick_until([&] { step(store); }, "the repair starts", 10, [&] { return eng->is_repairing(); });
    eng->set_paused(paused);
    const osc::f32 before = w.site->fuel_ratio();
    for (int t = 0; t < 5; ++t) {
        step(store);
    }
    CHECK(w.site->fuel_ratio() == before);
    CHECK(eng->is_repairing());
    eng->set_paused(false);
    for (int t = 0; t < 5; ++t) {
        step(100.0);
    }
    CHECK(w.site->fuel_ratio() > before);
}

namespace {

int get_work_progress(lua_State* L) {
    lua_pushstring(L, "_c_object");
    lua_rawget(L, 1);
    const auto* unit =
        static_cast<const Unit*>(static_cast<osc::sim::Entity*>(lua_touserdata(L, -1)));
    lua_pop(L, 1);
    lua_pushnumber(L, unit->work_progress());
    return 1;
}

/// A builder's OnStartBuild and OnStopBuild log its GetWorkProgress.
void logs_work_progress(AssistSim& w) {
    lua_register(w.L, "GetWorkProgress", get_work_progress);
    run(w.L, R"(
        Builder.OnStartBuild = function(self)
            table.insert(log, self.name .. ' start ' .. GetWorkProgress(self))
        end
        Builder.OnStopBuild = function(self)
            table.insert(log, self.name .. ' stop ' .. GetWorkProgress(self))
        end
    )");
}

/// An engineer of build rate 5 and a tank of the original's: 300 health, BuildTime 280.
struct TankRepair {
    AssistSim w;
    Unit* eng = nullptr;

    explicit TankRepair(bool faf_exe = false) {
        w.sim.set_faf_exe(faf_exe);
        w.sim.add_army("ARMY_1", "ARMY_1");
        w.sim.set_victory_condition("sandbox");
        logs_work_progress(w);
        run(w.L, "__blueprints.site.Economy = {BuildTime = 280, BuildCostMass = 52,"
                 " BuildCostEnergy = 260}");
        w.site->set_army(0);
        w.site->set_is_being_built(false);
        w.site->set_fraction_complete(1.0f);
        w.site->set_max_health(300.0f);
        w.site->set_health(60.0f);
        eng = w.engineer("eng", 16.0f);
        eng->set_army(0);
        eng->set_build_rate(5.0f);
        w.sim.get_army(0)->set_extra_storage(1000.0, 1000.0);
    }

    void tick(double stored) {
        w.sim.get_army(0)->set_stored_resources(stored, stored);
        w.sim.tick();
    }

    void start(double stored) {
        eng->push_command(order(CommandType::Repair, *w.site, 1), true);
        tick_until([&] { tick(stored); }, "the repair starts", 10,
                   [&] { return eng->is_repairing(); });
    }
};

} // namespace

TEST_CASE("A repairer's work progress is its target's share of its health from its first step on, "
          "granted or not, and 0 before and after",
          "[build][assist][repair][work-progress]") {
    // Probed of the original: 0.200000 in the tick of OnStartBuild, 0.201786 two ticks on
    TankRepair r;
    r.start(1000.0);
    CHECK(r.w.log() == "eng arm,eng start 0");
    CHECK(r.eng->work_progress() == Catch::Approx(0.2f).margin(1e-6));
    r.tick(1000.0);
    r.tick(1000.0);
    CHECK(r.w.site->health() == Catch::Approx(60.5357f).margin(1e-4));
    CHECK(r.eng->work_progress() == Catch::Approx(0.201786f).margin(1e-6));

    SECTION("a step granted nothing") {
        r.tick(0.0);
        r.tick(0.0);
        r.w.site->set_health(75.0f);
        r.tick(0.0);
        REQUIRE(r.w.site->health() == 75.0f);
        CHECK(r.eng->work_progress() == 0.25f);
    }
    SECTION("done") {
        r.w.site->set_health(299.9f);
        r.tick(1000.0);
        REQUIRE_FALSE(r.eng->is_repairing());
        CHECK(r.eng->work_progress() == 0.0f);
        CHECK(r.w.log() == "eng stop 0");
    }
    SECTION("stopped") {
        r.eng->push_command(order(CommandType::Stop, *r.w.site, 2), true);
        r.tick(1000.0);
        REQUIRE_FALSE(r.eng->is_repairing());
        CHECK(r.eng->work_progress() == 0.0f);
        CHECK(r.w.log() == "eng stop 0");
    }
}

TEST_CASE("A paused repairer keeps its work progress; on FAF's executable it reads its target's "
          "fraction complete",
          "[build][assist][repair][work-progress][pause]") {
    const bool faf = GENERATE(false, true);
    CAPTURE(faf);
    TankRepair r(faf);
    r.start(1000.0);
    REQUIRE(r.eng->work_progress() == Catch::Approx(0.2f).margin(1e-6));
    r.eng->set_paused(true);
    r.w.site->set_health(150.0f);
    r.tick(1000.0);
    CHECK(r.eng->work_progress() == Catch::Approx(faf ? 1.0f : 0.2f).margin(1e-6));
    r.eng->set_paused(false);
    r.tick(1000.0);
    CHECK(r.eng->work_progress() == Catch::Approx(0.5f).margin(0.002));
}

TEST_CASE("An engineer that raises a whole shield generator's bubble reads a work progress of 1",
          "[build][assist][repair][work-progress]") {
    AssistSim w;
    run(w.L, "__blueprints.site.Defense = {Shield = {RegenAssistMult = 60}}");
    w.site->set_is_being_built(false);
    w.site->set_fraction_complete(1.0f);
    w.site->set_health(100.0f);
    w.site->add_category("SHIELD");
    lua_rawgeti(w.L, LUA_REGISTRYINDEX, w.site->lua_table_ref());
    lua_setglobal(w.L, "generator");
    run(w.L, "generator.ShieldIsOn = function() return true end");
    auto owned = std::make_unique<osc::sim::Shield>();
    osc::sim::Shield* bubble = owned.get();
    bubble->set_max_health(9000.0f);
    bubble->set_health(0.0f);
    w.sim.entity_registry().register_entity(std::move(owned));
    w.bind(*bubble, nullptr);
    lua_rawgeti(w.L, LUA_REGISTRYINDEX, bubble->lua_table_ref());
    lua_setglobal(w.L, "bubble");
    run(w.L, "bubble.RegenRate = 120");
    w.site->set_focus_entity_id(bubble->entity_id());
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the repair starts", 10, [&] { return eng->is_repairing(); });
    CHECK(eng->work_progress() == 1.0f);
    w.sim.tick();
    CHECK(bubble->health() > 0.0f);
    CHECK(eng->work_progress() == 1.0f);
    bubble->set_health(9000.0f);
    w.sim.tick();
    REQUIRE_FALSE(eng->is_repairing());
    CHECK(eng->work_progress() == 0.0f);
}

TEST_CASE("A helper's OnStartBuild on a unit under construction reads the work progress it had, "
          "the build's fraction from its first step on",
          "[build][assist][work-progress]") {
    const bool guards = GENERATE(false, true);
    CAPTURE(guards);
    AssistSim w;
    logs_work_progress(w);
    w.site->set_fraction_complete(0.25f);
    w.site->set_health(25.0f);
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(guards ? CommandType::Guard : CommandType::Repair, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the help starts", 20, [&] { return eng->is_building(); });
    CHECK(w.log() == "eng arm,eng start 0");
    CHECK(eng->work_progress() == w.site->fraction_complete());
    CHECK(eng->work_progress() > 0.25f);
}

TEST_CASE("A repair that goes on with a built unit's damage reads its health's share at once",
          "[build][assist][repair][work-progress]") {
    AssistSim w;
    w.site->set_fraction_complete(0.995f);
    w.site->set_health(50.0f);
    Unit* eng = w.engineer("eng", 16.0f);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the site is built", 10,
               [&] { return !w.site->is_being_built(); });
    REQUIRE(eng->is_repairing());
    CHECK(eng->work_progress() == Catch::Approx(0.51f));
    CHECK(eng->work_progress() == w.site->health() / 100.0f);
}

TEST_CASE("A repairer without an arm hears OnPrepareArmToBuild once an order, however long it "
          "waits to start",
          "[build][assist][repair][prepare-arm]") {
    const ArmWork work = GENERATE(kArmWorks[0], kArmWorks[1], kArmWorks[2]);
    const bool arm = GENERATE(false, true);
    CAPTURE(work.name, arm);
    ArmScene s(work, false);
    Unit* eng = arm ? s.eng : s.w.engineer("bare", 24.0f, true, false);
    if (!arm) {
        eng->set_army(0);
        UnitCommand cmd = order(CommandType::Repair, *s.w.site, 5);
        cmd.silo_assist = work.silo_assist;
        eng->push_command(cmd, true);
        s.eng->clear_commands();
    }
    eng->set_paused(true);
    for (int t = 0; t < 25; ++t) {
        s.w.sim.tick();
    }
    const std::string name = arm ? "eng" : "bare";
    CHECK(s.w.log() == name + " arm");
    eng->set_paused(false);
    tick_until([&] { s.w.sim.tick(); }, "the work starts", 15,
               [&] { return eng->has_unit_state("Repairing"); });
    CHECK(s.w.log() == name + " start Repair");

    UnitCommand again = order(CommandType::Repair, *s.w.site, 6);
    again.silo_assist = work.silo_assist;
    eng->push_command(again, true);
    s.w.sim.tick();
    CHECK(s.w.log() == name + " stop," + name + " arm," + name + " start Repair");
}

TEST_CASE("A repairer that must face a unit under construction looks first at the factory building "
          "it, then at the unit",
          "[build][assist][repair][face]") {
    const bool factory = GENERATE(true, false);
    CAPTURE(factory);
    Repairing r(true);
    r.eng->push_command(order(CommandType::Stop, *r.w.site, 2), true);
    r.w.sim.tick();
    r.w.log();
    auto owned = std::make_unique<Unit>();
    Unit* creator = owned.get();
    if (factory) {
        creator->add_category("FACTORY");
    }
    r.eng->set_need_to_face_target_to_build(true);
    r.eng->set_orientation(osc::sim::euler_to_quat(0.0f, 0.0f, 0.0f));
    SECTION("the factory the other way") {
        creator->set_position({12.0f, 0.0f, 20.0f});
        r.w.sim.entity_registry().register_entity(std::move(owned));
        r.w.site->set_creator_id(creator->entity_id());
        r.eng->push_command(order(CommandType::Repair, *r.w.site, 3), true);
        r.w.sim.tick();
        CHECK(r.eng->attack_facing().x == (factory ? -1.0f : 1.0f));
        r.w.sim.tick();
        CHECK(r.eng->attack_facing().x == 1.0f);
        tick_until([&] { r.w.sim.tick(); }, "it faces the unit and starts", 60,
                   [&] { return r.works(); });
        CHECK(osc::sim::quat_yaw(r.eng->orientation()) > 1.2f);
    }
    SECTION("the factory ahead of it: it need not turn to the unit") {
        creator->set_position({16.0f, 0.0f, 24.0f});
        r.w.sim.entity_registry().register_entity(std::move(owned));
        r.w.site->set_creator_id(creator->entity_id());
        r.eng->set_builder_on_target(false);
        r.eng->push_command(order(CommandType::Repair, *r.w.site, 3), true);
        r.w.sim.tick();
        REQUIRE_FALSE(r.works());
        CHECK(r.eng->attack_facing().x == (factory ? 0.0f : 1.0f));
        r.w.sim.tick();
        CHECK(r.works() == factory);
    }
}

TEST_CASE("A repair heals by the build step of its target's maximum health, in the original's "
          "order of operations",
          "[build][assist][repair][heal]") {
    struct Case {
        osc::f32 max_health;
        osc::f32 build_time;
        osc::f32 rate;
        osc::f32 after;
    };
    const Case c =
        GENERATE(Case{1100.0f, 350.0f, 5.0f, 2.57142854f}, Case{100.0f, 100.0f, 20.0f, 3.00000024f},
                 Case{100.0f, 100.0f, 0.0f, 1.0f});
    CAPTURE(c.max_health);
    AssistSim w;
    run(w.L, "__blueprints.site.Economy.BuildTime = " + std::to_string(c.build_time));
    w.site->set_is_being_built(false);
    w.site->set_fraction_complete(1.0f);
    w.site->set_max_health(c.max_health);
    w.site->set_health(1.0f);
    Unit* eng = w.engineer("eng", 16.0f);
    eng->set_build_rate(c.rate);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the repair starts", 10, [&] { return eng->is_repairing(); });
    CHECK(w.site->health() == c.after);
    CHECK(w.site->fraction_complete() == 1.0f);
}

TEST_CASE("A paused builder, or a paused helper of a silo, keeps its work progress; on FAF's "
          "executable it reads its target's fraction complete",
          "[build][assist][work-progress][pause]") {
    const bool faf = GENERATE(false, true);
    CAPTURE(faf);
    SECTION("a build") {
        AssistSim w;
        w.sim.set_faf_exe(faf);
        Unit* eng = w.engineer("eng", 16.0f, true, false);
        eng->push_command(order(CommandType::Repair, *w.site, 1), true);
        tick_until([&] { w.sim.tick(); }, "the build starts", 10,
                   [&] { return eng->is_building(); });
        w.sim.tick();
        const osc::f32 before = eng->work_progress();
        REQUIRE(before == w.site->fraction_complete());
        eng->set_paused(true);
        w.site->set_fraction_complete(0.6f);
        w.sim.tick();
        CHECK(eng->work_progress() == (faf ? 0.6f : before));
    }
    SECTION("the help with a silo's missile") {
        ArmScene s(kArmWorks[2], faf);
        tick_until([&] { s.w.sim.tick(); }, "the help starts", 10,
                   [&] { return s.eng->has_silo_assist(); });
        s.w.sim.tick();
        const osc::f32 before = s.eng->work_progress();
        REQUIRE(before > 0.0f);
        REQUIRE(before < 1.0f);
        s.eng->set_paused(true);
        s.w.sim.tick();
        CHECK(s.eng->work_progress() == (faf ? 1.0f : before));
    }
}

TEST_CASE(
    "A build steps by Moho's arithmetic: one over the time it takes, times the grant, times a "
    "tenth",
    "[build][assist]") {
    struct Row {
        int build_time;
        osc::f32 build_rate;
        osc::f32 grant;
        osc::u32 step;
        int ticks;
    };
    const auto row =
        GENERATE(Row{100, 13.0f, 1.0f, 0x3C54FDF5u, 70}, Row{130, 30.0f, 1.0f, 0x3CBD0BD0u, 40},
                 Row{130, 60.0f, 0.5f, 0x3CBD0BD0u, 40}, Row{170, 50.0f, 0.6f, 0x3C909090u, 52});
    CAPTURE(row.build_time, row.build_rate, row.grant);
    AssistSim w;
    run(w.L, "__blueprints.site.Economy.BuildTime = " + std::to_string(row.build_time));
    Unit* eng = w.engineer("eng", 16.0f);
    eng->set_build_rate(row.build_rate);
    eng->push_command(order(CommandType::Repair, *w.site, 1), true);
    tick_until([&] { w.sim.tick(); }, "the build starts", 10, [&] { return eng->is_building(); });

    const auto step = [&] {
        return eng->progress_build(SimState::SECONDS_PER_TICK, w.sim.entity_registry(), w.L,
                                   nullptr, row.grant);
    };
    w.site->set_fraction_complete(0.0f);
    w.site->set_health(0.0f);
    REQUIRE(step());
    CHECK(std::bit_cast<osc::u32>(w.site->fraction_complete()) == row.step);
    CHECK(w.site->health() == 100.0f * std::bit_cast<osc::f32>(row.step));

    w.site->set_fraction_complete(0.1f);
    w.site->set_health(10.0f);
    int ticks = 1;
    while (step() && ticks < 1000) {
        ++ticks;
    }
    CHECK(ticks == row.ticks);
    CHECK_FALSE(w.site->is_being_built());
}
