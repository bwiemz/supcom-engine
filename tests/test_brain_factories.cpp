#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <memory>
#include <string>
#include <utility>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using osc::sim::Unit;
using osc::test::tick_until;

namespace {

struct World {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    World() {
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
        sim.get_army(0)->set_extra_storage(100000.0, 100000.0);
        sim.get_army(0)->set_stored_resources(100000.0, 100000.0);
        lua_State* L = state.raw();
        const std::string structure = " Defense = {MaxHealth = 100}, SizeX = 2, SizeY = 1,"
                                      " SizeZ = 2, Footprint = {SizeX = 2, SizeZ = 2},"
                                      " Physics = {MotionType = 'RULEUMT_None'}}";
        const std::string mobile =
            " Defense = {MaxHealth = 100}, SizeX = 0.6, SizeY = 0.5, SizeZ = 0.6,"
            " Footprint = {SizeX = 1, SizeZ = 1}, Physics = {MotionType = 'RULEUMT_Land',"
            " MaxSpeed = 2, MaxAcceleration = 2, MaxBrake = 2, TurnRate = 180}}";
        const std::string cost = " BuildTime = 1000, BuildCostMass = 1, BuildCostEnergy = 1";
        const std::vector<std::pair<std::string, std::string>> blueprints = {
            {"fac1", "Categories = {'STRUCTURE', 'FACTORY'}, General = {UpgradesTo = 'fac2',"
                     " CommandCaps = {RULEUCC_Guard = true}},"
                     " Economy = {BuildRate = 10, BuildableCategory = {'TECH1 MOBILE', 'fac2'}}," +
                         structure},
            {"fac2", "Categories = {'STRUCTURE', 'FACTORY'}, Economy = {BuildRate = 10,"
                     " BuildableCategory = {'TECH2 MOBILE'}," +
                         cost + "}," + structure},
            {"gate", "Categories = {'STRUCTURE', 'FACTORY'}," + structure},
            {"carrier", "Categories = {'MOBILE', 'FACTORY'}, Economy = {BuildRate = 10,"
                        " BuildableCategory = {'TECH1 MOBILE'}}," +
                            mobile},
            {"engineer", "Categories = {'MOBILE', 'ENGINEER', 'REPAIR'}, General = {"
                         " CommandCaps = {RULEUCC_Repair = true}}, Economy = {BuildRate = 10,"
                         " MaxBuildDistance = 20, BuildableCategory = {'TECH1 STRUCTURE'}}," +
                             mobile},
            {"tank1", "Categories = {'MOBILE', 'TECH1'}, Economy = {" + cost + "}," + mobile},
            {"tank2", "Categories = {'MOBILE', 'TECH2'}, Economy = {" + cost + "}," + mobile},
            {"mex1", "Categories = {'STRUCTURE', 'TECH1'}, Economy = {" + cost + "}," + structure},
            {"mex2", "Categories = {'STRUCTURE', 'TECH2'}, Economy = {" + cost + "}," + structure},
        };
        for (const auto& [id, rest] : blueprints) {
            std::string code = "return {BlueprintId = '" + id + "', ";
            code += rest;
            REQUIRE(state.do_string(code).ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        }
        store.expose_to_lua(L);
        run(R"(
            Plain = setmetatable({}, {__index = moho.unit_methods})
            Plain.__index = Plain
            function Plain:CheckBuildRestriction(bp) return true end
            function tags(list)
                if list == nil then return 'nil' end
                if type(list) ~= 'table' then return tostring(list) end
                local s = ''
                for _, unit in ipairs(list) do s = s .. unit.tag .. ' ' end
                return s
            end
        )");
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        for (const auto& [id, rest] : blueprints) {
            lua_pushstring(L, id.c_str());
            lua_getglobal(L, "Plain");
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, sim.get_army(0));
        lua_rawset(L, -3);
        lua_pushvalue(L, -1);
        sim.get_army(0)->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
        lua_setglobal(L, "brain");
        run("setmetatable(brain, {__index = moho.aibrain_methods})");
        lua_settop(L, 0);
    }

    void run(const std::string& code) {
        const auto r = state.do_string(code);
        INFO((r.ok() ? std::string() : r.error().message));
        REQUIRE(r.ok());
        lua_settop(state.raw(), 0);
    }

