#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/footprint.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/manipulator.hpp"
#include "sim/prop.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "support/target_bones.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using osc::sim::CommandType;
using osc::sim::EntityId;
using osc::sim::Prop;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::test::tick_until;

namespace {

struct ReclaimSim {
    osc::lua::LuaState lua;
    lua_State* L = lua.raw();
    SimState sim{L, nullptr};
    Unit* target = nullptr;
    Prop* wreck = nullptr;

    ReclaimSim() {
        osc::lua::register_moho_bindings(lua, sim);
        lua_settop(L, 0);
        const char* code = R"(
            log = {}
            -- ueb1101, the T1 power generator
            __blueprints = {pgen = {Economy = {BuildTime = 125, BuildCostMass = 75,
                                               BuildCostEnergy = 750}},
                            builder = {Economy = {BuildableCategory = {'ENGINEER'}}},
                            station = {Economy = {BuildRate = 45}}}
            Reclaimer = {
                GetReclaimCosts = function(self, target)
                    if target == wreck then return 1, 0, 30 end
                    -- retail's Unit.GetReclaimCosts for a T1 engineer (build
                    -- rate 5): max(750, 75) / 5 / 10 seconds, all the costs
                    if target.frame then return 15, 750, 75 end
                    return 0.5, 100, 50
                end,
            }
            Reclaimer.__index = Reclaimer
            Target = {
                OnReclaimed = function(self, by)
                    table.insert(log, 'reclaimed')
                end,
                CreateWreckageProp = function(self, overkill)
                    table.insert(log, 'wreck ' .. tostring(overkill))
                    return wreck
                end,
            }
            Target.__index = Target
            Frame = {
                frame = true,
                OnReclaimed = function(self, by)
                    table.insert(log, 'frame reclaimed')
                end,
                OnDecayed = function(self)
                    table.insert(log, 'frame decayed')
                end,
            }
            Frame.__index = Frame
        )";
        REQUIRE(luaL_loadbuffer(L, code, std::string(code).size(), "stub") == 0);
        REQUIRE(lua_pcall(L, 0, 0, 0) == 0);

        auto t = std::make_unique<Unit>();
        t->set_position({10.0f, 0.0f, 12.0f});
        t->set_max_health(100.0f);
        t->set_health(100.0f);
        t->add_category("RECLAIMABLE");
        target = t.get();
        sim.entity_registry().register_entity(std::move(t));
        bind(*target, "Target", nullptr);

        auto w = std::make_unique<Prop>();
        w->set_position({10.0f, 0.0f, 12.0f});
        w->reclaim_mass_max = 30.0f;
        w->reclaimable_category = true;
        wreck = w.get();
        sim.entity_registry().register_entity(std::move(w));
        bind(*wreck, nullptr, "wreck");
    }
    ReclaimSim(const ReclaimSim&) = delete;
    ReclaimSim& operator=(const ReclaimSim&) = delete;

    void bind(osc::sim::Entity& e, const char* cls, const char* global) {
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, &e);
        lua_rawset(L, -3);
        if (cls) {
            lua_getglobal(L, cls);
            lua_setmetatable(L, -2);
        }
        if (global) {
            lua_pushvalue(L, -1);
            lua_setglobal(L, global);
        }
        e.set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    }

    Unit* engineer(osc::f32 x) {
        auto u = std::make_unique<Unit>();
        u->set_position({x, 0.0f, 10.0f});
        u->set_blueprint_id("builder");
        u->set_build_rate(10.0f);
        u->set_max_build_distance(10.0f);
        u->add_category("RECLAIM");
        Unit* raw = u.get();
        sim.entity_registry().register_entity(std::move(u));
        bind(*raw, "Reclaimer", nullptr);
        return raw;
    }

    /// A T1 power generator under construction (ueb1101: 600 health), built
    /// to `fraction` with `health` left. Without its blueprint it never decays.
    Unit* frame(osc::f32 fraction, osc::f32 health, bool decays = true) {
        auto u = std::make_unique<Unit>();
        u->set_position({12.0f, 0.0f, 12.0f});
        if (decays) {
            u->set_unit_id("pgen");
        }
        u->set_max_health(600.0f);
        u->set_health(health);
        u->set_fraction_complete(fraction);
        u->set_is_being_built(true);
        u->set_creation_tick(sim.tick_count());
        u->add_category("RECLAIMABLE");
        Unit* raw = u.get();
        sim.entity_registry().register_entity(std::move(u));
        bind(*raw, "Frame", nullptr);
        return raw;
    }

    std::string log() {
        const std::string code = "return table.concat(log, ',')";
        REQUIRE(luaL_loadbuffer(L, code.c_str(), code.size(), "l") == 0);
        REQUIRE(lua_pcall(L, 0, 1, 0) == 0);
        std::string v = lua_tostring(L, -1);
        lua_pop(L, 1);
        return v;
    }

    std::string heard() {
        const std::string take = "local s = table.concat(log, ',') log = {} return s";
        REQUIRE(luaL_loadbuffer(L, take.c_str(), take.size(), "take") == 0);
        REQUIRE(lua_pcall(L, 0, 1, 0) == 0);
        std::string s = lua_tostring(L, -1);
        lua_pop(L, 1);
        return s;
    }

    void run(const std::string& code) {
        REQUIRE(luaL_loadbuffer(L, code.c_str(), code.size(), "test") == 0);
        REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
    }

    bool in_state(const Unit& u, const char* state) {
        lua_getglobal(L, "moho");
        lua_pushstring(L, "unit_methods");
        lua_gettable(L, -2);
        lua_pushstring(L, "IsUnitState");
        lua_gettable(L, -2);
        lua_rawgeti(L, LUA_REGISTRYINDEX, u.lua_table_ref());
        lua_pushstring(L, state);
        REQUIRE(lua_pcall(L, 2, 1, 0) == 0);
        const bool in = lua_toboolean(L, -1) != 0;
        lua_pop(L, 3);
        return in;
    }

    /// FAF's OnStartReclaim makes what it reclaims its focus; retail's sets none.
    void focuses_as_faf() {
        run("function Reclaimer:OnStartReclaim(target)"
            " moho.unit_methods.SetFocusEntity(self, target) end");
    }

    /// What u:GetFocusUnit() gives, or null for nil.
    const osc::sim::Entity* focus_unit(const Unit& u) {
        const int top = lua_gettop(L);
        lua_getglobal(L, "moho");
        lua_pushstring(L, "unit_methods");
        lua_gettable(L, -2);
        lua_pushstring(L, "GetFocusUnit");
        lua_gettable(L, -2);
        lua_rawgeti(L, LUA_REGISTRYINDEX, u.lua_table_ref());
        REQUIRE(lua_pcall(L, 1, 1, 0) == 0);
        const osc::sim::Entity* focus = nullptr;
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "_c_object");
            lua_rawget(L, -2);
            focus = static_cast<const osc::sim::Entity*>(lua_touserdata(L, -1));
        }
        lua_settop(L, top);
        return focus;
    }

    /// A player's drag of order `id` onto `target`.
    void move_order(const Unit& u, osc::u32 id, const osc::sim::Entity& target) {
        osc::sim::SimCallbackEntry moved;
        moved.func_name = osc::sim::kSetCommandTargetCallback;
        moved.args["Command"] = static_cast<double>(id);
        moved.args["Target"] = static_cast<double>(target.entity_id().key());
        moved.unit_ids = {u.entity_id()};
        sim.run_sim_callback(moved);
    }
};

