#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "core/game_state.hpp"
#include "lua/factory_queue.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/user_bindings.hpp"
#include "renderer/input_handler.hpp"
#include "sim/lua_bytes.hpp"
#include "sim/manipulator.hpp"
#include "sim/script_class.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "ui/ui_control.hpp"

#include <lua.h>

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace {

struct IssueWorld {
    osc::lua::LuaState sim_lua;
    osc::sim::SimState sim{sim_lua.raw(), nullptr};
    osc::lua::LuaState ui;
    osc::blueprints::BlueprintStore store{ui.raw()};
    osc::ui::UIControlRegistry registry;
    osc::renderer::InputHandler input;
    osc::sim::EntityId id{};

    IssueWorld() {
        auto unit = std::make_unique<osc::sim::Unit>();
        unit->set_army(0);
        unit->set_blueprint_id("uel0001");
        unit->add_category("SELECTABLE");
        id = sim.entity_registry().register_entity(std::move(unit));
        osc::lua::register_moho_bindings(ui, sim);
        osc::lua::register_ui_bindings(ui, registry);
        osc::lua::register_user_bindings(ui);
        lua_State* L = ui.raw();
        ui.set_blueprint_store(&store);
        for (const char* bp : {"uel0101", "uel0105", "ueb0101", "ueb0201"}) {
            REQUIRE(ui.do_string(std::string("return {BlueprintId = '") + bp + "'}").ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        }
        lua_pushstring(L, "__osc_input_handler");
        lua_pushlightuserdata(L, &input);
        lua_rawset(L, LUA_REGISTRYINDEX);
        input.set_selected({id});
        osc::sim::push_entity_id(L, id);
        lua_setglobal(L, "id");
        osc::lua::push_units_for_ui(L, {id});
        lua_setglobal(L, "units");
        REQUIRE(ui.do_string(R"(
            seen = {}
            function OnCommandIssued(command) table.insert(seen, command) end
        )")
                    .ok());
    }

    /// A unit of army 1 of `bp` and `category`, called `name` in what the
    /// UI is told (told()).
    osc::sim::EntityId add_unit(const char* bp, const char* category, const char* name) {
        auto unit = std::make_unique<osc::sim::Unit>();
        unit->set_army(0);
        unit->set_blueprint_id(bp);
        unit->add_category("SELECTABLE");
        unit->add_category(category);
        const osc::sim::EntityId added = sim.entity_registry().register_entity(std::move(unit));
        lua_State* L = ui.raw();
        lua_getglobal(L, "names");
        if (!lua_istable(L, -1)) {
            lua_pop(L, 1);
            lua_newtable(L);
            lua_pushvalue(L, -1);
            lua_setglobal(L, "names");
        }
        osc::sim::push_entity_id(L, added);
        lua_pushstring(L, name);
        lua_rawset(L, -3);
        lua_pop(L, 1);
        names[added] = name;
        return added;
    }

    /// What OnCommandIssued was told since the last call: per order, its
    /// type, blueprint, units and a '!' if it clears.
    std::string told() {
        REQUIRE(ui.do_string(R"(
            local text = ''
            for _, c in seen do
                local units = ''
                for _, u in c.Units do units = units .. (names[u:GetEntityId()] or '?') end
                text = text .. c.CommandType .. ':' .. c.Blueprint .. ':' .. units
                    .. (c.Clear and '!' or '') .. ' '
            end
            seen = {}
            told_text = text
        )")
                    .ok());
        lua_State* L = ui.raw();
        lua_getglobal(L, "told_text");
        std::string text = lua_tostring(L, -1);
        lua_pop(L, 1);
        return text;
    }

    /// The orders scheduled since the last call, as told() writes them.
    std::string scheduled() {
        const auto pending = sim.command_scheduler().pending();
        std::string text;
        for (std::size_t i = scheduled_; i < pending.size(); ++i) {
            const auto& c = pending[i];
            text += c.command.blueprint_id + ':';
            for (const osc::sim::EntityId unit : c.unit_ids) {
                text += names[unit];
            }
            text += c.clear_existing ? "! " : " ";
        }
        scheduled_ = pending.size();
        return text;
    }

    /// The error `code` raises, or "" when it ran.
    std::string error_of(const std::string& code) {
        auto r = ui.do_string(code);
        return r.ok() ? std::string() : r.error().message;
    }

    std::map<osc::sim::EntityId, std::string> names;
    std::size_t scheduled_ = 0;

    bool check(const std::string& code) {
        auto r = ui.do_string(code);
        UNSCOPED_INFO((r.ok() ? std::string() : r.error().message));
        return r.ok();
    }
};

} // namespace

TEST_CASE("A UI script's order tells OnCommandIssued, its Lua data as LuaParams",
          "[ui][command_issued]") {
    IssueWorld w;
    REQUIRE(w.check("data = { TaskName = 'EnhanceTask', Enhancement = 'AdvancedEngineering' }"
                    " IssueCommand('UNITCOMMAND_Script', data, false)"));
    CHECK(w.check("assert(table.getn(seen) == 1, 'told ' .. table.getn(seen))"
                  " local c = seen[1]"
                  " assert(c.CommandType == 'Script' and c.Clear == false, 'kind')"
                  " assert(c.LuaParams ~= data and c.LuaParams.TaskName == 'EnhanceTask'"
                  "   and c.LuaParams.Enhancement == 'AdvancedEngineering', 'params')"
                  " assert(c.Blueprint == '' and c.Target.Type == 'None', 'target')"
                  " local p = c.Target.Position"
                  " assert(p[1] == 0 and p[2] == 0 and p[3] == 0, 'position')"
                  " assert(table.getn(c.Units) == 1 and c.Units[1]:GetEntityId() == id, 'units')"));
}

TEST_CASE("Each order a UI script issues through Moho's ISSUE_Command tells OnCommandIssued",
          "[ui][command_issued]") {
    IssueWorld w;
    static_cast<osc::sim::Unit*>(w.sim.entity_registry().find(w.id))->add_category("FACTORY");
    REQUIRE(w.check("IssueCommand('UNITCOMMAND_Stop')"
                    " IssueUnitCommand(units, 'UNITCOMMAND_Dive')"
                    " IssueUnitCommand(units, 'UNITCOMMAND_Stop', 'text')"
                    " IssueBlueprintCommand('UNITCOMMAND_Upgrade', 'ueb0201', 1, false)"
                    " IssueBlueprintCommand('UNITCOMMAND_BuildFactory', 'uel0101', 2)"
                    " IssueCommand('UNITCOMMAND_BuildSiloNuke')"));
    CHECK(w.check("local told = ''"
                  " for _, c in seen do"
                  "   told = told .. c.CommandType .. (c.Clear and '!' or '') .. c.Blueprint"
                  "     .. (c.LuaParams and '=' .. c.LuaParams or '') .. ' '"
                  " end"
                  " assert(told == 'Stop! Dive! Stop!=text Upgradeueb0201 BuildFactoryuel0101"
                  " BuildFactoryuel0101 ', told)"));
}

TEST_CASE("A UI script's Pause order goes to the sim as Moho's UNITCOMMAND_Pause",
          "[ui][command_issued]") {
    // faf-re cfunc_IssueCommandL: any command lexical but the silo builds goes to ISSUE_Command
    IssueWorld w;
    REQUIRE(w.check("IssueCommand('UNITCOMMAND_Pause')"
                    " IssueUnitCommand(units, 'Pause', nil, false)"));
    CHECK(w.check("local told = ''"
                  " for _, c in seen do told = told .. c.CommandType .. (c.Clear and '!' or '') end"
                  " assert(told == 'Pause!Pause', told)"));
    const auto pending = w.sim.command_scheduler().pending();
    REQUIRE(pending.size() == 2);
    for (const auto& c : pending) {
        CHECK(c.command.type == osc::sim::CommandType::Pause);
        CHECK(c.unit_ids == std::vector<osc::sim::EntityId>{w.id});
    }
    CHECK(pending[0].clear_existing);
    CHECK_FALSE(pending[1].clear_existing);
}

TEST_CASE("A command-mode Script order hands OnCommandIssued VerifyScriptCommand's answer",
          "[ui][command_issued][script]") {
    IssueWorld w;
    lua_State* L = w.ui.raw();
    REQUIRE(w.check("answer = { TaskName = 'AttackMove', UserValidated = true }"));
    lua_getglobal(L, "answer");
    const auto args = osc::sim::lua_to_bytes(L, -1);
    lua_pop(L, 1);
    REQUIRE(args);
    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = "RULEUCC_Script";
    mode.verify_script = [&](const std::vector<osc::sim::EntityId>&, osc::sim::EntityId,
                             const osc::sim::Vector3&, bool) {
        return std::optional(osc::renderer::VerifiedScript{{w.id}, *args});
    };
    const auto issued = w.input.click_in_command_mode(w.sim, mode, 40.0f, 60.0f, true);
    REQUIRE(issued);
    osc::lua::report_command_issued(L, *issued);
    CHECK(w.check("local c = seen[1]"
                  " assert(c.CommandType == 'Script' and c.Clear == false, 'kind')"
                  " assert(c.LuaParams.TaskName == 'AttackMove' and c.LuaParams.UserValidated,"
                  "   'params')"
                  " assert(c.Target.Type == 'Position' and c.Target.Position[1] == 40"
                  "   and c.Target.Position[3] == 60, 'target')"));
}

TEST_CASE(
    "OnCommandIssued's position for an order on a unit is where the unit was at the last beat",
    "[ui][command_issued]") {
    IssueWorld w;
    auto& target = *static_cast<osc::sim::Unit*>(
        w.sim.entity_registry().find(w.add_unit("uel0105", "ENGINEER", "E")));
    target.set_position({30.0f, 5.0f, 50.0f});
    w.sim.tick();
    osc::renderer::IssuedCommand order;
    order.type = "Guard";
    order.units = {w.id};
    order.target_id = target.entity_id();
    order.position = {40.0f, 1.0f, 60.0f};
    const auto report = [&] {
        osc::lua::report_command_issued(w.ui.raw(), order);
        REQUIRE(w.check("target = seen[1].Target seen = {}"));
    };
    osc::sim::push_entity_id(w.ui.raw(), target.entity_id());
    lua_setglobal(w.ui.raw(), "target_id");
    const char* at_unit = "local p = target.Position"
                          " assert(target.Type == 'Entity' and target.EntityId == target_id)"
                          " assert(p[1] == 30 and p[2] == 5 and p[3] == 50, p[1] .. ' ' .. p[3])";
    report();
    CHECK(w.check(at_unit));
    target.set_position({31.0f, 5.0f, 50.0f});
    report();
    CHECK(w.check(at_unit));

    order.target_id = {};
    report();
    CHECK(w.check("local p = target.Position"
                  " assert(target.Type == 'Position' and target.EntityId == nil)"
                  " assert(p[1] == 40 and p[2] == 1 and p[3] == 60)"));
}

TEST_CASE("OnCommandIssued has no id and no position for a target the interface doesn't know",
          "[ui][command_issued]") {
    IssueWorld w;
    const osc::sim::EntityId gone = w.add_unit("uel0105", "ENGINEER", "E");
    w.sim.entity_registry().destroy(*w.sim.entity_registry().find(gone));
    w.sim.tick();
    osc::renderer::IssuedCommand order;
    order.type = "Guard";
    order.units = {w.id};
    order.target_id = gone;
    order.position = {40.0f, 1.0f, 60.0f};
    osc::lua::report_command_issued(w.ui.raw(), order);
    CHECK(w.check("local t = seen[1].Target"
                  " assert(t.Type == 'Entity', t.Type)"
                  " assert(t.EntityId == nil and t.Position == nil, 'known')"));
}

TEST_CASE("IssueDockCommand tells OnCommandIssued each group's Dock, at its platform",
          "[ui][command_issued][dock]") {
    const bool clear = GENERATE(true, false);
    CAPTURE(clear);
    IssueWorld w;
    lua_State* L = w.ui.raw();
    lua_pushstring(L, "__osc_focus_army");
    lua_pushnumber(L, 0);
    lua_rawset(L, LUA_REGISTRYINDEX);
    const auto unit = [&](osc::sim::EntityId id) {
        return static_cast<osc::sim::Unit*>(w.sim.entity_registry().find(id));
    };
    const osc::sim::EntityId a = w.add_unit("uea0102", "AIR", "A");
    const osc::sim::EntityId b = w.add_unit("uea0102", "AIR", "B");
    for (const osc::sim::EntityId id : {a, b}) {
        unit(id)->add_command_cap("RULEUCC_Dock");
    }
    w.input.set_selected({a, b});
    const std::string dock = std::string("IssueDockCommand(") + (clear ? "true" : "false") + ")";

    REQUIRE(w.check(dock));
    CHECK(w.told().empty());
    CHECK(w.sim.command_scheduler().pending().empty());

    for (const float x : {20.0f, 40.0f}) {
        const osc::sim::EntityId pad = w.add_unit("ueb5202", "AIRSTAGINGPLATFORM", "P");
        unit(pad)->set_position({x, 2.0f, 10.0f});
        unit(pad)->set_docking_slots(1);
        osc::sim::push_entity_id(L, pad);
        lua_setglobal(L, x == 20.0f ? "near" : "far");
    }
    w.sim.tick();
    REQUIRE(w.check(dock));
    CHECK(w.check("local n, f = seen[1].Target, seen[2].Target"
                  " assert(n.Type == 'Entity' and n.EntityId == near and n.Position[1] == 20"
                  "   and n.Position[2] == 2 and n.Position[3] == 10, 'near')"
                  " assert(f.Type == 'Entity' and f.EntityId == far and f.Position[1] == 40,"
                  "   'far')"));
    CHECK(w.told() == (clear ? "Dock::A! Dock::B! " : "Dock::A Dock::B "));
    CHECK(w.scheduled() == (clear ? ":A! :B! " : ":A :B "));
}

TEST_CASE("IssueDockCommand passes over a platform attached to another entity",
          "[ui][command_issued][dock]") {
    const bool attached = GENERATE(false, true);
    CAPTURE(attached);
    IssueWorld w;
    lua_State* L = w.ui.raw();
    lua_pushstring(L, "__osc_focus_army");
    lua_pushnumber(L, 0);
    lua_rawset(L, LUA_REGISTRYINDEX);
    const auto unit = [&](osc::sim::EntityId id) {
        return static_cast<osc::sim::Unit*>(w.sim.entity_registry().find(id));
    };
    const osc::sim::EntityId a = w.add_unit("uea0102", "AIR", "A");
    unit(a)->add_command_cap("RULEUCC_Dock");
    w.input.set_selected({a});
    const osc::sim::EntityId pad = w.add_unit("ueb5202", "AIRSTAGINGPLATFORM", "P");
    unit(pad)->set_position({20.0f, 2.0f, 10.0f});
    unit(pad)->set_docking_slots(1);
    w.sim.tick();
    if (attached) {
        unit(pad)->set_parent(w.id, 0);
    }

    REQUIRE(w.check("IssueDockCommand(true)"));
    CHECK(w.told() == (attached ? "" : "Dock::A! "));
}

TEST_CASE("A Script order VerifyScriptCommand authorizes for no unit tells OnCommandIssued, and "
          "sends the sim nothing",
          "[ui][command_issued][script]") {
    IssueWorld w;
    lua_State* L = w.ui.raw();
    REQUIRE(w.check("answer = { TaskName = 'AttackMove', UserValidated = true }"));
    lua_getglobal(L, "answer");
    const auto args = osc::sim::lua_to_bytes(L, -1);
    lua_pop(L, 1);
    REQUIRE(args);
    std::optional<osc::renderer::VerifiedScript> verdict = osc::renderer::VerifiedScript{{}, *args};
    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = "RULEUCC_Script";
    mode.verify_script = [&](const std::vector<osc::sim::EntityId>&, osc::sim::EntityId,
                             const osc::sim::Vector3&, bool) { return verdict; };
    const auto issued = w.input.click_in_command_mode(w.sim, mode, 40.0f, 60.0f, false);
    REQUIRE(issued);
    osc::lua::report_command_issued(L, *issued);
    CHECK(w.check("local c = seen[1]"
                  " assert(c.CommandType == 'Script' and c.Clear == true, 'kind')"
                  " assert(table.getn(c.Units) == 0, 'units')"
                  " assert(c.LuaParams.TaskName == 'AttackMove', 'params')"
                  " assert(c.Target.Type == 'Position' and c.Target.Position[1] == 40"
                  "   and c.Target.Position[3] == 60, 'target')"));
    CHECK(w.sim.command_scheduler().pending().empty());

    verdict.reset();
    CHECK_FALSE(w.input.click_in_command_mode(w.sim, mode, 40.0f, 60.0f, false));
}

TEST_CASE("IssueBlueprintCommand's factory build goes count times to each selected factory, each "
          "order told",
          "[ui][command_issued]") {
    IssueWorld w;
    const osc::sim::EntityId f1 = w.add_unit("ueb0101", "FACTORY", "F1");
    const osc::sim::EntityId f2 = w.add_unit("ueb0101", "FACTORY", "F2");
    const osc::sim::EntityId e = w.add_unit("uel0105", "ENGINEER", "E");
    struct Case {
        std::unordered_set<osc::sim::EntityId> selection;
        const char* args;
        const char* told;
        const char* scheduled;
    };
    const Case cases[] = {
        {{f1},
         "'uel0105', 3",
         "BuildFactory:uel0105:F1 BuildFactory:uel0105:F1 BuildFactory:uel0105:F1 ",
         "uel0105:F1 uel0105:F1 uel0105:F1 "},
        {{f1, f2, e},
         "'uel0105', 2",
         "BuildFactory:uel0105:F1 BuildFactory:uel0105:F1 BuildFactory:uel0105:F2 "
         "BuildFactory:uel0105:F2 ",
         "uel0105:F1 uel0105:F1 uel0105:F2 uel0105:F2 "},
        {{e}, "'uel0105', 1", "", ""},
        {{f1},
         "'uel0105', 3, true",
         "BuildFactory:uel0105:F1! BuildFactory:uel0105:F1! BuildFactory:uel0105:F1! ",
         "uel0105:F1! uel0105:F1! uel0105:F1! "},
        {{f1}, "'UEL0105', 1", "BuildFactory:uel0105:F1 ", "uel0105:F1 "},
        {{f1},
         "'uel0105', 2.7",
         "BuildFactory:uel0105:F1 BuildFactory:uel0105:F1 ",
         "uel0105:F1 uel0105:F1 "},
        {{f1}, "'uel0105', 0", "", ""},
        {{f1}, "'uel0105', -1", "", ""},
        {{f1}, "'xxx9999', 1", "", ""},
    };
    for (const Case& c : cases) {
        INFO(c.args);
        w.input.set_selected(c.selection);
        REQUIRE(w.check(std::string("IssueBlueprintCommand('UNITCOMMAND_BuildFactory', ") + c.args +
                        ")"));
        CHECK(w.told() == c.told);
        CHECK(w.scheduled() == c.scheduled);
    }
}

TEST_CASE("IncreaseBuildCountInQueue puts factory builds in before its group's last, for every "
          "unit given that order, each told",
          "[ui][command_issued]") {
    IssueWorld w;
    lua_State* L = w.ui.raw();
    osc::GameStateManager game_state;
    game_state.transition_to(osc::GameState::GAME, nullptr);
    lua_pushstring(L, "__osc_game_state_mgr");
    lua_pushlightuserdata(L, &game_state);
    lua_rawset(L, LUA_REGISTRYINDEX);
    osc::lua::FactoryQueueDisplay display;
    lua_pushstring(L, "__osc_factory_queue");
    lua_pushlightuserdata(L, &display);
    lua_rawset(L, LUA_REGISTRYINDEX);

    const osc::sim::EntityId f1 = w.add_unit("ueb0101", "FACTORY", "F1");
    const osc::sim::EntityId f2 = w.add_unit("ueb0101", "FACTORY", "F2");
    auto& factory = *static_cast<osc::sim::Unit*>(w.sim.entity_registry().find(f1));
    factory.add_category("SHOWQUEUE");
    osc::sim::UnitCommand build;
    build.type = osc::sim::CommandType::BuildFactory;
    for (const auto& [bp, id] : {std::pair{"uel0105", 11u}, std::pair{"uel0101", 12u},
                                 std::pair{"uel0101", 13u}, std::pair{"uel0105", 14u}}) {
        build.blueprint_id = bp;
        build.command_id = id;
        factory.push_command(build, false);
    }
    build.blueprint_id = "uel0101";
    build.command_id = 13;
    static_cast<osc::sim::Unit*>(w.sim.entity_registry().find(f2))->push_command(build, false);
    display.set_current(L, &factory);
    lua_pop(L, 1);

    REQUIRE(w.check("IncreaseBuildCountInQueue(2, 2)"));
    CHECK(w.told() == "BuildFactory:uel0101:F1F2 BuildFactory:uel0101:F1F2 ");
    const auto pending = w.sim.command_scheduler().pending();
    REQUIRE(pending.size() == 2);
    for (const auto& c : pending) {
        CHECK(c.command.type == osc::sim::CommandType::BuildFactory);
        CHECK(c.command.blueprint_id == "uel0101");
        CHECK(c.command.insert_before == 13);
        CHECK_FALSE(c.clear_existing);
        CHECK(c.unit_ids.size() == 2);
    }
    CHECK(pending[0].command.command_id != pending[1].command.command_id);

    for (const char* call : {"IncreaseBuildCountInQueue(4, 1)", "IncreaseBuildCountInQueue(0, 1)",
                             "IncreaseBuildCountInQueue(1, 0)"}) {
        INFO(call);
        REQUIRE(w.check(call));
        CHECK(w.told().empty());
        CHECK(w.sim.command_scheduler().pending().size() == 2);
    }
}

namespace {

struct QueueSession {
    osc::GameStateManager game_state;
    osc::lua::FactoryQueueDisplay display;
    osc::sim::SimCallbackQueue queue;

    explicit QueueSession(IssueWorld& w) {
        game_state.transition_to(osc::GameState::GAME, nullptr);
        publish(w, "__osc_game_state_mgr", &game_state);
        publish(w, "__osc_factory_queue", &display);
        publish(w, "__osc_sim_callback_queue", &queue);
    }

    static void publish(IssueWorld& w, const char* key, void* object) {
        lua_State* L = w.ui.raw();
        lua_pushstring(L, key);
        lua_pushlightuserdata(L, object);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }
};

} // namespace

TEST_CASE("DecreaseBuildCountInQueue makes the shown item's orders fewer by id, the last first",
          "[ui][command_issued]") {
    IssueWorld w;
    lua_State* L = w.ui.raw();
    QueueSession session(w);
    auto& factory = *static_cast<osc::sim::Unit*>(
        w.sim.entity_registry().find(w.add_unit("ueb0101", "FACTORY", "F")));
    factory.add_category("SHOWQUEUE");
    for (const auto& [bp, id, count] :
         {std::tuple{"uel0105", 11u, 1}, std::tuple{"uel0101", 12u, 1},
          std::tuple{"uel0101", 13u, 3}, std::tuple{"uel0105", 14u, 1}}) {
        osc::sim::UnitCommand build;
        build.type = osc::sim::CommandType::BuildFactory;
        build.blueprint_id = bp;
        build.command_id = id;
        build.count = count;
        factory.push_command(build, false);
    }
    session.display.set_current(L, &factory);
    lua_pop(L, 1);

    using Fewer = std::vector<std::pair<double, double>>;
    std::vector<osc::sim::SimCallbackEntry> sent;
    const auto sent_since = [&] {
        Fewer fewer;
        for (auto& cb : session.queue.drain()) {
            CHECK(cb.func_name == osc::sim::kDecreaseCommandCountCallback);
            const auto number = [&](const char* key) {
                const auto it = cb.args.find(key);
                return it != cb.args.end() ? std::get<double>(it->second) : 0.0;
            };
            fewer.emplace_back(number("Command"), number("Count"));
            sent.push_back(cb);
            w.sim.submit_callback(std::move(cb));
        }
        return fewer;
    };

    REQUIRE(w.check("DecreaseBuildCountInQueue(2, 1) DecreaseBuildCountInQueue(2, 1)"));
    CHECK(sent_since() == Fewer{{13, 1}, {13, 1}});
    REQUIRE(w.check("DecreaseBuildCountInQueue(2, 5)"));
    CHECK(sent_since() == Fewer{{13, 1}, {12, 1}});
    for (const char* call :
         {"DecreaseBuildCountInQueue(2, 1)", "DecreaseBuildCountInQueue(4, 1)",
          "DecreaseBuildCountInQueue(0, 1)", "DecreaseBuildCountInQueue(1, 0)"}) {
        INFO(call);
        REQUIRE(w.check(call));
        CHECK(sent_since().empty());
    }
    CHECK(w.error_of("DecreaseBuildCountInQueue('2', 1)")
              .ends_with("attempt to use as integer a string value"));
    CHECK(w.error_of("DecreaseBuildCountInQueue(2, nil)")
              .ends_with("attempt to use as integer a nil value"));

    osc::sim::SimContext ctx = w.sim.sim_context();
    factory.remove_command(11, ctx);
    for (const auto& cb : sent) {
        w.sim.run_sim_callback(cb);
    }
    REQUIRE(factory.command_queue().size() == 1);
    CHECK(factory.command_queue().front().command_id == 14);
}

TEST_CASE(
    "DecreaseBuildCountInQueue names the orders the last beat left in an item of the same count",
    "[ui][command_issued]") {
    IssueWorld w;
    QueueSession session(w);
    lua_State* L = w.ui.raw();
    osc::sim::UnitCommand build;
    build.type = osc::sim::CommandType::BuildFactory;
    build.blueprint_id = "uel0105";
    auto& factory = *static_cast<osc::sim::Unit*>(
        w.sim.entity_registry().find(w.add_unit("ueb0101", "FACTORY", "F")));
    factory.add_category("SHOWQUEUE");
    build.command_id = 11;
    factory.push_command(build, false);
    session.display.set_current(L, &factory);
    lua_pop(L, 1);
    build.command_id = 12;
    factory.push_command(build, true);
    session.display.report_change(L, w.sim);
    REQUIRE(w.check("DecreaseBuildCountInQueue(1, 1)"));
    const auto sent = session.queue.drain();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].func_name == osc::sim::kDecreaseCommandCountCallback);
    CHECK(sent[0].args ==
          std::map<std::string, osc::sim::SimCallbackArg>{{"Command", 12.0}, {"Count", 1.0}});
}