    std::string eval(const std::string& expression) {
        const auto r = state.do_string("return tostring(" + expression + ")");
        const std::string text = r.ok() ? lua_tostring(state.raw(), -1) : r.error().message;
        lua_settop(state.raw(), 0);
        return text;
    }

    Unit& make(const std::string& tag, const std::string& bp, int x, int z = 20) {
        run(tag + " = CreateUnit('" + bp + "', 1, " + std::to_string(x) + ", 10, " +
            std::to_string(z) + ") " + tag + ".tag = '" + tag + "'");
        lua_State* L = state.raw();
        lua_getglobal(L, tag.c_str());
        lua_pushstring(L, "_c_object");
        lua_rawget(L, -2);
        auto* unit = static_cast<Unit*>(static_cast<osc::sim::Entity*>(lua_touserdata(L, -1)));
        lua_settop(L, 0);
        REQUIRE(unit);
        return *unit;
    }

    template <typename Done> void until(const char* what, Done&& done) {
        tick_until([&] { sim.tick(); }, what, 100, done);
    }
};

std::string builds(const Unit& unit) {
    std::string s;
    for (const auto& order : unit.command_queue()) {
        if (order.type == osc::sim::CommandType::BuildFactory) {
            s += order.blueprint_id + " ";
        }
    }
    return s;
}

} // namespace

TEST_CASE("A unit's CanBuild leaves out what its own restriction holds", "[sim][ai][factory]") {
    World w;
    w.make("held", "fac1", 20);
    w.make("free", "fac1", 40);
    REQUIRE(w.eval("held:CanBuild('tank1')") == "true");
    w.run("held:AddBuildRestriction(categories.TECH1)");
    CHECK(w.eval("held:CanBuild('tank1')") == "false");
    CHECK(w.eval("held:CanBuild('fac2')") == "true");
    CHECK(w.eval("free:CanBuild('TANK1')") == "true");
    CHECK(w.eval("free:CanBuild('tank2')") == "false");
}

TEST_CASE("A unit's CanBuild raises for an unknown blueprint and for wrong arguments",
          "[sim][ai][factory]") {
    World w;
    w.make("fac", "fac1", 20);
    CHECK_THAT(w.eval("fac:CanBuild('nosuch')"),
               ContainsSubstring("Unknown unit blueprint id: nosuch"));
    CHECK_THAT(w.eval("fac:CanBuild({})"),
               ContainsSubstring("attempt to use as string a table value"));
    CHECK_THAT(w.eval("fac:CanBuild()"), ContainsSubstring("expected 2 args, but got 1"));
    CHECK_THAT(w.eval("fac:CanBuild('tank1', 1)"), ContainsSubstring("expected 2 args, but got 3"));
}

TEST_CASE("CanBuildPlatoon picks from the army's static factories without a list, else from the "
          "list",
          "[sim][ai][factory][platoon]") {
    World w;
    w.make("boat", "carrier", 10);
    w.make("a", "fac1", 20);
    w.make("b", "fac1", 40);
    w.run("template = {'Name', 'Plan', {'tank1', 1, 1, 'attack', 'None'}}");
    CHECK(w.eval("tags(brain:CanBuildPlatoon(template))") == "a ");
    CHECK(w.eval("tags(brain:CanBuildPlatoon(template, {b, a}))") == "b ");
    CHECK(w.eval("tags(brain:CanBuildPlatoon(template, {boat}))") == "boat ");
    CHECK(w.eval("tags(brain:CanBuildPlatoon({'Name', 'Plan', {'TANK1', 1, 1}}, {a}))") == "a ");
    CHECK(w.eval("tags(brain:CanBuildPlatoon({'Name', 'Plan'}, {a}))").empty());
}

TEST_CASE("CanBuildPlatoon passes over a factory that can't take the build now",
          "[sim][ai][factory][platoon]") {
    World w;
    Unit& bad = w.make("bad", "fac1", 20);
    w.make("good", "fac1", 40);
    w.run("template = {'Name', 'Plan', {'tank1', 1, 1}}");
    REQUIRE(w.eval("tags(brain:CanBuildPlatoon(template, {bad}))") == "bad ");

    SECTION("busy") {
        w.run("IssueBuildFactory({bad}, 'tank1', 1)");
    }
    SECTION("upgrading") {
        w.run("IssueUpgrade({bad}, 'fac2')");
        REQUIRE(bad.command_queue().size() == 1);
    }
    SECTION("being built") {
        bad.set_is_being_built(true);
    }
    SECTION("dead") {
        w.run("bad:Kill()");
        REQUIRE(bad.is_dying());
    }
    SECTION("destroyed") {
        w.sim.entity_registry().destroy(bad);
    }
    SECTION("destroyed, its memory gone") {
        w.sim.entity_registry().destroy(bad);
        w.sim.tick();
        w.sim.tick();
    }
    SECTION("restricted itself") {
        w.run("bad:AddBuildRestriction(categories.TECH1)");
    }
    SECTION("of a blueprint that doesn't build it") {
        w.make("bad", "fac2", 60);
    }
    CHECK(w.eval("tags(brain:CanBuildPlatoon(template, {bad, good}))") == "good ");
    CHECK(w.eval("tags(brain:CanBuildPlatoon(template, {bad}))") == "nil");
}

TEST_CASE("CanBuildPlatoon takes a factory whose first order isn't a build",
          "[sim][ai][factory][platoon]") {
    World w;
    Unit& a = w.make("a", "fac1", 20);
    w.make("b", "fac1", 40);
    w.run("IssueFactoryAssist({a}, b) IssueBuildFactory({a}, 'tank1', 1)");
    REQUIRE(a.command_queue().size() == 2);
    REQUIRE(a.command_queue().front().type == osc::sim::CommandType::Guard);
    CHECK(w.eval("tags(brain:CanBuildPlatoon({{'tank1', 1, 1}}, {a, b}))") == "a ");
}

TEST_CASE("CanBuildPlatoon gives nil for an army restriction and for a list with no units",
          "[sim][ai][factory][platoon]") {
    World w;
    w.make("a", "fac1", 20);
    w.run("template = {{'tank1', 1, 1}}");
    CHECK(w.eval("tags(brain:CanBuildPlatoon(template, {}))") == "nil");
    CHECK(w.eval("tags(brain:CanBuildPlatoon(template, {{}, 5, 'a', brain}))") == "nil");
    CHECK(w.eval("tags(brain:CanBuildPlatoon(template, {{}, a}))") == "a ");
    w.run("AddBuildRestriction(1, categories.TECH1)");
    CHECK(w.eval("tags(brain:CanBuildPlatoon(template, {a}))") == "nil");
}

TEST_CASE("CanBuildPlatoon gives the factory of each row, in the rows' order",
          "[sim][ai][factory][platoon]") {
    World w;
    w.make("a", "fac1", 20);
    w.make("b", "fac2", 40);
    CHECK(w.eval("tags(brain:CanBuildPlatoon({'N', '', {'tank2', 1, 1}, {'tank1', 1, 1}},"
                 " {a, b}))") == "b a ");
    CHECK(w.eval("tags(brain:CanBuildPlatoon({'N', '', {'tank1', 1, 1}, {'tank1', 1, 2}},"
                 " {a}))") == "a a ");
    CHECK(w.eval("tags(brain:CanBuildPlatoon({'N', '', {'tank1', 1, 1}, {'tank2', 1, 1}},"
                 " {a}))") == "nil");
    CHECK(w.eval("tags(brain:CanBuildPlatoon({'N', '', {'nosuch', 1, 1}, {'tank1', 1, 1}},"
                 " {a}))") == "nil");
}

TEST_CASE("CanBuildPlatoon's wrong arguments", "[sim][ai][factory][platoon]") {
    World w;
    w.make("a", "fac1", 20);
    CHECK(w.eval("brain:CanBuildPlatoon('Name', {a})") == "nil");
    CHECK_THAT(w.eval("brain:CanBuildPlatoon({{'tank1', 1, 1}}, a.tag)"),
               ContainsSubstring("Suggested factory list is not a table!"));
    CHECK_THAT(w.eval("brain:CanBuildPlatoon({{'tank1', 1, 1}}, nil)"),
               ContainsSubstring("Suggested factory list is not a table!"));
    CHECK_THAT(w.eval("brain:CanBuildPlatoon()"),
               ContainsSubstring("expected between 2 and 3 args, but got 1"));
    CHECK_THAT(w.eval("brain:CanBuildPlatoon({}, {a}, 1)"),
               ContainsSubstring("expected between 2 and 3 args, but got 4"));
}

TEST_CASE("GetAvailableFactories lists the static factories that build and aren't busy",
          "[sim][ai][factory]") {
    World w;
    w.make("boat", "carrier", 10);
    w.make("shell", "gate", 15);
    Unit& a = w.make("a", "fac1", 20);
    w.make("b", "fac1", 40);
    Unit& c = w.make("c", "fac1", 60);
    w.make("eng", "engineer", 70);
    CHECK(w.eval("tags(brain:GetAvailableFactories())") == "a b c ");
    w.run("IssueFactoryAssist({a}, b) IssueBuildFactory({b}, 'tank1', 1)");
    REQUIRE(a.command_queue().size() == 1);
    CHECK(w.eval("tags(brain:GetAvailableFactories())") == "a c ");
    c.set_is_being_built(true);
    CHECK(w.eval("tags(brain:GetAvailableFactories())") == "a ");
    w.run("a:Kill()");
    CHECK(w.eval("tags(brain:GetAvailableFactories())").empty());
}

TEST_CASE("GetAvailableFactories keeps to a radius above 0, given with its point",
          "[sim][ai][factory]") {
    World w;
    w.make("a", "fac1", 20, 20);
    w.make("b", "fac1", 23, 24);
    w.make("c", "fac1", 60, 20);
    CHECK(w.eval("tags(brain:GetAvailableFactories({20, 10, 20}, 5))") == "a b ");
    CHECK(w.eval("tags(brain:GetAvailableFactories({20, 90, 20}, 4.99))") == "a ");
    CHECK(w.eval("tags(brain:GetAvailableFactories({20, 10, 20}, 0))") == "a b c ");
    CHECK(w.eval("tags(brain:GetAvailableFactories({20, 10, 20}, -3))") == "a b c ");
    CHECK(w.eval("tags(brain:GetAvailableFactories({20, 10, 20}))") == "a b c ");
}

TEST_CASE("GetAvailableFactories' wrong arguments", "[sim][ai][factory]") {
    World w;
    CHECK_THAT(w.eval("brain:GetAvailableFactories({1, 1, 1}, '5')"),
               ContainsSubstring("attempt to use as number a string value"));
    CHECK_THAT(w.eval("brain:GetAvailableFactories(nil, 5)"),
               ContainsSubstring("attempt to index a nil value"));
    CHECK_THAT(w.eval("brain:GetAvailableFactories({1, 1}, 5)"),
               ContainsSubstring("attempt to get as number a nil value"));
    CHECK_THAT(w.eval("brain:GetAvailableFactories({1, 1, 1}, 5, 1)"),
               ContainsSubstring("expected between 1 and 3 args, but got 4"));
}

TEST_CASE("DecideWhatToBuild gives the type's first blueprint its builder can build",
          "[sim][ai][factory]") {
    World w;
    w.make("eng", "engineer", 20);
    CHECK(w.eval("brain:DecideWhatToBuild(eng, 't1RESOURCE', {{'T1Resource', 'mex1'}})") == "mex1");
    CHECK(w.eval("brain:DecideWhatToBuild(eng, 'T1Resource', {{'T1Resource', 'mex2'}})") == "nil");
    CHECK(w.eval("brain:DecideWhatToBuild(eng, 'A', {{'A', 'mex2', 'nosuch', 'MEX1'}})") == "MEX1");
    CHECK(w.eval(
              "brain:DecideWhatToBuild(eng, 'A', {{'B', 'mex1'}, {'A', 'mex2'}, {'A', 'mex1'}})") ==
          "mex1");
    CHECK(w.eval("brain:DecideWhatToBuild(eng, 'A', {{'B', 'mex1'}})") == "nil");
    CHECK(w.eval("brain:DecideWhatToBuild(eng, 'A', 'mex1')") == "nil");
    w.run("eng:AddBuildRestriction(categories.mex1)");
    CHECK(w.eval("brain:DecideWhatToBuild(eng, 'A', {{'A', 'mex1'}})") == "nil");
}

TEST_CASE("DecideWhatToBuild's wrong arguments", "[sim][ai][factory]") {
    World w;
    w.make("eng", "engineer", 20);
    CHECK_THAT(w.eval("brain:DecideWhatToBuild(eng, 'A')"),
               ContainsSubstring("expected 4 args, but got 3"));
    CHECK_THAT(w.eval("brain:DecideWhatToBuild(eng, 'A', {}, 1)"),
               ContainsSubstring("expected 4 args, but got 5"));
    CHECK_THAT(w.eval("brain:DecideWhatToBuild(eng, {}, {})"),
               ContainsSubstring("attempt to use as string a table value"));
    CHECK_THAT(w.eval("brain:DecideWhatToBuild(eng, 'A', {{1, 'mex1'}})"),
               ContainsSubstring("attempt to get as string a number value"));
}

TEST_CASE("NumCurrentlyBuilding counts those who build or upgrade, not those who help",
          "[sim][ai][factory]") {
    World w;
    Unit& eng = w.make("eng", "engineer", 20);
    Unit& helper = w.make("helper", "engineer", 24);
    Unit& fac = w.make("fac", "fac1", 60);
    w.run("IssueBuildMobile({eng}, {22, 10, 26}, 'mex1', {}) IssueUpgrade({fac}, 'fac2')");
    w.until("both builds begin", [&] { return eng.is_building() && fac.is_building(); });
    w.run("site = eng:GetUnitBeingBuilt()");
    const auto count = [&](const std::string& buildee, const std::string& builder) {
        return w.eval("brain:NumCurrentlyBuilding(categories." + buildee + ", categories." +
                      builder + ")");
    };
    CHECK(count("mex1", "ENGINEER") == "1");
    w.run("IssueRepair({helper}, site)");
    w.until("the help begins", [&] { return helper.build_repairs(); });
    REQUIRE(helper.build_target_id() == eng.build_target_id());
    CHECK(count("mex1", "ENGINEER") == "1");
    CHECK(count("mex2", "ENGINEER") == "0");
    CHECK(count("mex1", "FACTORY") == "0");
    CHECK(count("fac2", "FACTORY") == "1");
    CHECK(count("STRUCTURE", "ALLUNITS") == "2");
    w.run("eng:Kill()");
    CHECK(count("mex1", "ENGINEER") == "0");
}

TEST_CASE("NumCurrentlyBuilding takes two categories", "[sim][ai][factory]") {
    World w;
    CHECK_THAT(w.eval("brain:NumCurrentlyBuilding(categories.TECH1)"),
               ContainsSubstring("expected 3 args, but got 2"));
    CHECK_THAT(w.eval("brain:NumCurrentlyBuilding(categories.TECH1, categories.TECH1, 1)"),
               ContainsSubstring("expected 3 args, but got 4"));
}

TEST_CASE("BuildUnit orders as many of a known blueprint as asked", "[sim][ai][factory]") {
    World w;
    Unit& a = w.make("a", "fac1", 20);
    CHECK(w.eval("brain:BuildUnit(a, 'tank1', 1)") == "1");
    CHECK(builds(a) == "tank1 ");
    w.run("brain:BuildUnit(a, 'TANK2', 3)");
    CHECK(builds(a) == "tank1 tank2 tank2 tank2 ");
    w.run("brain:BuildUnit(a, 'tank1', 0) brain:BuildUnit(a, 'nosuch', 1)");
    w.run("brain:BuildUnit(a, nil, 1)");
    CHECK(a.command_queue().size() == 4);
}

TEST_CASE("BuildUnit's orders go only to a unit that takes IssueBuildFactory's",
          "[sim][ai][factory]") {
    World w;
    Unit& a = w.make("a", "fac1", 20);
    Unit& shell = w.make("shell", "gate", 40);
    Unit& tank = w.make("tank", "tank1", 60);
    Unit& site = w.make("site", "engineer", 80);
    Unit& dead = w.make("dead", "fac1", 100);
    site.set_is_being_built(true);
    w.run("dead:Kill()");
    w.run("for _, unit in ipairs({a, shell, tank, site, dead}) do"
          " brain:BuildUnit(unit, 'tank1', 1) end");
    CHECK(builds(a) == "tank1 ");
    CHECK(shell.command_queue().empty());
    CHECK(tank.command_queue().empty());
    CHECK(site.command_queue().empty());
    CHECK(dead.command_queue().empty());
}

TEST_CASE("BuildUnit's wrong arguments", "[sim][ai][factory]") {
    World w;
    Unit& a = w.make("a", "fac1", 20);
    CHECK_THAT(w.eval("brain:BuildUnit(a, 'tank1')"),
               ContainsSubstring("expected 4 args, but got 3"));
    CHECK_THAT(w.eval("brain:BuildUnit(a, 'tank1', 'x')"),
               ContainsSubstring("attempt to get as int a string value"));
    CHECK(a.command_queue().empty());
}

TEST_CASE("BuildPlatoon orders each row's third value times the multiplier, rounded down",
          "[sim][ai][factory][platoon]") {
    World w;
    Unit& a = w.make("a", "fac1", 20);
    w.run("brain:BuildPlatoon({'N', '', {'tank1', -1, 6, 'attack', 'None'}}, {a}, 1)");
    CHECK(builds(a) == "tank1 tank1 tank1 tank1 tank1 tank1 ");
    Unit& b = w.make("b", "fac1", 40);
    w.run("brain:BuildPlatoon({'N', '', {'tank1', 1, 1}, {'tank2', 1, 3}}, {b}, 1.5)");
    CHECK(builds(b) == "tank1 tank2 tank2 tank2 tank2 ");
    Unit& c = w.make("c", "fac1", 60);
    w.run("brain:BuildPlatoon({'N', '', {'tank1', 1, 1}}, {c}, 0.5)");
    CHECK(c.command_queue().empty());
}

TEST_CASE("BuildPlatoon takes a builder for each row, and starts over after the last",
          "[sim][ai][factory][platoon]") {
    World w;
    Unit& a = w.make("a", "fac1", 20);
    Unit& b = w.make("b", "fac1", 40);
    w.run("rows = {'N', '', {'tank1', 1, 1}, {'tank2', 1, 1}, {'tank1', 1, 2}}");
    SECTION("over two") {
        w.run("brain:BuildPlatoon(rows, {a, b}, 1)");
        CHECK(builds(a) == "tank1 tank1 tank1 ");
        CHECK(builds(b) == "tank2 ");
    }
    SECTION("over one") {
        w.run("brain:BuildPlatoon(rows, {a}, 1)");
        CHECK(builds(a) == "tank1 tank2 tank1 tank1 ");
        CHECK(b.command_queue().empty());
    }
    SECTION("an entry with no unit takes its turn") {
        w.run("brain:BuildPlatoon(rows, {{}, b}, 1)");
        CHECK(builds(b) == "tank2 ");
    }
    SECTION("a destroyed builder takes its turn") {
        w.sim.entity_registry().destroy(a);
        w.sim.tick();
        w.sim.tick();
        w.run("brain:BuildPlatoon(rows, {a, b}, 1)");
        CHECK(builds(b) == "tank2 ");
    }
    SECTION("rows from the first") {
        w.run("brain:BuildPlatoon({{'tank1', 1, 1}, {'tank2', 1, 1}}, {a, b}, 1)");
        CHECK(builds(a) == "tank1 ");
        CHECK(builds(b) == "tank2 ");
    }
}

TEST_CASE("BuildPlatoon's wrong arguments", "[sim][ai][factory][platoon]") {
    World w;
    Unit& a = w.make("a", "fac1", 20);
    CHECK_THAT(w.eval("brain:BuildPlatoon({{'tank1', 1, 1}}, {a})"),
               ContainsSubstring("expected 4 args, but got 3"));
    CHECK_THAT(w.eval("brain:BuildPlatoon({{'tank1', 1}}, {a}, 1)"),
               ContainsSubstring("attempt to get as int a nil value"));
    CHECK_THAT(w.eval("brain:BuildPlatoon({{'tank1', 1, 1}}, {a}, {})"),
               ContainsSubstring("attempt to get as number a table value"));
    CHECK(a.command_queue().empty());
}