UnitCommand order(CommandType type, EntityId target_id) {
    UnitCommand c;
    c.type = type;
    c.target_id = target_id;
    return c;
}

} // namespace

TEST_CASE("A reclaimed unit wears down for nothing, then its wreck is reclaimed", "[reclaim]") {
    ReclaimSim w;
    Unit* eng = w.engineer(10.0f);
    const EntityId target_id = w.target->entity_id();
    eng->push_command(order(CommandType::Reclaim, target_id), true);
    for (const osc::f32 health : {80.0f, 60.0f, 40.0f, 20.0f}) {
        w.sim.tick();
        CHECK(w.target->health() == health);
        CHECK(w.target->fraction_complete() == 1.0f);
        CHECK(eng->economy().reclaim_mass == 0.0f);
        CHECK(w.log().empty());
    }
    w.sim.tick();
    CHECK(w.log() == "reclaimed,wreck 0");
    CHECK(w.sim.entity_registry().find(target_id) == nullptr);
    CHECK(eng->reclaim_target_id() == w.wreck->entity_id());
    REQUIRE_FALSE(eng->command_queue().empty());
    CHECK(eng->command_queue().front().target_id == w.wreck->entity_id());
    CHECK(eng->economy().reclaim_mass == 0.0f);
    w.sim.tick();
    CHECK(eng->economy().reclaim_mass == 3.0f);
    CHECK(w.wreck->fraction_complete() == 1.0f);
}

TEST_CASE("A guard helps wear a reclaimed unit down and leaves the finish to the reclaimer",
          "[reclaim][guard]") {
    const bool rebuilder = GENERATE(false, true);
    CAPTURE(rebuilder);
    ReclaimSim w;
    Unit* eng = w.engineer(10.0f);
    Unit* helper = w.engineer(12.0f);
    eng->add_category("ENGINEER");
    eng->set_motion_type("RULEUMT_Land");
    helper->add_category("ENGINEER");
    if (rebuilder) {
        helper->add_category("REBUILDER");
    }
    const EntityId target_id = w.target->entity_id();
    eng->push_command(order(CommandType::Reclaim, target_id), true);
    helper->push_command(order(CommandType::Guard, eng->entity_id()), true);
    const int ticks = tick_until(
        [&] {
            w.sim.tick();
            if (w.log().empty()) {
                CHECK(w.target->fraction_complete() == 1.0f);
            }
        },
        "the target is reclaimed", 10, [&] { return !w.log().empty(); });
    CHECK(ticks < 5);
    CHECK(w.log() == "reclaimed,wreck 0");
    CHECK(eng->reclaim_target_id() == w.wreck->entity_id());
}

TEST_CASE("A guard picks a target point on the unit its ward reclaims as it takes up the work, "
          "none on a prop",
          "[reclaim][guard][targetpoints]") {
    const std::string work = GENERATE("unit", "unit without target bones", "prop");
    CAPTURE(work);
    const osc::sim::BoneData bones = osc::test::two_target_bones();
    ReclaimSim w;
    w.run("function Reclaimer:GetReclaimCosts(target) return 10, 100, 50 end");
    if (work == "prop") {
        w.focuses_as_faf();
    }
    w.sim.random().set_mt19937(true);
    w.sim.random().seed(1);
    if (work == "unit") {
        w.target->set_bone_data(&bones);
    }
    Unit* eng = w.engineer(10.0f);
    Unit* helper = w.engineer(12.0f);
    eng->add_category("ENGINEER");
    helper->add_category("ENGINEER");
    const EntityId target_id = work == "prop" ? w.wreck->entity_id() : w.target->entity_id();
    eng->push_command(order(CommandType::Reclaim, target_id), true);
    helper->push_command(order(CommandType::Guard, eng->entity_id()), true);
    tick_until([&] { w.sim.tick(); }, "the guard takes up the work", 10,
               [&] { return helper->reclaim_target_id() == target_id; });
    const osc::u64 picks = work == "unit" ? 1 : 0;
    CHECK(w.sim.random().words_drawn() == picks);
    for (int t = 0; t < 5; ++t) {
        w.sim.tick();
    }
    CHECK(w.sim.random().words_drawn() == picks);
}

TEST_CASE("A prop's reclaim takes it down from the second tick after it starts", "[reclaim]") {
    ReclaimSim w;
    Unit* eng = w.engineer(10.0f);
    eng->push_command(order(CommandType::Reclaim, w.wreck->entity_id()), true);
    w.sim.tick();
    CHECK(eng->reclaim_target_id() == w.wreck->entity_id());
    CHECK(w.wreck->fraction_complete() == 1.0f);
    CHECK(eng->economy().reclaim_mass == 0.0f);
    w.sim.tick();
    CHECK(w.wreck->fraction_complete() == 1.0f);
    CHECK(eng->economy().reclaim_mass == 3.0f);
    w.sim.tick();
    CHECK(w.wreck->fraction_complete() < 1.0f);
}

TEST_CASE("A prop's reclaimer is Reclaiming from its arm's first tick on target, and stops the "
          "tick after the prop goes",
          "[reclaim]") {
    ReclaimSim w;
    w.run(R"(
        function Reclaimer:GetReclaimCosts(target) return 0.8, 0, 8 end
        function Reclaimer:OnStartReclaim(target)
            table.insert(log, 'start ' .. tostring(target ~= nil))
        end
        function Reclaimer:OnStopReclaim(target)
            table.insert(log, 'stop ' .. tostring(target ~= nil))
        end
    )");
    w.sim.add_army("ARMY_1", "ARMY_1");
    Unit* eng = w.engineer(10.0f);
    eng->set_army(0);
    const EntityId prop_id = w.wreck->entity_id();
    eng->push_command(order(CommandType::Reclaim, prop_id), true);
    struct Tick {
        bool reclaiming;
        osc::f32 work;
        double banked;
        const char* heard;
    };
    std::vector<Tick> ticks = {{false, 0.0f, 0.0, "start true"}, {true, 0.0f, 0.0, ""}};
    for (int i = 1; i <= 8; ++i) {
        ticks.push_back({true, 0.125f * static_cast<osc::f32>(i), 10.0, ""});
    }
    ticks.push_back({false, 0.0f, 0.0, "stop false"});
    for (size_t t = 0; t < ticks.size(); ++t) {
        CAPTURE(t + 1);
        w.sim.tick();
        CHECK(w.in_state(*eng, "Reclaiming") == ticks[t].reclaiming);
        CHECK(eng->work_progress() == ticks[t].work);
        CHECK(eng->economy().reclaimed_mass == ticks[t].banked);
        CHECK(w.heard() == ticks[t].heard);
        CHECK((w.sim.entity_registry().find(prop_id) == nullptr) == (t + 1 >= 10));
        CHECK(eng->command_queue().empty() == (t + 1 == ticks.size()));
    }
}