TEST_CASE("IssueBlueprintCommand gives other orders count times to the whole selection, as Moho's",
          "[ui][command_issued]") {
    IssueWorld w;
    const osc::sim::EntityId f1 = w.add_unit("ueb0101", "FACTORY", "F1");
    const osc::sim::EntityId e = w.add_unit("uel0105", "ENGINEER", "E");
    w.input.set_selected({f1, e});
    REQUIRE(w.check("IssueBlueprintCommand('UNITCOMMAND_Upgrade', 'ueb0201', 2, false)"));
    CHECK(w.told() == "Upgrade:ueb0201:F1E Upgrade:ueb0201:F1E ");
    CHECK(w.scheduled() == "ueb0201:F1E ueb0201:F1E ");
    REQUIRE(w.check("IssueBlueprintCommand('UNITCOMMAND_Stop', 'uel0105', 2)"));
    CHECK(w.told() == "Stop:uel0105:F1E Stop:uel0105:F1E ");
    REQUIRE(w.check("IssueBlueprintCommand('UNITCOMMAND_BuildSiloNuke', 'uel0105', 3)"));
    CHECK(w.told().empty());
}

TEST_CASE("The UI's issue functions take and refuse their arguments in Moho's words",
          "[ui][command_issued]") {
    IssueWorld w;
    const osc::sim::EntityId f1 = w.add_unit("ueb0101", "FACTORY", "F1");
    w.input.set_selected({f1});
    osc::lua::push_units_for_ui(w.ui.raw(), {f1});
    lua_setglobal(w.ui.raw(), "units");
    const std::pair<const char*, const char*> refusals[] = {
        {"IssueBlueprintCommand('UNITCOMMAND_BuildFactory', 'uel0105')",
         "IssueBlueprintCommand(command, blueprintid, count, clear = false)\n  expected between 3 "
         "and 4 args, but got 2"},
        {"IssueBlueprintCommand('UNITCOMMAND_BuildFactory', 'uel0105', 'x')",
         "attempt to use as integer a string value"},
        {"IssueBlueprintCommand('UNITCOMMAND_BuildFactory', 'uel0105', '2')",
         "attempt to use as integer a string value"},
        {"IssueBlueprintCommand('UNITCOMMAND_BuildFactory', 'uel0105', nil)",
         "attempt to use as integer a nil value"},
        {"IssueBlueprintCommand('UNITCOMMAND_BuildFactory', 'xxx9999', 'x')",
         "attempt to use as integer a string value"},
        {"IssueBlueprintCommand(nil, 'uel0105', 1)", "attempt to use as string a nil value"},
        {"IssueBlueprintCommand('UNITCOMMAND_BuildFactory', {}, 1)",
         "attempt to use as string a table value"},
        {"IssueBlueprintCommand('UNITCOMMAND_BuildFactory', 'uel0105', 1, 0)",
         "attempt to use as boolean a number value"},
        {"IssueCommand()",
         "IssueCommand(command,[string],[clear])\n  expected between 1 and 3 args, but got 0"},
        {"IssueCommand('UNITCOMMAND_Stop', nil, true, 1)",
         "IssueCommand(command,[string],[clear])\n  expected between 1 and 3 args, but got 4"},
        {"IssueCommand(nil)", "attempt to use as string a nil value"},
        {"IssueCommand('UNITCOMMAND_Stop', nil, 0)", "attempt to use as boolean a number value"},
        {"IssueUnitCommand()", "IssueUnitCommand(unitList,command,[string],[clear])\n  expected "
                               "between 1 and 4 args, but got 0"},
        {"IssueUnitCommand('x', 'UNITCOMMAND_Stop')", "Unit list expected as first argument"},
        {"IssueUnitCommand({units[1], 7}, 'UNITCOMMAND_Stop')",
         "Expected a game object. (Did you call with '.' instead of ':'?)"},
        {"IssueUnitCommand(units, nil)", "attempt to use as string a nil value"},
        {"IssueUnitCommand(units, 'UNITCOMMAND_Stop', nil, 0)",
         "attempt to use as boolean a number value"},
    };
    for (const auto& [call, error] : refusals) {
        INFO(call);
        CHECK(w.error_of(call).ends_with(error));
    }
    CHECK(w.told().empty());

    REQUIRE(w.check("IssueCommand('UNITCOMMAND_Stop', nil, nil)"
                    " IssueCommand('UNITCOMMAND_Stop', nil, false)"
                    " IssueUnitCommand(units, 'UNITCOMMAND_Stop', nil, false)"
                    " IssueUnitCommand(units, 'UNITCOMMAND_BuildSiloNuke')"
                    " IssueUnitCommand({}, 'UNITCOMMAND_Stop')"
                    " IssueBlueprintCommand('UNITCOMMAND_BuildFactory', 'uel0105', 1, nil)"));
    CHECK(w.told() == "Stop::F1 Stop::F1 Stop::F1 BuildSiloNuke::F1! Stop::! "
                      "BuildFactory:uel0105:F1 ");
}

