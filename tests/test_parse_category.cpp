// ParseEntityCategory as Moho parses (faf-re EntityCategoryLookupResolver.cpp):
// commas separate clauses (a union), spaces join a clause's words (an
// intersection), and a word no blueprint has is left out.

#include <catch2/catch_test_macros.hpp>

#include "blueprints/blueprint_store.hpp"
#include "core/game_state.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "sim/blueprint_categories.hpp"
#include "sim/manipulator.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "ui/ui_control.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <string>
#include <utility>

namespace {

struct CategoryWorld {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};

    CategoryWorld() {
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        state.set_blueprint_store(&store);
        lua_State* L = state.raw();
        for (const char* bp : {
                 "{BlueprintId = 'mex1', Categories = {'MASSEXTRACTION', 'TECH1', 'STRUCTURE'}}",
                 "{BlueprintId = 'mex2', Categories = {'MASSEXTRACTION', 'TECH2', 'STRUCTURE'}}",
                 "{BlueprintId = 'mex3', Categories = {'MASSEXTRACTION', 'TECH3', 'STRUCTURE'}}",
                 "{BlueprintId = 'tank', Categories = {'LAND', 'TECH1', 'MOBILE'}}",
                 "{BlueprintId = 'acu', Categories = {'COMMAND', 'LAND'}}",
             }) {
            REQUIRE(state.do_string(std::string("return ") + bp).ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        }
        store.expose_to_lua(L);
    }

    /// Which of the blueprints `expr` takes, as "mex1 tank ..."
    std::string takes(const char* expr) {
        const std::string code = std::string(R"(
            local cat = ParseEntityCategory(')") +
                                 expr + R"(')
            local out = ''
            for _, id in {'mex1', 'mex2', 'mex3', 'tank', 'acu'} do
                if EntityCategoryContains(cat, id) then out = out .. id .. ' ' end
            end
            __osc_takes = out
        )";
        REQUIRE(state.do_string(code).ok());
        lua_State* L = state.raw();
        lua_getglobal(L, "__osc_takes");
        std::string out = lua_tostring(L, -1);
        lua_pop(L, 1);
        return out;
    }
};

} // namespace

TEST_CASE("ParseEntityCategory: spaces intersect, commas unite", "[category]") {
    CategoryWorld w;
    CHECK(w.takes("TECH1") == "mex1 tank ");
    CHECK(w.takes("MASSEXTRACTION TECH1") == "mex1 ");
    // Retail's AI adjacency category, and a buff's targets
    CHECK(w.takes("MASSEXTRACTION TECH3, MASSEXTRACTION TECH2") == "mex2 mex3 ");
    CHECK(w.takes("TECH3,COMMAND") == "mex3 acu ");
    // A blueprint's id is a word too
    CHECK(w.takes("tank,acu") == "tank acu ");
    CHECK(w.takes("ALLUNITS") == "mex1 mex2 mex3 tank acu ");
}

TEST_CASE("ParseEntityCategory leaves out words no blueprint has", "[category]") {
    CategoryWorld w;
    // An unknown word drops out of its clause, not the clause out of the union
    CHECK(w.takes("TECH1 FOOBAR") == "mex1 tank ");
    CHECK(w.takes("FOOBAR, COMMAND") == "acu ");
    // Nothing known, nothing taken; nor from an empty string or stray commas
    CHECK(w.takes("FOOBAR").empty());
    CHECK(w.takes("").empty());
    CHECK(w.takes(" , ,TECH2 ") == "mex2 ");
    // Words are as written: case counts
    CHECK(w.takes("tech1").empty());
}

TEST_CASE("ParseEntityCategory gives one category per string while it's held", "[category]") {
    CategoryWorld w;
    REQUIRE(w.state
                .do_string(R"(
        if type(categories.COMMAND) ~= 'userdata' then error('simple category must be userdata') end
        local a = ParseEntityCategory('MASSEXTRACTION TECH3, MASSEXTRACTION TECH2')
        if type(a) ~= 'userdata' then error('parsed category must be userdata') end
        local b = ParseEntityCategory('MASSEXTRACTION TECH3, MASSEXTRACTION TECH2')
        if a ~= b then error('parsed twice') end
        -- it combines as any category does and remains userdata
        local c = a + categories.COMMAND
        if type(c) ~= 'userdata' then error('compound category must be userdata') end
        if type(categories.LAND - categories.COMMAND) ~= 'userdata' then error('sub userdata') end
        if type(categories.LAND * categories.TECH1) ~= 'userdata' then error('mul userdata') end
        if tostring(categories.COMMAND) ~= 'COMMAND' then error('tostring simple') end
        if tostring(categories.COMMAND + categories.LAND) == 'COMMAND' then
            error('tostring compound')
        end
        if not EntityCategoryContains(c, 'acu') or not EntityCategoryContains(c, 'mex2') then
            error('combined')
        end
    )")
                .ok());
}

TEST_CASE("The engine tests units against a string as ParseEntityCategory parses it",
          "[category]") {
    CategoryWorld w;
    lua_State* L = w.state.raw();
    const int top = lua_gettop(L);
    const auto star = osc::lua::parse_entity_category(L, "MASSEXTRACTION * TECH1");
    CHECK(star.matches({"MASSEXTRACTION", "TECH1", "STRUCTURE"}));
    CHECK_FALSE(star.matches({"MASSEXTRACTION", "TECH2"}));
    const auto by_id = osc::lua::parse_entity_category(L, "tank + FOOBAR");
    CHECK(by_id.matches({"LAND", "tank"}));
    CHECK_FALSE(by_id.matches({"LAND"}));
    CHECK(osc::lua::parse_entity_category(L, "tech1").empty());
    CHECK(lua_gettop(L) == top);
}

TEST_CASE("EntityCategoryEmpty: whether any unit, prop or projectile blueprint is in it",
          "[category]") {
    CategoryWorld w;
    lua_State* L = w.state.raw();
    // Moho's set has a bit for every entity blueprint, a prop's and a
    // projectile's too.
    for (const auto& [type, bp] : {
             std::pair{osc::blueprints::BlueprintType::Prop,
                       "{BlueprintId = 'rock', Categories = {'RECLAIMABLE', 'OBSTRUCTSBUILDING'}}"},
             std::pair{osc::blueprints::BlueprintType::Projectile,
                       "{BlueprintId = 'shell', Categories = {'PROJECTILE', 'DIRECTFIRE'}}"},
         }) {
        REQUIRE(w.state.do_string(std::string("return ") + bp).ok());
        w.store.register_blueprint(L, type, lua_gettop(L));
        lua_pop(L, 1);
    }
    const auto empty = [&w](const char* expr) {
        REQUIRE(
            w.state.do_string(std::string("__osc_empty = EntityCategoryEmpty(") + expr + ")").ok());
        lua_State* S = w.state.raw();
        lua_getglobal(S, "__osc_empty");
        const bool yes = lua_toboolean(S, -1) != 0;
        lua_pop(S, 1);
        return yes;
    };
    CHECK_FALSE(empty("categories.TECH1"));
    CHECK_FALSE(empty("categories.MASSEXTRACTION * categories.TECH2"));
    CHECK(empty("categories.COMMAND * categories.TECH1"));
    CHECK(empty("categories.NAVAL"));
    // A prop's and a projectile's categories count; ALLUNITS holds neither.
    CHECK_FALSE(empty("categories.RECLAIMABLE"));
    CHECK_FALSE(empty("categories.DIRECTFIRE"));
    CHECK_FALSE(empty("categories.ALLPROJECTILES"));
    CHECK(empty("categories.RECLAIMABLE * categories.ALLUNITS"));
    CHECK(empty("categories.DIRECTFIRE * categories.ALLUNITS"));

    auto r = w.state.do_string("EntityCategoryEmpty()");
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().message.find("Test for an empty category\n  expected 1 args, but got 0") !=
          std::string::npos);
    r = w.state.do_string("EntityCategoryEmpty(1)");
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().message.find("attempt to use as EntityCategory a number value") !=
          std::string::npos);
}