TEST_CASE("A prop's reclaim banks the share it takes each tick, at least a tick's worth, of no "
          "more than its health",
          "[reclaim]") {
    struct Row {
        const char* name;
        const char* costs;
        osc::f32 health;
        std::vector<double> banked;
    };
    const std::vector<Row> rows = {
        {"under a tick", "0.075, 7.5, 0", 50.0f, {75.0}},
        {"two and a half ticks", "0.25, 10, 0", 50.0f, {40.0, 40.0, 20.0}},
        {"at 98% health", "0.1, 10, 0", 49.0f, {98.0}},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.name) {
            ReclaimSim w;
            w.run(std::string("function Reclaimer:GetReclaimCosts(target) return ") + row.costs +
                  " end");
            w.sim.add_army("ARMY_1", "ARMY_1");
            w.wreck->set_max_health(50.0f);
            w.wreck->set_health(row.health);
            Unit* eng = w.engineer(10.0f);
            eng->set_army(0);
            eng->push_command(order(CommandType::Reclaim, w.wreck->entity_id()), true);
            std::vector<double> banked;
            for (int t = 0; t < 8; ++t) {
                w.sim.tick();
                if (eng->economy().reclaimed_energy != 0.0) {
                    banked.push_back(eng->economy().reclaimed_energy);
                }
            }
            REQUIRE(banked.size() == row.banked.size());
            for (size_t i = 0; i < banked.size(); ++i) {
                CHECK(banked[i] == Catch::Approx(row.banked[i]));
            }
        }
    }
}

namespace {

int reclaim_steps(ReclaimSim& w) {
    const EntityId prop_id = w.wreck->entity_id();
    int steps = 0;
    osc::f32 was = w.wreck->fraction_complete();
    const auto left = [&] {
        const osc::sim::Entity* prop = w.sim.entity_registry().find(prop_id);
        return prop && !prop->destroyed() ? prop->fraction_complete() : 0.0f;
    };
    tick_until(
        [&] {
            w.sim.tick();
            if (left() != was) {
                ++steps;
                was = left();
            }
        },
        "the prop is reclaimed", 100, [&] { return left() <= 0.0f; });
    return steps;
}

} // namespace

TEST_CASE("A prop's reclaim steps it by a tick's share of the reclaim time, and the army's "
          "totals add each step's share of its costs in floats",
          "[reclaim][economy]") {
    struct Row {
        const char* costs;
        int steps;
        osc::f32 energy;
        osc::f32 mass;
    };
    const std::vector<Row> rows = {
        {"1, 0, 30", 10, 0.0f, 30.0f},
        {"1.1, 0, 11", 11, 0.0f, 11.0f},
        {"3.1, 31, 0", 32, 31.0f, 0.0f},
        {"0.7, 7, 0", 8, 6.99999952f, 0.0f},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.costs) {
            ReclaimSim w;
            w.run(std::string("function Reclaimer:GetReclaimCosts(target) return ") + row.costs +
                  " end");
            w.sim.add_army("ARMY_1", "ARMY_1");
            Unit* eng = w.engineer(10.0f);
            eng->set_army(0);
            eng->push_command(order(CommandType::Reclaim, w.wreck->entity_id()), true);
            CHECK(reclaim_steps(w) == row.steps);
            const osc::sim::EconomyState& totals = w.sim.get_army(0)->economy();
            CHECK(totals.energy.reclaimed == row.energy);
            CHECK(totals.mass.reclaimed == row.mass);
        }
    }
}

TEST_CASE("A reclaim steps at the rate of the costs it takes in as it begins to reclaim",
          "[reclaim][economy]") {
    ReclaimSim w;
    w.run(R"(
        seconds = 1
        function Reclaimer:GetReclaimCosts(target) return seconds, 0, 10 end
    )");
    w.sim.add_army("ARMY_1", "ARMY_1");
    Unit* eng = w.engineer(10.0f);
    eng->set_army(0);
    eng->push_command(order(CommandType::Reclaim, w.wreck->entity_id()), true);
    w.sim.tick();
    REQUIRE(eng->reclaim_target_id() == w.wreck->entity_id());
    REQUIRE(w.wreck->fraction_complete() == 1.0f);
    w.run("seconds = 2");
    CHECK(reclaim_steps(w) == 20);
    CHECK(w.sim.get_army(0)->economy().mass.reclaimed == Catch::Approx(10.0));
}

TEST_CASE("A reclaimer wears a unit down by the reclaim time its script gives that tick",
          "[reclaim]") {
    ReclaimSim w;
    w.run(R"(
        seconds = 1
        function Reclaimer:GetReclaimCosts(target) return seconds, 100, 50 end
    )");
    Unit* eng = w.engineer(10.0f);
    eng->push_command(order(CommandType::Reclaim, w.target->entity_id()), true);
    w.sim.tick();
    REQUIRE(w.target->health() == 90.0f);
    w.run("seconds = 2");
    w.sim.tick();
    CHECK(w.target->health() == 85.0f);
}

TEST_CASE("A reclaim ends and takes in nothing when its script's costs fail or a prop's are "
          "negative",
          "[reclaim][economy]") {
    struct Row {
        const char* answer;
        bool unit;
        const char* heard;
    };
    const std::vector<Row> rows = {
        {"return 1, -1, 10", false, "wreck reclaimed"},
        {"return 1, 10, -1", false, "wreck reclaimed"},
        {"return 1, 0", false, "wreck reclaimed"},
        {"error('no costs')", false, "wreck reclaimed"},
        {"return 1", true, ""},
        {"error('no costs')", true, ""},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.answer << (row.unit ? " of a unit" : " of a prop")) {
            ReclaimSim w;
            w.run(std::string("function Reclaimer:GetReclaimCosts(target) ") + row.answer +
                  " end function wreck.OnReclaimed(self, by)"
                  " table.insert(log, 'wreck reclaimed') end");
            w.sim.add_army("ARMY_1", "ARMY_1");
            Unit* eng = w.engineer(10.0f);
            eng->set_army(0);
            const EntityId id = row.unit ? w.target->entity_id() : w.wreck->entity_id();
            eng->push_command(order(CommandType::Reclaim, id), true);
            for (int i = 0; i < 5; ++i) {
                w.sim.tick();
            }
            CHECK(eng->command_queue().empty());
            CHECK_FALSE(eng->is_reclaiming());
            CHECK(w.log() == row.heard);
            const osc::sim::Entity* target = w.sim.entity_registry().find(id);
            REQUIRE(target);
            CHECK_FALSE(target->destroyed());
            CHECK(target->fraction_complete() == 1.0f);
            if (row.unit) {
                CHECK(target->health() == 100.0f);
            }
            CHECK(w.sim.get_army(0)->economy().mass.reclaimed == 0.0f);
            CHECK(w.sim.get_army(0)->economy().energy.reclaimed == 0.0f);
        }
    }
}

TEST_CASE("A guard helps reclaim a prop only where a script makes the prop its ward's focus",
          "[reclaim][guard][focus]") {
    const bool faf = GENERATE(false, true);
    CAPTURE(faf);
    ReclaimSim w;
    if (faf) {
        w.focuses_as_faf();
    }
    w.sim.add_army("ARMY_1", "ARMY_1");
    Unit* eng = w.engineer(10.0f);
    Unit* helper = w.engineer(12.0f);
    for (Unit* u : {eng, helper}) {
        u->add_category("ENGINEER");
        u->set_army(0);
    }
    eng->push_command(order(CommandType::Reclaim, w.wreck->entity_id()), true);
    helper->push_command(order(CommandType::Guard, eng->entity_id()), true);
    const int steps = reclaim_steps(w);
    if (faf) {
        CHECK(steps < 10);
    } else {
        CHECK(steps == 10);
    }
    CHECK(w.sim.get_army(0)->economy().mass.reclaimed == Catch::Approx(30.0));
}