TEST_CASE("A command-mode special action goes to the selected units that have one, at the ground "
          "clicked",
          "[ui][command_issued][special-action]") {
    // Moho's DispatchOrderCommandMode: RULEUCC_SpecialAction issues
    // UNITCOMMAND_SpecialAction at the entity under the cursor, else at the
    // ground; the sim drops it for a unit without the cap
    IssueWorld w;
    const osc::sim::EntityId e = w.add_unit("uel0105", "ENGINEER", "E");
    w.input.set_selected({w.id, e});
    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = "RULEUCC_SpecialAction";
    CHECK_FALSE(w.input.click_in_command_mode(w.sim, mode, 40.0f, 60.0f, false));
    CHECK(w.sim.command_scheduler().pending().empty());

    static_cast<osc::sim::Unit*>(w.sim.entity_registry().find(w.id))
        ->add_command_cap("RULEUCC_SpecialAction");
    const auto issued = w.input.click_in_command_mode(w.sim, mode, 40.0f, 60.0f, false);
    REQUIRE(issued);
    CHECK(issued->type == "SpecialAction");
    CHECK(issued->units == std::vector<osc::sim::EntityId>{w.id});
    const auto pending = w.sim.command_scheduler().pending();
    REQUIRE(pending.size() == 1);
    CHECK(pending[0].command.type == osc::sim::CommandType::SpecialAction);
    CHECK(pending[0].command.target_id == osc::sim::EntityId{});
    CHECK(pending[0].command.target_pos.x == 40.0f);
    CHECK(pending[0].command.target_pos.z == 60.0f);
    CHECK(pending[0].unit_ids == std::vector<osc::sim::EntityId>{w.id});
    osc::lua::report_command_issued(w.ui.raw(), *issued);
    CHECK(w.check("assert(seen[1].CommandType == 'SpecialAction', seen[1].CommandType)"));
}