TEST_CASE("Precomputed blueprint category bitsets stay exact across store growth and post-tick "
          "buildability cache",
          "[category]") {
    CategoryWorld w;
    lua_State* L = w.state.raw();

    // Initially no NAVAL unit exists.
    REQUIRE(w.state
                .do_string("__empty1 = EntityCategoryEmpty(categories.NAVAL)\n"
                           "__list1 = EntityCategoryGetUnitList(categories.TECH1)\n")
                .ok());
    lua_getglobal(L, "__empty1");
    CHECK(lua_toboolean(L, -1) != 0);
    lua_getglobal(L, "__list1");
    CHECK(luaL_getn(L, -1) == 2); // mex1, tank
    lua_pop(L, 2);

    // Register a new NAVAL TECH1 unit blueprint and a factory with BuildableCategory.
    REQUIRE(w.state
                .do_string("return {BlueprintId = 'boat', Categories = {'NAVAL', 'TECH1', "
                           "'MOBILE'}, Physics = {MotionType = 'RULEUMT_Water', MaxSpeed = 4}}")
                .ok());
    w.store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
    lua_pop(L, 1);
    REQUIRE(w.state
                .do_string("return {BlueprintId = 'nfac', Categories = {'STRUCTURE', 'FACTORY'}, "
                           "Physics = {MotionType = 'RULEUMT_None'}, "
                           "Economy = {BuildableCategory = {'NAVAL TECH1', 'mex2'}}}")
                .ok());
    w.store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
    lua_pop(L, 1);
    w.store.expose_to_lua(L);

    REQUIRE(w.state
                .do_string("__empty2 = EntityCategoryEmpty(categories.NAVAL)\n"
                           "__list2 = EntityCategoryGetUnitList(categories.TECH1)\n")
                .ok());
    lua_getglobal(L, "__empty2");
    CHECK(lua_toboolean(L, -1) == 0);
    lua_getglobal(L, "__list2");
    CHECK(luaL_getn(L, -1) == 3); // mex1, tank, boat
    lua_pop(L, 2);

    // Beat 0 (direct Lua fallback) vs beat >= 1 (precomputed build-info cache) must agree.
    for (int phase = 0; phase < 2; ++phase) {
        if (phase == 1) w.sim.tick();
        CHECK(osc::sim::blueprint_can_build(L, "nfac", "boat"));
        CHECK(osc::sim::blueprint_can_build(L, "nfac", "mex2"));
        CHECK_FALSE(osc::sim::blueprint_can_build(L, "nfac", "tank"));
        CHECK(osc::sim::blueprint_matches_buildable_category(L, "nfac", "boat"));
        CHECK(osc::sim::blueprint_matches_buildable_category(L, "nfac", "mex2"));
        CHECK_FALSE(osc::sim::blueprint_matches_buildable_category(L, "nfac", "tank"));
        CHECK(osc::sim::blueprint_is_mobile(L, "boat"));
        CHECK_FALSE(osc::sim::blueprint_is_mobile(L, "nfac"));
        CHECK(osc::sim::blueprint_builds(L, "nfac"));
        CHECK_FALSE(osc::sim::blueprint_builds(L, "boat"));
    }
}