TEST_CASE("A guard helps with its ward's reclaim only if it has a builder: it may build, or it "
          "rebuilds",
          "[reclaim][guard]") {
    const std::string helper_kind = GENERATE("builds", "rebuilds", "neither");
    CAPTURE(helper_kind);
    ReclaimSim w;
    w.run("function Reclaimer:GetReclaimCosts(target) return 1, 100, 50 end");
    Unit* eng = w.engineer(10.0f);
    Unit* helper = w.engineer(12.0f);
    eng->add_category("ENGINEER");
    eng->set_motion_type("RULEUMT_Land");
    helper->add_category("ENGINEER");
    if (helper_kind != "builds") {
        helper->set_blueprint_id("station");
    }
    if (helper_kind == "rebuilds") {
        helper->add_category("REBUILDER");
    }
    const EntityId target_id = w.target->entity_id();
    eng->push_command(order(CommandType::Reclaim, target_id), true);
    helper->push_command(order(CommandType::Guard, eng->entity_id()), true);
    bool helped = false;
    for (int t = 0; t < 6; ++t) {
        w.sim.tick();
        helped = helped || helper->reclaim_target_id() == target_id;
    }
    CHECK(helped == (helper_kind != "neither"));
}

TEST_CASE("A guard helps reclaim a unit, then its wreck, with no focus set by a script",
          "[reclaim][guard][focus]") {
    ReclaimSim w;
    Unit* eng = w.engineer(10.0f);
    Unit* helper = w.engineer(12.0f);
    eng->add_category("ENGINEER");
    helper->add_category("ENGINEER");
    eng->push_command(order(CommandType::Reclaim, w.target->entity_id()), true);
    helper->push_command(order(CommandType::Guard, eng->entity_id()), true);
    const EntityId target_id = w.target->entity_id();
    const EntityId wreck_id = w.wreck->entity_id();
    tick_until([&] { w.sim.tick(); }, "the guard helps with the unit", 10,
               [&] { return helper->reclaim_target_id() == target_id; });
    tick_until([&] { w.sim.tick(); }, "the guard helps with the wreck", 10,
               [&] { return helper->reclaim_target_id() == wreck_id; });
}

namespace {

/// An engineer reclaiming the wreck, its script making it its focus, and its guard, registered
/// before it (so that it ticks first) or after.
struct HelpedReclaim : ReclaimSim {
    Unit* guard = nullptr;
    Unit* eng = nullptr;

    explicit HelpedReclaim(const char* costs, bool guard_first = false) {
        run(std::string("function Reclaimer:GetReclaimCosts(target) return ") + costs + " end");
        focuses_as_faf();
        run(R"(
            function Reclaimer:OnStopReclaim(target)
                table.insert(log, self.name .. ' stop ' .. tostring(target ~= nil))
            end
            function wreck:OnReclaimed(by) table.insert(log, 'by ' .. by.name) end
        )");
        for (const char* who : {guard_first ? "guard" : "eng", guard_first ? "eng" : "guard"}) {
            const bool guards = std::string(who) == "guard";
            Unit* u = engineer(guards ? 12.0f : 10.0f);
            u->add_category("ENGINEER");
            lua_rawgeti(L, LUA_REGISTRYINDEX, u->lua_table_ref());
            lua_pushstring(L, "name");
            lua_pushstring(L, who);
            lua_rawset(L, -3);
            lua_pop(L, 1);
            (guards ? guard : eng) = u;
        }
        eng->push_command(order(CommandType::Reclaim, wreck->entity_id()), true);
        UnitCommand help = order(CommandType::Guard, eng->entity_id());
        help.command_id = 7;
        guard->push_command(help, true);
    }

    bool wreck_gone(EntityId id) const {
        const osc::sim::Entity* prop = sim.entity_registry().find(id);
        return !prop || prop->destroyed();
    }
};

} // namespace

TEST_CASE("A guard's help with a reclaim is a Reclaim of its own ahead of its Guard, begun the "
          "tick after it is handed out",
          "[reclaim][guard]") {
    HelpedReclaim w("10, 100, 50");
    const EntityId wreck_id = w.wreck->entity_id();
    tick_until([&] { w.sim.tick(); }, "the help is handed out", 10,
               [&] { return w.guard->command_queue().size() == 2; });
    const UnitCommand& help = w.guard->command_queue().front();
    CHECK(help.type == CommandType::Reclaim);
    CHECK(help.from_guard);
    CHECK(help.target_id == wreck_id);
    CHECK(help.command_id == 7);
    CHECK_FALSE(w.guard->is_reclaiming());
    w.sim.tick();
    CHECK(w.guard->reclaim_target_id() == wreck_id);
    CHECK_FALSE(w.in_state(*w.guard, "Reclaiming"));
    w.sim.tick();
    CHECK(w.in_state(*w.guard, "Reclaiming"));
}

TEST_CASE("A guard helps reclaim a prop worth nothing as one with a price", "[reclaim][guard]") {
    const char* costs = GENERATE("2, 0, 0", "2, 0, 30");
    CAPTURE(costs);
    HelpedReclaim w(costs);
    const int steps = reclaim_steps(w);
    CHECK(steps < 20);
}

TEST_CASE("The guard's step that takes the last of a prop destroys it at once, and the guard hears "
          "OnStopReclaim the tick after, with nil",
          "[reclaim][guard]") {
    const bool guard_first = GENERATE(false, true);
    CAPTURE(guard_first);
    HelpedReclaim w("1.6, 0, 30", guard_first);
    const EntityId wreck_id = w.wreck->entity_id();
    std::string heard;
    tick_until(
        [&] {
            REQUIRE_FALSE(w.wreck_gone(wreck_id));
            w.sim.tick();
            heard = w.heard();
        },
        "the prop is reclaimed", 40, [&] { return !heard.empty(); });
    CHECK(w.wreck_gone(wreck_id));
    CHECK(heard == (guard_first ? "by guard,eng stop true" : "by guard"));
    w.sim.tick();
    CHECK(w.heard() == (guard_first ? "guard stop false" : "eng stop false,guard stop false"));
}

TEST_CASE("A guard keeps at a unit worn down until its ward finishes it", "[reclaim][guard]") {
    ReclaimSim w;
    w.run("function Reclaimer:GetReclaimCosts(target) return 0.5, 100, 50 end");
    Unit* eng = w.engineer(10.0f);
    Unit* helper = w.engineer(12.0f);
    eng->add_category("ENGINEER");
    helper->add_category("ENGINEER");
    const EntityId target_id = w.target->entity_id();
    eng->push_command(order(CommandType::Reclaim, target_id), true);
    helper->push_command(order(CommandType::Guard, eng->entity_id()), true);
    tick_until([&] { w.sim.tick(); }, "the guard helps", 10,
               [&] { return helper->reclaim_target_id() == target_id; });
    REQUIRE(w.log().empty());
    eng->push_command(order(CommandType::Stop, EntityId()), true);
    for (int t = 0; t < 10; ++t) {
        w.sim.tick();
    }
    CHECK(w.log().empty());
    CHECK(w.target->health() == 20.0f);
    CHECK(helper->reclaim_target_id() == target_id);
    eng->push_command(order(CommandType::Reclaim, target_id), true);
    w.sim.tick();
    CHECK(w.log() == "reclaimed,wreck 0");
}