TEST_CASE("The Transport order given to air transports and land units is one AssistMove for both",
          "[ui][command_issued][assist-move]") {
    // Moho's SCommandModeData::HandleEvent, its RULEUCC_Transport arm on the
    // ground (0x00821014): the selection split into mobile air transports and
    // mobile land units (SplitSelectionForFerryCommand). With both halves,
    // they all get one UNITCOMMAND_AssistMove there; with either empty, the
    // order is an unload, as before.
    IssueWorld w;
    const osc::sim::EntityId transport = w.add_unit("uea0107", "TRANSPORTATION", "T");
    const osc::sim::EntityId tank = w.add_unit("uel0201", "LAND", "L");
    const osc::sim::EntityId bomber = w.add_unit("uea0103", "AIR", "B");
    const auto unit = [&](osc::sim::EntityId id) {
        return static_cast<osc::sim::Unit*>(w.sim.entity_registry().find(id));
    };
    unit(transport)->add_category("AIR");
    unit(transport)->add_command_cap("RULEUCC_Transport");
    for (const osc::sim::EntityId id : {transport, tank, bomber}) {
        unit(id)->add_category("MOBILE");
        unit(id)->set_motion_type(id == tank ? "RULEUMT_Land" : "RULEUMT_Air");
    }
    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = "RULEUCC_Transport";

    // Transports alone: an unload
    w.input.set_selected({transport});
    auto issued = w.input.click_in_command_mode(w.sim, mode, 40.0f, 60.0f, false);
    REQUIRE(issued);
    CHECK(issued->type == "TransportUnloadUnits");
    REQUIRE(w.sim.command_scheduler().pending().size() == 1);
    CHECK(w.sim.command_scheduler().pending()[0].command.type ==
          osc::sim::CommandType::TransportUnload);

    // Land units alone: none of them can unload
    w.input.set_selected({tank});
    CHECK_FALSE(w.input.click_in_command_mode(w.sim, mode, 40.0f, 60.0f, false));

    // Both: one AssistMove for the transport and the tank; the bomber is in
    // neither half
    w.input.set_selected({transport, tank, bomber});
    issued = w.input.click_in_command_mode(w.sim, mode, 40.0f, 60.0f, false);
    REQUIRE(issued);
    CHECK(issued->type == "AssistMove");
    std::vector<osc::sim::EntityId> both{transport, tank};
    std::sort(both.begin(), both.end());
    CHECK(issued->units == both);
    const auto pending = w.sim.command_scheduler().pending();
    REQUIRE(pending.size() == 2);
    CHECK(pending[1].command.type == osc::sim::CommandType::AssistMove);
    CHECK(pending[1].command.target_id == osc::sim::EntityId{});
    CHECK(pending[1].command.target_pos.x == 40.0f);
    CHECK(pending[1].command.target_pos.z == 60.0f);
    CHECK(pending[1].clear_existing);
    CHECK(pending[1].unit_ids == both);
    osc::lua::report_command_issued(w.ui.raw(), *issued);
    CHECK(w.check("assert(seen[1].CommandType == 'AssistMove', seen[1].CommandType)"));
}