TEST_CASE("A selection of any size is offered what all its units can build", "[category][ui]") {
    osc::GameStateManager game; // a game loading: a session, which the UI's tests ask for
    game.transition_to(osc::GameState::LOADING, nullptr);
    CategoryWorld w;
    osc::ui::UIControlRegistry controls;
    osc::lua::register_ui_bindings(w.state, controls);
    w.sim.add_army("ARMY_1", "ARMY_1");
    lua_State* L = w.state.raw();
    lua_pushstring(L, "__osc_game_state_mgr");
    lua_pushlightuserdata(L, &game);
    lua_rawset(L, LUA_REGISTRYINDEX);
    const auto run = [&](const std::string& code) {
        const auto r = w.state.do_string(code);
        INFO((r.ok() ? std::string() : r.error().message));
        REQUIRE(r.ok());
    };
    // Engineers that build an extractor each of TECH1 and TECH3; the odd ones' blueprints TECH2 too
    constexpr int kKinds = 40;
    for (int i = 0; i < kKinds; ++i) {
        run("return {BlueprintId = 'eng" + std::to_string(i) +
            "', Categories = {'MOBILE'}, Economy = {BuildableCategory = "
            "{'MASSEXTRACTION TECH1', 'MASSEXTRACTION TECH3', 'NOSUCHWORD'" +
            (i % 2 == 1 ? ", 'MASSEXTRACTION TECH2'" : "") + "}}}");
        w.store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
        lua_pop(L, 1);
    }
    w.store.expose_to_lua(L);
    run("selection = {} for i = 0, 199 do table.insert(selection, CreateUnit('eng' .. "
        "math.mod(i, " +
        std::to_string(kKinds) + "), 1, 10, 0, 10)) end");
    const auto offered = [&](const char* units) {
        run(std::string("local _, _, builds = GetUnitCommandData(") + units +
            ")\n"
            "offers = ''\n"
            "for _, id in {'mex1', 'mex2', 'mex3', 'tank', 'acu'} do\n"
            "  if EntityCategoryContains(builds, id) then offers = offers .. id .. ' ' end\n"
            "end");
        lua_getglobal(L, "offers");
        std::string out = lua_tostring(L, -1);
        lua_pop(L, 1);
        return out;
    };
    CHECK(offered("{selection[1]}") == "mex1 mex3 ");
    CHECK(offered("{selection[2]}") == "mex1 mex2 mex3 ");
    CHECK(offered("selection") == "mex1 mex3 ");
    // Less what one of them may not build
    run("return selection[60]");
    lua_pushstring(L, "_c_object");
    lua_rawget(L, -2);
    auto* unit = static_cast<osc::sim::Unit*>(lua_touserdata(L, -1));
    lua_pop(L, 2);
    REQUIRE(unit);
    unit->add_build_restriction(osc::sim::CategoryExpr::name("TECH3"));
    CHECK(offered("selection") == "mex1 ");
    // One that builds nothing leaves nothing
    run("table.insert(selection, CreateUnit('tank', 1, 10, 0, 10))");
    CHECK(offered("selection").empty());
}