TEST_CASE("A guard its ward reclaims reclaims itself no more than an ordered one could",
          "[reclaim][guard]") {
    ReclaimSim w;
    w.run("function Reclaimer:GetReclaimCosts(target) return 1, 100, 50 end");
    Unit* eng = w.engineer(10.0f);
    Unit* helper = w.engineer(12.0f);
    eng->add_category("ENGINEER");
    helper->add_category("ENGINEER");
    helper->add_category("RECLAIMABLE");
    helper->set_max_health(100.0f);
    helper->set_health(100.0f);
    eng->push_command(order(CommandType::Reclaim, helper->entity_id()), true);
    helper->push_command(order(CommandType::Guard, eng->entity_id()), true);
    for (int t = 0; t < 5; ++t) {
        w.sim.tick();
        CHECK_FALSE(helper->is_reclaiming());
    }
    CHECK(helper->health() == 50.0f);
}

TEST_CASE("A guard ordered in place of a reclaim ends the reclaim, as any other order",
          "[reclaim][guard]") {
    const bool of_a_point = GENERATE(false, true);
    CAPTURE(of_a_point);
    ReclaimSim w;
    w.run("function Reclaimer:OnStopReclaim(target) table.insert(log, 'stop') end");
    Unit* eng = w.engineer(10.0f);
    const Unit* other = w.engineer(12.0f);
    eng->push_command(order(CommandType::Reclaim, w.wreck->entity_id()), true);
    w.sim.tick();
    REQUIRE(eng->is_reclaiming());
    UnitCommand guard = order(CommandType::Guard, of_a_point ? EntityId() : other->entity_id());
    guard.target_pos = other->position();
    eng->push_command(guard, true);
    w.sim.tick();
    CHECK_FALSE(eng->is_reclaiming());
    CHECK(w.log() == "stop");
}

TEST_CASE("GetFocusUnit gives the unit a reclaimer wears down, not its wreck or a prop, and "
          "nothing once the reclaim ends",
          "[reclaim][focus]") {
    const bool faf = GENERATE(false, true);
    CAPTURE(faf);
    ReclaimSim w;
    if (faf) {
        w.focuses_as_faf();
    }
    Unit* eng = w.engineer(10.0f);
    SECTION("a unit, then its wreck") {
        eng->push_command(order(CommandType::Reclaim, w.target->entity_id()), true);
        w.sim.tick();
        REQUIRE(eng->reclaim_target_id() == w.target->entity_id());
        CHECK(w.focus_unit(*eng) == w.target);
        tick_until([&] { w.sim.tick(); }, "the unit is a wreck", 10,
                   [&] { return eng->reclaim_target_id() == w.wreck->entity_id(); });
        CHECK(eng->focus_entity_id() == w.wreck->entity_id());
        CHECK(w.focus_unit(*eng) == nullptr);
    }
    SECTION("a prop") {
        eng->push_command(order(CommandType::Reclaim, w.wreck->entity_id()), true);
        w.sim.tick();
        w.sim.tick();
        REQUIRE(eng->reclaim_target_id() == w.wreck->entity_id());
        CHECK(eng->focus_entity_id() == (faf ? w.wreck->entity_id() : EntityId()));
        CHECK(w.focus_unit(*eng) == nullptr);
    }
    SECTION("a unit let go") {
        eng->push_command(order(CommandType::Reclaim, w.target->entity_id()), true);
        w.sim.tick();
        REQUIRE(w.focus_unit(*eng) == w.target);
        eng->push_command(order(CommandType::Stop, EntityId()), true);
        w.sim.tick();
        REQUIRE_FALSE(eng->is_reclaiming());
        CHECK_FALSE(eng->focus_entity_id());
        CHECK(w.focus_unit(*eng) == nullptr);
    }
}

TEST_CASE("A reclaimed unit wears down by its max health over the reclaim time in ticks",
          "[reclaim]") {
    const osc::f32 seconds = GENERATE(0.5f, 0.33f);
    CAPTURE(seconds);
    ReclaimSim w;
    w.run("function Reclaimer:GetReclaimCosts(target) return " + std::to_string(seconds) +
          ", 100, 50 end");
    Unit* eng = w.engineer(10.0f);
    eng->push_command(order(CommandType::Reclaim, w.target->entity_id()), true);
    w.sim.tick();
    CHECK(w.target->health() == 100.0f - 100.0f / (seconds * 10.0f));
}

TEST_CASE("A reclaim takes nothing while the reclaimer's arm is off its target", "[reclaim][arm]") {
    ReclaimSim w;
    Unit* eng = w.engineer(10.0f);
    auto arm = std::make_unique<osc::sim::AimManipulator>();
    arm->set_builder_arm(true);
    arm->set_enabled(false);
    osc::sim::Manipulator* raw = eng->add_manipulator(std::move(arm));
    eng->set_builder_on_target(false);
    eng->push_command(order(CommandType::Reclaim, w.wreck->entity_id()), true);
    for (int i = 0; i < 4; ++i) {
        w.sim.tick();
        CHECK(eng->reclaim_target_id() == w.wreck->entity_id());
        CHECK(w.wreck->fraction_complete() == 1.0f);
        CHECK(eng->economy().reclaim_mass == 0.0f);
    }
    raw->set_enabled(true);
    w.sim.tick();
    CHECK(w.wreck->fraction_complete() == 1.0f);
    w.sim.tick();
    CHECK(eng->economy().reclaim_mass == 3.0f);
    w.sim.tick();
    CHECK(w.wreck->fraction_complete() < 1.0f);
}

TEST_CASE("A paused engineer reclaims a prop as an unpaused one", "[reclaim][pause]") {
    ReclaimSim w;
    Unit* eng = w.engineer(10.0f);
    eng->set_paused(true);
    eng->push_command(order(CommandType::Reclaim, w.wreck->entity_id()), true);
    w.sim.tick();
    CHECK(eng->reclaim_target_id() == w.wreck->entity_id());
    w.sim.tick();
    CHECK(eng->economy().reclaim_mass == 3.0f);
    w.sim.tick();
    CHECK(w.wreck->fraction_complete() < 1.0f);
}

TEST_CASE("On FAF's data a paused engineer's reclaim of a prop holds, as FAF's exe",
          "[reclaim][pause]") {
    // FA-Binary-Patches section/StopReclaimWhenPaused.cpp
    const osc::f32 start = GENERATE(1.0f, 0.2f);
    CAPTURE(start);
    ReclaimSim w;
    w.sim.set_faf_exe(true);
    w.sim.add_army("ARMY_1", "ARMY_1"); // an army to bank in
    w.wreck->set_fraction_complete(start);
    Unit* eng = w.engineer(10.0f);
    eng->set_army(0);
    eng->set_paused(true);
    eng->push_command(order(CommandType::Reclaim, w.wreck->entity_id()), true);
    osc::f32 left = start;
    for (int i = 0; i < 5; ++i) {
        w.sim.tick();
        if (i >= 2) {
            left -= 1e-8f;
        }
        CHECK(eng->reclaim_target_id() == w.wreck->entity_id());
        CHECK(w.wreck->fraction_complete() == left);
        CHECK(eng->economy().reclaimed_mass == 0.0);
    }
    CHECK(w.sim.get_army(0)->economy().mass.reclaimed == 0.0f);
    REQUIRE_FALSE(eng->command_queue().empty());
    eng->set_paused(false);
    w.sim.tick();
    CHECK(w.wreck->fraction_complete() < left);
    CHECK(eng->economy().reclaimed_mass > 0.0);
}