TEST_CASE("The Transport order with cargo in the extra select list unloads that cargo, and moves "
          "it when it is all pods",
          "[ui][command_issued][extra-select]") {
    IssueWorld w;
    const osc::sim::EntityId transport = w.add_unit("uea0107", "TRANSPORTATION", "T");
    const osc::sim::EntityId first = w.add_unit("uel0201", "LAND", "A");
    const osc::sim::EntityId second = w.add_unit("uel0201", "LAND", "B");
    const auto unit = [&](osc::sim::EntityId id) {
        return static_cast<osc::sim::Unit*>(w.sim.entity_registry().find(id));
    };
    unit(transport)->add_category("AIR");
    unit(transport)->add_command_cap("RULEUCC_Transport");
    for (const osc::sim::EntityId id : {transport, first, second}) {
        unit(id)->set_motion_type(id == transport ? "RULEUMT_Air" : "RULEUMT_Land");
    }
    osc::lua::push_units_for_ui(w.ui.raw(), {first, second});
    lua_setglobal(w.ui.raw(), "cargo");
    w.input.set_selected({transport});
    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = "RULEUCC_Transport";

    REQUIRE(w.check("AddToSessionExtraSelectList(cargo[1])"));
    auto issued = w.input.click_in_command_mode(w.sim, mode, 40.0f, 60.0f, false);
    REQUIRE(issued);
    CHECK(issued->type == "TransportUnloadSpecificUnits");
    std::vector<osc::sim::EntityId> both{transport, first};
    std::sort(both.begin(), both.end());
    CHECK(issued->units == both);
    auto pending = w.sim.command_scheduler().pending();
    REQUIRE(pending.size() == 1);
    CHECK(osc::sim::moho_command_number(pending[0].command) == 25);
    CHECK(pending[0].command.unload_ids == std::vector<osc::sim::EntityId>{first});
    CHECK(pending[0].unit_ids == both);

    REQUIRE(w.check("RemoveFromSessionExtraSelectList(cargo[1])"));
    issued = w.input.click_in_command_mode(w.sim, mode, 40.0f, 60.0f, false);
    REQUIRE(issued);
    CHECK(issued->type == "TransportUnloadUnits");

    unit(second)->add_category("POD");
    REQUIRE(w.check("AddToSessionExtraSelectList(cargo[2])"));
    issued = w.input.click_in_command_mode(w.sim, mode, 40.0f, 60.0f, false);
    REQUIRE(issued);
    CHECK(issued->type == "Move");
    both = {transport, second};
    std::sort(both.begin(), both.end());
    CHECK(issued->units == both);
    pending = w.sim.command_scheduler().pending();
    REQUIRE(pending.size() == 3);
    CHECK(pending[2].command.type == osc::sim::CommandType::Move);

    REQUIRE(w.check("ClearSessionExtraSelectList()"));
    issued = w.input.click_in_command_mode(w.sim, mode, 40.0f, 60.0f, false);
    REQUIRE(issued);
    CHECK(issued->type == "TransportUnloadUnits");
}