TEST_CASE("Blueprints come in the order they were first registered", "[category]") {
    constexpr int kBots = 40;
    const auto id_of = [](int i) { return "bot" + std::to_string(100 + i); };
    const auto global = [](lua_State* L, const char* name) {
        lua_getglobal(L, name);
        std::string out = lua_tostring(L, -1);
        lua_pop(L, 1);
        return out;
    };
    const auto listed = [&](CategoryWorld& w, bool reversed) {
        lua_State* L = w.state.raw();
        const auto add = [&](const std::string& id) {
            REQUIRE(w.state.do_string("return {BlueprintId = '" + id + "', Categories = {'BOT'}}")
                        .ok());
            w.store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        };
        std::string order;
        std::string lua_list = "{'mex1', 'mex2', 'mex3', 'tank', 'acu'";
        for (int i = 0; i < kBots; ++i) {
            const std::string id = id_of(reversed ? kBots - 1 - i : i);
            add(id);
            order += (order.empty() ? "" : " ") + id;
            lua_list += ", '" + id + "'";
        }
        add(id_of(kBots / 2));
        w.store.expose_to_lua(L);
        REQUIRE(w.state
                    .do_string("__units = table.concat(EntityCategoryGetUnitList(categories.BOT), "
                               "' ')\n"
                               "local made = {}\n"
                               "for _, id in " +
                               lua_list +
                               "} do made[id] = true end\n"
                               "local keys, expected = {}, {}\n"
                               "for id in pairs(__blueprints) do table.insert(keys, id) end\n"
                               "for id in pairs(made) do table.insert(expected, id) end\n"
                               "__keys = table.concat(keys, ' ')\n"
                               "__expected = table.concat(expected, ' ')")
                    .ok());
        CHECK(global(L, "__units") == order);
        CHECK(global(L, "__keys") == global(L, "__expected"));
    };
    CategoryWorld forward;
    listed(forward, false);
    CategoryWorld backward;
    listed(backward, true);
}