TEST_CASE("A reclaimer hears OnAssignedFocusEntity each tick it wears a unit down, and once "
          "more for the unit's wreck",
          "[reclaim][focus]") {
    // CUnitReclaimTask's Starting state calls Unit::SetFocusEntity on the
    // unit every tick it wears it down, after OnStartReclaim and before the
    // health goes, and once more on the wreck that replaces it; a prop's
    // reclaim sets no focus
    ReclaimSim w;
    const std::string code = R"(
        function Reclaimer:OnStartReclaim(target) table.insert(log, 'start') end
        function Reclaimer:OnAssignedFocusEntity(...)
            table.insert(log, 'focus ' .. arg.n .. ' ' .. tostring(health()))
        end
    )";
    REQUIRE(luaL_loadbuffer(w.L, code.c_str(), code.size(), "focus") == 0);
    REQUIRE(lua_pcall(w.L, 0, 0, 0) == 0);
    // health(): the reclaimed unit's, nil once it has left the sim
    EntityId target_id = w.target->entity_id();
    lua_pushlightuserdata(w.L, &w.sim);
    lua_pushlightuserdata(w.L, &target_id);
    lua_pushcclosure(
        w.L,
        [](lua_State* L) -> int {
            auto* sim = static_cast<SimState*>(lua_touserdata(L, lua_upvalueindex(1)));
            const auto* id = static_cast<const EntityId*>(lua_touserdata(L, lua_upvalueindex(2)));
            const osc::sim::Entity* target = sim->entity_registry().find(*id);
            if (target) {
                lua_pushnumber(L, target->health());
            } else {
                lua_pushnil(L);
            }
            return 1;
        },
        2);
    lua_setglobal(w.L, "health");
    Unit* eng = w.engineer(10.0f);
    eng->push_command(order(CommandType::Reclaim, target_id), true);
    w.sim.tick();
    CHECK(w.heard() == "start,focus 0 100");
    for (const char* tick : {"focus 0 80", "focus 0 60", "focus 0 40"}) {
        w.sim.tick();
        CHECK(w.heard() == tick);
    }
    w.sim.tick();
    CHECK(w.heard() == "focus 0 20,reclaimed,wreck 0,focus 0 20");
    REQUIRE(eng->reclaim_target_id() == w.wreck->entity_id());
    for (int i = 0; i < 3; ++i) {
        w.sim.tick();
        CHECK(w.heard().empty());
    }
}

TEST_CASE("A unit under construction loses health with its fraction as it is reclaimed, and is "
          "built on from where the reclaim left it",
          "[reclaim][build]") {
    // CUnitReclaimTask steps a unit under construction by Unit::Materialize
    // with its rate negated, which takes the health down with the fraction.
    // A build step brings the fraction level with the health first, so a T1
    // power generator built to 60% and reclaimed to 20% goes on from 20%.
    ReclaimSim w;
    Unit* frame = w.frame(0.6f, 360.0f);
    Unit* eng = w.engineer(10.0f);
    eng->set_build_rate(5.0f);
    eng->push_command(order(CommandType::Reclaim, frame->entity_id()), true);
    osc::f32 apart = 0.0f; // the furthest its health strays from its fraction's share
    tick_until(
        [&] {
            w.sim.tick();
            apart =
                std::max(apart, std::fabs(frame->health() - 600.0f * frame->fraction_complete()));
        },
        "the frame is reclaimed to 20%", 200, [&] { return frame->fraction_complete() <= 0.2f; });
    CHECK(apart < 0.01f);
    const osc::f32 left = frame->fraction_complete();

    eng->push_command(order(CommandType::Repair, frame->entity_id()), true);
    tick_until([&] { w.sim.tick(); }, "the build goes on", 20,
               [&] { return frame->fraction_complete() > left; });
    // One step of 5 / 125 a second on from what the reclaim (and the decay
    // since) left, not back at 60%
    CHECK(frame->fraction_complete() < left + 0.005f);
    CHECK(frame->health() == Catch::Approx(600.0f * frame->fraction_complete()).margin(0.01f));
}

TEST_CASE("A damaged unit under construction is reclaimed from its health's share, for that "
          "share's mass",
          "[reclaim][economy]") {
    // As CUnitReclaimTask starts on a unit under construction it makes it no
    // more complete than its health's share; its steps then credit the mass of
    // what they take off. A frame built to 60% with half that health left
    // pays 30% of its 75 mass, not 60%.
    ReclaimSim w;
    w.sim.add_army("ARMY_1", "ARMY_1"); // an army to bank in
    Unit* frame = w.frame(0.6f, 180.0f, false);
    const EntityId frame_id = frame->entity_id();
    Unit* eng = w.engineer(10.0f);
    eng->set_army(0);
    eng->set_build_rate(5.0f);
    eng->push_command(order(CommandType::Reclaim, frame_id), true);
    tick_until([&] { w.sim.tick(); }, "the reclaim takes the frame's costs", 10,
               [&] { return eng->economy().reclaim_mass > 0.0; });
    CHECK(frame->fraction_complete() == 0.3f);
    CHECK(frame->health() == 180.0f);
    tick_until([&] { w.sim.tick(); }, "the frame is reclaimed", 200,
               [&] { return frame->fraction_complete() <= 0.0f; });
    // (no blueprint costs, so it never decays: it stays, at nothing, with no OnReclaimed)
    CHECK(w.log().empty());
    CHECK(w.sim.get_army(0)->economy().mass.reclaimed == Catch::Approx(22.5));
}

TEST_CASE("The army's reclaimed total has each step of a reclaim in that step's own tick",
          "[reclaim][economy]") {
    ReclaimSim w;
    w.sim.add_army("ARMY_1", "ARMY_1");
    Unit* eng = w.engineer(10.0f);
    eng->set_army(0);
    eng->push_command(order(CommandType::Reclaim, w.wreck->entity_id()), true);
    const osc::f32& total = w.sim.get_army(0)->economy().mass.reclaimed;
    tick_until([&] { w.sim.tick(); }, "the reclaim's first step", 10,
               [&] { return eng->economy().reclaimed_mass > 0.0; });
    for (int steps = 1; steps <= 3; ++steps) {
        CHECK(total == Catch::Approx(steps * 3.0));
        w.sim.tick();
    }
}

TEST_CASE("A reclaim step banks its own tick's float, before the reclaimer's production",
          "[reclaim][economy]") {
    const double produces = GENERATE(0.0, 5.9);
    CAPTURE(produces);
    ReclaimSim w;
    w.sim.add_army("ARMY_1", "ARMY_1");
    const osc::sim::ArmyBrain& army = *w.sim.get_army(0);
    Unit* eng = w.engineer(10.0f);
    eng->set_army(0);
    eng->economy().production_active = true;
    eng->economy().production_mass = produces;
    eng->push_command(order(CommandType::Reclaim, w.wreck->entity_id()), true);
    tick_until([&] { w.sim.tick(); }, "the reclaim's first step", 10,
               [&] { return eng->economy().reclaimed_mass > 0.0; });
    const osc::f32 step = army.economy().mass.reclaimed;
    REQUIRE(step == Catch::Approx(3.0));
    w.sim.tick();
    CHECK(army.economy().mass.income == (step + static_cast<osc::f32>(produces) * 0.1f) / 0.1);
}