TEST_CASE("The Transport and Ferry orders' transports are air transports that aren't air staging "
          "platforms",
          "[ui][command_issued][assist-move]") {
    IssueWorld w;
    const osc::sim::EntityId carrier = w.add_unit("uas0303", "TRANSPORTATION", "C");
    const osc::sim::EntityId tank = w.add_unit("uel0201", "LAND", "L");
    const auto unit = [&](osc::sim::EntityId id) {
        return static_cast<osc::sim::Unit*>(w.sim.entity_registry().find(id));
    };
    unit(carrier)->add_category("AIRSTAGINGPLATFORM");
    unit(carrier)->add_command_cap("RULEUCC_Transport");
    unit(carrier)->add_command_cap("RULEUCC_Ferry");
    unit(carrier)->set_motion_type("RULEUMT_Water");
    unit(tank)->set_motion_type("RULEUMT_Land");
    w.input.set_selected({carrier, tank});
    osc::renderer::CommandMode mode;
    mode.mode = "order";

    mode.name = "RULEUCC_Transport";
    auto issued = w.input.click_in_command_mode(w.sim, mode, 40.0f, 60.0f, false);
    REQUIRE(issued);
    CHECK(issued->type == "TransportUnloadUnits");
    CHECK(issued->units == std::vector<osc::sim::EntityId>{carrier});
    mode.name = "RULEUCC_Ferry";
    CHECK_FALSE(w.input.click_in_command_mode(w.sim, mode, 40.0f, 60.0f, false));

    unit(carrier)->add_category("AIR");
    mode.name = "RULEUCC_Ferry";
    CHECK_FALSE(w.input.click_in_command_mode(w.sim, mode, 40.0f, 60.0f, false));
    mode.name = "RULEUCC_Transport";
    issued = w.input.click_in_command_mode(w.sim, mode, 40.0f, 60.0f, false);
    REQUIRE(issued);
    CHECK(issued->type == "TransportUnloadUnits");
}