TEST_CASE(
    "GetUnitCommandData gives the orders and toggles of any unit selected in their bits' order",
    "[category][ui]") {
    osc::GameStateManager game;
    game.transition_to(osc::GameState::LOADING, nullptr);
    CategoryWorld w;
    osc::ui::UIControlRegistry controls;
    osc::lua::register_ui_bindings(w.state, controls);
    w.sim.add_army("ARMY_1", "ARMY_1");
    lua_State* L = w.state.raw();
    lua_pushstring(L, "__osc_game_state_mgr");
    lua_pushlightuserdata(L, &game);
    lua_rawset(L, LUA_REGISTRYINDEX);

    const auto unit_of = [&](const char* name) {
        lua_getglobal(L, name);
        lua_pushstring(L, "_c_object");
        lua_rawget(L, -2);
        auto* unit = static_cast<osc::sim::Unit*>(lua_touserdata(L, -1));
        lua_pop(L, 2);
        return unit;
    };
    REQUIRE(w.state
                .do_string("commander = CreateUnit('acu', 1, 10, 0, 10)\n"
                           "tank = CreateUnit('tank', 1, 20, 0, 20)")
                .ok());
    auto* commander = unit_of("commander");
    auto* tank = unit_of("tank");
    REQUIRE(commander);
    REQUIRE(tank);
    for (const char* cap :
         {"RULEUCC_SiloBuildTactical", "RULEUCC_Teleport", "RULEUCC_Tactical", "RULEUCC_Overcharge",
          "RULEUCC_Script", "RULEUCC_Dive", "RULEUCC_Pause", "RULEUCC_Attack", "RULEUCC_Move"}) {
        commander->add_command_cap(cap);
    }
    commander->add_toggle_cap("RULEUTC_StealthToggle");
    commander->add_toggle_cap("RULEUTC_ShieldToggle");
    for (const char* cap : {"RULEUCC_SpecialAction", "RULEUCC_CallTransport",
                            "RULEUCC_RetaliateToggle", "RULEUCC_Move"}) {
        tank->add_command_cap(cap);
    }
    tank->add_toggle_cap("RULEUTC_WeaponToggle");

    REQUIRE(w.state
                .do_string("local orders, toggles = GetUnitCommandData({commander})\n"
                           "__orders = table.concat(orders, ' ')\n"
                           "__toggles = table.concat(toggles, ' ')\n"
                           "orders, toggles = GetUnitCommandData({commander, tank})\n"
                           "__both_orders = table.concat(orders, ' ')\n"
                           "__both_toggles = table.concat(toggles, ' ')")
                .ok());
    const auto global = [&](const char* name) {
        lua_getglobal(L, name);
        std::string out = lua_tostring(L, -1);
        lua_pop(L, 1);
        return out;
    };
    CHECK(global("__orders") ==
          "RULEUCC_Move RULEUCC_Attack RULEUCC_Tactical RULEUCC_Teleport RULEUCC_SiloBuildTactical "
          "RULEUCC_Pause RULEUCC_Overcharge RULEUCC_Dive");
    CHECK(global("__toggles") == "RULEUTC_ShieldToggle RULEUTC_StealthToggle");
    CHECK(global("__both_orders") ==
          "RULEUCC_Move RULEUCC_Attack RULEUCC_RetaliateToggle RULEUCC_CallTransport "
          "RULEUCC_Tactical RULEUCC_Teleport RULEUCC_SiloBuildTactical RULEUCC_Pause "
          "RULEUCC_Overcharge RULEUCC_Dive RULEUCC_SpecialAction");
    CHECK(global("__both_toggles") ==
          "RULEUTC_ShieldToggle RULEUTC_WeaponToggle RULEUTC_StealthToggle");
}