TEST_CASE("A unit under construction reclaimed to nothing ends by its own decay, not as reclaimed",
          "[reclaim][build]") {
    // CUnitReclaimTask never ends a frame it takes to nothing: the frame's own decay check
    // (Moho's Unit tick, Materialize(-0.1 / build time)) finds it with no health and calls
    // OnDecayed, retail's Destroy. No OnReclaimed, so no reclaim end effects or callbacks. The
    // reclaimer holds its order till the frame goes, and ends it the tick after.
    ReclaimSim w;
    Unit* frame = w.frame(0.1f, 60.0f);
    const EntityId frame_id = frame->entity_id();
    Unit* eng = w.engineer(10.0f);
    eng->set_build_rate(5.0f);
    eng->push_command(order(CommandType::Reclaim, frame_id), true);
    tick_until([&] { w.sim.tick(); }, "the frame decays", 200,
               [&] { return w.log().find("frame decayed") != std::string::npos; });
    CHECK(w.log() == "frame decayed");
    CHECK(frame->health() == 0.0f);
    CHECK(frame->fraction_complete() == 0.0f);
    REQUIRE(eng->command_queue().size() == 1);
    // Retail's OnDecayed destroys it (here from outside, between ticks, so the frame decays once
    // more in the tick it goes); the reclaimer's order ends the tick after, and nothing calls it
    // reclaimed.
    w.sim.entity_registry().destroy(*frame);
    w.sim.tick();
    CHECK(eng->command_queue().empty());
    CHECK(w.log().find("reclaimed") == std::string::npos);
}

TEST_CASE("A guard helping reclaim a unit under construction takes its health down with it",
          "[reclaim][guard]") {
    // The guard's own CUnitReclaimTask steps the unit by Unit::Materialize too. The ward's sets no
    // focus on such a unit: a script must.
    ReclaimSim w;
    w.focuses_as_faf();
    Unit* frame = w.frame(0.6f, 360.0f, false);
    Unit* eng = w.engineer(10.0f);
    Unit* helper = w.engineer(14.0f);
    for (Unit* u : {eng, helper}) {
        u->add_category("ENGINEER");
        u->set_build_rate(5.0f);
    }
    eng->push_command(order(CommandType::Reclaim, frame->entity_id()), true);
    helper->push_command(order(CommandType::Guard, eng->entity_id()), true);
    osc::f32 apart = 0.0f;
    const int ticks = tick_until(
        [&] {
            w.sim.tick();
            apart =
                std::max(apart, std::fabs(frame->health() - 600.0f * frame->fraction_complete()));
        },
        "the frame is reclaimed to 20%", 200, [&] { return frame->fraction_complete() <= 0.2f; });
    CHECK(ticks < 55); // alone, 0.4 at 1/150 a tick is 60 steps
    CHECK(apart < 0.01f);
}

namespace {

std::pair<Prop*, Unit*> walk_to_tree(ReclaimSim& w) {
    std::vector<osc::u16> heights(65 * 65, 0);
    osc::map::Heightmap hm(64, 64, 1.0f / 128.0f, std::move(heights));
    w.sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    w.sim.build_pathfinding_grid();
    w.sim.build_spatial_grid();
    w.sim.add_army("ARMY_1", "ARMY_1");

    auto p = std::make_unique<Prop>();
    p->set_position({16.7535f, 0.0f, 20.8718f});
    p->set_footprint_size(1.0f, 1.0f);
    p->reclaimable_category = true;
    Prop* tree = p.get();
    w.sim.entity_registry().register_entity(std::move(p));
    w.bind(*tree, nullptr, nullptr);

    Unit* eng = w.engineer(26.5f);
    eng->set_position({26.5f, 0.0f, 13.5f});
    eng->set_motion_type("RULEUMT_Land");
    eng->set_max_speed(1.7f);
    Unit::Drive drive;
    drive.max_accel = 50.0f;
    eng->set_drive(drive);
    eng->set_footprint_size(1.0f, 1.0f);
    osc::blueprints::UnitFootprints footprints;
    footprints.main.size_x = 1;
    footprints.main.size_z = 1;
    footprints.main.caps = osc::blueprints::occupancy::kLand;
    eng->set_footprints(footprints);
    eng->push_command(order(CommandType::Reclaim, tree->entity_id()), true);
    return {tree, eng};
}

} // namespace

TEST_CASE("A reclaimer out of reach walks to the cell nearest it a cell clear of the prop's, and "
          "reclaims from there",
          "[reclaim][approach]") {
    ReclaimSim w;
    auto [tree, eng] = walk_to_tree(w);
    w.sim.tick();
    REQUIRE(eng->navigator().busy());
    CHECK(eng->navigator().goal().x == 18.5f);
    CHECK(eng->navigator().goal().z == 18.5f);
    tick_until([&] { w.sim.tick(); }, "it reclaims the tree", 200,
               [&] { return eng->reclaim_target_id() == tree->entity_id(); });
    const osc::f32 dx = eng->position().x - tree->position().x;
    const osc::f32 dz = eng->position().z - tree->position().z;
    CHECK(dx * dx + dz * dz > 2.0f * 2.0f);
}

TEST_CASE("A reclaimer's place is no place another unit stands on", "[reclaim][approach]") {
    const bool stands = GENERATE(false, true);
    CAPTURE(stands);
    ReclaimSim w;
    Unit* eng = walk_to_tree(w).second;
    if (stands) {
        auto other = std::make_unique<Unit>();
        other->set_position({18.5f, 0.0f, 18.5f});
        other->set_collision_shape(
            {osc::sim::CollisionShapeType::BOX, 0.0f, 0.5f, 0.0f, 0.5f, 0.5f, 0.5f});
        w.sim.entity_registry().register_entity(std::move(other));
    }
    w.sim.tick();
    REQUIRE(eng->navigator().busy());
    CHECK(eng->navigator().goal().x == (stands ? 16.5f : 18.5f));
    CHECK(eng->navigator().goal().z == 18.5f);
}

TEST_CASE("A reclaimer walks on to its place when its target goes on the way, and the order ends "
          "there",
          "[reclaim][approach]") {
    for (const bool gone : {false, true}) {
        DYNAMIC_SECTION((gone ? "the tree gone on the way" : "the tree standing")) {
            ReclaimSim w;
            auto [tree, eng] = walk_to_tree(w);
            const osc::sim::EntityId tree_id = tree->entity_id();
            w.sim.tick();
            w.sim.tick();
            REQUIRE(eng->navigator().busy());
            if (gone) {
                w.sim.entity_registry().destroy(*tree);
            }
            w.sim.tick();
            CHECK(eng->navigator().busy());
            CHECK(eng->navigator().goal().x == 18.5f);
            CHECK(eng->navigator().goal().z == 18.5f);
            CHECK(eng->command_queue().size() == 1);
            tick_until([&] { w.sim.tick(); }, "the walk ends", 200,
                       [&] { return !eng->navigator().busy(); });
            const osc::f32 dx = eng->position().x - 18.5f;
            const osc::f32 dz = eng->position().z - 18.5f;
            CHECK(dx * dx + dz * dz < 1.0f);
            w.sim.tick();
            CHECK(eng->command_queue().empty() == gone);
            CHECK((eng->reclaim_target_id() == tree_id) == !gone);
        }
    }
}

TEST_CASE("A Reclaim order moved to another target makes that its unit's focus, until the order "
          "goes",
          "[reclaim][focus]") {
    const bool to_unit = GENERATE(false, true);
    const bool begun = GENERATE(false, true);
    CAPTURE(to_unit, begun);
    ReclaimSim w;
    auto [tree, eng] = walk_to_tree(w);
    // A player moves an order to another target of its kind only
    osc::sim::Entity* from = tree;
    osc::sim::Entity* to = w.wreck;
    if (to_unit) {
        Unit* other = w.engineer(12.0f);
        other->set_max_health(100.0f);
        other->set_health(100.0f);
        other->add_category("RECLAIMABLE");
        from = other;
        to = w.target;
    }
    UnitCommand reclaim = order(CommandType::Reclaim, from->entity_id());
    reclaim.command_id = 7;
    eng->push_command(reclaim, true);
    w.sim.tick();
    if (begun) {
        tick_until([&] { w.sim.tick(); }, "the reclaim begins", 200,
                   [&] { return eng->is_reclaiming(); });
    }
    REQUIRE(eng->is_reclaiming() == begun);
    w.move_order(*eng, 7, *to);
    REQUIRE(eng->command_queue().front().target_id == to->entity_id());
    REQUIRE_FALSE(eng->is_reclaiming());
    CHECK(eng->focus_entity_id() == to->entity_id());
    CHECK(w.focus_unit(*eng) == (to_unit ? w.target : nullptr));
    if (begun) {
        tick_until([&] { w.sim.tick(); }, "the reclaim of the new target begins", 200,
                   [&] { return eng->reclaim_target_id() == to->entity_id(); });
        CHECK(eng->focus_entity_id() == to->entity_id());
    }
    const bool cleared = GENERATE(false, true);
    CAPTURE(cleared);
    if (cleared) {
        eng->push_command(order(CommandType::Stop, EntityId()), true);
    } else {
        osc::sim::SimContext ctx = w.sim.sim_context();
        ctx.L = w.L;
        eng->remove_command(7, ctx);
    }
    w.sim.tick();
    CHECK_FALSE(eng->focus_entity_id());
}

TEST_CASE("A guard helps reclaim the new target of its ward's moved reclaim, unless the ward's "
          "script took its Reclaiming state away",
          "[reclaim][guard][focus]") {
    const bool faf = GENERATE(false, true);
    CAPTURE(faf);
    ReclaimSim w;
    w.run("function Reclaimer:GetReclaimCosts(target) return 2, 100, 50 end");
    if (faf) {
        w.run("function Reclaimer:OnStopReclaim(target)"
              " moho.unit_methods.SetUnitState(self, 'Reclaiming', false) end");
    }
    w.sim.add_army("ARMY_1", "ARMY_1");
    w.sim.add_army("ARMY_2", "ARMY_2");
    w.sim.set_alliance(0, 1, osc::sim::Alliance::Enemy);
    Unit* helper = w.engineer(12.0f);
    Unit* eng = w.engineer(10.0f);
    for (Unit* u : {helper, eng}) {
        u->add_category("ENGINEER");
        u->set_army(0);
    }
    helper->add_category("REPAIR");
    auto made = std::make_unique<Unit>();
    made->set_position({12.0f, 0.0f, 12.0f});
    made->set_max_health(100.0f);
    made->set_health(100.0f);
    made->add_category("RECLAIMABLE");
    Unit* next = made.get();
    w.sim.entity_registry().register_entity(std::move(made));
    w.bind(*next, "Target", nullptr);
    for (Unit* u : {w.target, next}) {
        u->set_army(1);
    }
    UnitCommand reclaim = order(CommandType::Reclaim, w.target->entity_id());
    reclaim.command_id = 7;
    eng->push_command(reclaim, true);
    tick_until([&] { w.sim.tick(); }, "the reclaim begins", 10,
               [&] { return w.in_state(*eng, "Reclaiming"); });
    w.move_order(*eng, 7, *next);
    REQUIRE(eng->command_queue().front().target_id == next->entity_id());
    CHECK(w.in_state(*eng, "Reclaiming") == !faf);
    helper->push_command(order(CommandType::Guard, eng->entity_id()), true);
    const EntityId next_id = next->entity_id();
    bool captures = false;
    tick_until(
        [&] {
            w.sim.tick();
            captures = captures || helper->is_capturing() ||
                       (!helper->command_queue().empty() &&
                        helper->command_queue().front().type == CommandType::Capture);
        },
        "the guard takes up the new target", 10,
        [&] { return captures || helper->reclaim_target_id() == next_id; });
    CHECK(captures == faf);
}

TEST_CASE("A guard's reclaim of its ward's focus turns to the unit its Guard is moved onto, and "
          "wears it down to its last health",
          "[reclaim][guard][focus]") {
    const bool helps = GENERATE(true, false);
    CAPTURE(helps);
    ReclaimSim w;
    w.run("function Reclaimer:GetReclaimCosts(target) return 2, 100, 50 end");
    Unit* eng = w.engineer(10.0f);
    Unit* helper = w.engineer(12.0f);
    eng->add_category("ENGINEER");
    helper->add_category("ENGINEER");
    auto made = std::make_unique<Unit>();
    made->set_position({14.0f, 0.0f, 12.0f});
    made->set_max_health(100.0f);
    made->set_health(100.0f);
    made->add_category("RECLAIMABLE");
    Unit* next = made.get();
    w.sim.entity_registry().register_entity(std::move(made));
    w.bind(*next, nullptr, "next_unit");
    w.run("function Reclaimer:OnStopReclaim(target)"
          " table.insert(log, 'stop ' .. tostring(target == next_unit)) end");
    if (helps) {
        eng->push_command(order(CommandType::Reclaim, w.target->entity_id()), true);
    }
    UnitCommand guard = order(CommandType::Guard, eng->entity_id());
    guard.command_id = 7;
    helper->push_command(guard, true);
    if (helps) {
        tick_until([&] { w.sim.tick(); }, "the guard helps", 10,
                   [&] { return helper->reclaim_target_id() == w.target->entity_id(); });
    } else {
        for (int t = 0; t < 4; ++t) {
            w.sim.tick();
        }
    }
    w.heard();
    w.move_order(*helper, 7, *next);
    REQUIRE(helper->command_queue().front().type ==
            (helps ? CommandType::Reclaim : CommandType::Guard));
    CHECK(helper->command_queue().front().target_id == next->entity_id());
    CHECK(w.heard() == (helps ? "stop false" : ""));
    CHECK((helper->focus_entity_id() == next->entity_id()) == helps);
    for (int t = 0; t < 40; ++t) {
        w.sim.tick();
    }
    CHECK_FALSE(next->destroyed());
    if (helps) {
        CHECK(next->health() > 0.0f);
        CHECK(next->health() <= 5.0f);
    } else {
        CHECK(next->health() == 100.0f);
    }
}
