#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "app/support.hpp"
#include "blueprints/blueprint_store.hpp"
#include "core/ui_registry_keys.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "lua/sim_sync.hpp"
#include "lua/user_bindings.hpp"
#include "renderer/input_handler.hpp"
#include "sim/manipulator.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "support/ui_world.hpp"

extern "C" {
#include <lua.h>
}

#include <array>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

using osc::test::ui_world::hold;
using osc::test::ui_world::UiWorld;

TEST_CASE("SelectUnits(nil) and SelectUnits({}) clear the selection", "[userunit][selection]") {
    UiWorld w;
    osc::lua::register_user_bindings(w.ui);
    osc::renderer::InputHandler input;
    lua_State* L = w.ui.raw();
    lua_pushstring(L, "__osc_input_handler");
    lua_pushlightuserdata(L, &input);
    lua_rawset(L, LUA_REGISTRYINDEX);

    for (const char* deselect : {"SelectUnits(nil)", "SelectUnits({})"}) {
        INFO(deselect);
        REQUIRE(w.ui.do_string("SelectUnits(units)").ok());
        REQUIRE(input.selected().size() == 1);
        (void)input.take_selection_event();
        REQUIRE(w.ui.do_string(deselect).ok());
        CHECK(input.selected().empty());
        CHECK(input.take_selection_event());
    }
}

TEST_CASE("SelectUnits takes a carried or attached unit as its holder only if that is a transport",
          "[userunit][selection]") {
    const std::string category = GENERATE(as<std::string>{}, "TRANSPORTATION", "CARRIER");
    const bool aboard = GENERATE(true, false);
    CAPTURE(category, aboard);
    UiWorld w;
    osc::lua::register_user_bindings(w.ui);
    osc::renderer::InputHandler input;
    lua_State* L = w.ui.raw();
    lua_pushstring(L, "__osc_input_handler");
    lua_pushlightuserdata(L, &input);
    lua_rawset(L, LUA_REGISTRYINDEX);
    auto transport = std::make_unique<osc::sim::Unit>();
    transport->set_army(0);
    transport->set_motion_type("RULEUMT_Air");
    transport->add_category("SELECTABLE");
    transport->add_category(category);
    const osc::sim::EntityId transport_id =
        w.sim.entity_registry().register_entity(std::move(transport));
    w.unit().set_motion_type("RULEUMT_Land");
    if (aboard) {
        w.unit().set_transport_id(transport_id);
    } else {
        w.unit().set_parent(transport_id, 0);
    }

    REQUIRE(w.ui.do_string("SelectUnits(units)").ok());
    CHECK(input.selected() == (category == "TRANSPORTATION"
                                   ? std::unordered_set<osc::sim::EntityId>{transport_id}
                                   : std::unordered_set<osc::sim::EntityId>{}));
}

TEST_CASE("UISelectionByCategory's idle filter skips attached and ordered units but not busy ones",
          "[userunit][selection]") {
    const std::string state = GENERATE(as<std::string>{}, "", "busy", "attached", "ordered");
    CAPTURE(state);
    UiWorld w;
    osc::lua::register_user_bindings(w.ui);
    osc::renderer::InputHandler input;
    lua_State* L = w.ui.raw();
    lua_pushstring(L, "__osc_input_handler");
    lua_pushlightuserdata(L, &input);
    lua_rawset(L, LUA_REGISTRYINDEX);
    REQUIRE(w.ui.do_string("return {BlueprintId = 'uea0001', Categories = {'ENGINEER'}}").ok());
    w.store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
    lua_pop(L, 1);
    osc::lua::register_category_bindings(w.ui);
    w.unit().add_category("ENGINEER");
    w.unit().add_category("POD");
    w.unit().set_motion_type("RULEUMT_Air");
    if (state == "busy") {
        w.unit().set_busy(true);
    } else if (state == "attached") {
        hold(w, "parent");
    } else if (state == "ordered") {
        osc::sim::UnitCommand move;
        move.type = osc::sim::CommandType::Move;
        move.target_pos = {20.0f, 0.0f, 20.0f};
        w.sim.schedule_command(0, {w.id}, move, true);
    }
    REQUIRE(osc::renderer::selectable(w.unit()));

    REQUIRE(w.ui.do_string("UISelectionByCategory('ENGINEER', false, false, false, true)").ok());
    CHECK(input.selected().contains(w.id) == (state.empty() || state == "busy"));
}

TEST_CASE("SelectUnits gives back the live units it was handed, but under FAF's exe",
          "[userunit][selection]") {
    const bool faf_exe = GENERATE(false, true);
    UiWorld w;
    w.sim.set_faf_exe(faf_exe);
    osc::lua::register_user_bindings(w.ui);
    osc::renderer::InputHandler input;
    lua_State* L = w.ui.raw();
    lua_pushstring(L, "__osc_input_handler");
    lua_pushlightuserdata(L, &input);
    lua_rawset(L, LUA_REGISTRYINDEX);
    auto unselectable = std::make_unique<osc::sim::Unit>();
    unselectable->set_army(0);
    const osc::sim::EntityId unselectable_id =
        w.sim.entity_registry().register_entity(std::move(unselectable));
    auto gone = std::make_unique<osc::sim::Unit>();
    gone->set_army(0);
    gone->add_category("SELECTABLE");
    osc::sim::Unit* gone_unit = gone.get();
    const osc::sim::EntityId gone_id = w.sim.entity_registry().register_entity(std::move(gone));
    osc::lua::push_units_for_ui(L, {w.id, gone_id, unselectable_id});
    lua_setglobal(L, "handed");
    w.sim.entity_registry().destroy(*gone_unit);
    w.sim.tick();

    REQUIRE(w.ui.do_string("given = SelectUnits(handed)").ok());
    CHECK(input.selected() == std::unordered_set<osc::sim::EntityId>{w.id});
    if (faf_exe) {
        CHECK(w.ui.do_string("assert(given == nil)").ok());
    } else {
        CHECK(w.ui.do_string("assert(table.getn(given) == 2)").ok());
        CHECK(w.ui.do_string("assert(given[1] == handed[1] and given[2] == handed[3])").ok());
    }
}

TEST_CASE("A dead unit's object doesn't select the unit that takes its Moho id",
          "[userunit][selection][ids]") {
    UiWorld w;
    osc::lua::register_user_bindings(w.ui);
    osc::renderer::InputHandler input;
    lua_State* L = w.ui.raw();
    lua_pushstring(L, "__osc_input_handler");
    lua_pushlightuserdata(L, &input);
    lua_rawset(L, LUA_REGISTRYINDEX);
    w.sim.entity_registry().destroy(w.unit());
    for (int i = 0; i < 100; ++i) {
        w.sim.tick();
    }
    auto next = std::make_unique<osc::sim::Unit>();
    next->set_army(0);
    next->add_category("SELECTABLE");
    const osc::sim::EntityId next_id = w.sim.entity_registry().register_entity(std::move(next));
    REQUIRE(next_id.moho() == w.id.moho());

    for (const char* select : {"SelectUnits(units)", "AddSelectUnits(units)"}) {
        INFO(select);
        REQUIRE(w.ui.do_string(select).ok());
        CHECK(input.selected().empty());
    }
}

TEST_CASE("A gone unit leaves the selection in its beat, before the UI's beat functions",
          "[userunit][selection][ids]") {
    UiWorld w;
    osc::lua::register_user_bindings(w.ui);
    osc::renderer::InputHandler input;
    lua_State* L = w.ui.raw();
    lua_pushstring(L, "__osc_input_handler");
    lua_pushlightuserdata(L, &input);
    lua_rawset(L, LUA_REGISTRYINDEX);
    lua_pushstring(L, osc::core::kWorldUiActiveKey);
    lua_pushboolean(L, 1);
    lua_rawset(L, LUA_REGISTRYINDEX);
    REQUIRE(w.ui.do_string(R"(
        __modules = __modules or {}
        __modules['/lua/ui/game/gamemain.lua'] = {
            OnSelectionChanged = function(old, new)
                table.insert(calls, 'selection ' .. table.getn(new))
            end,
            OnBeat = function() table.insert(calls, 'beat') end,
        }
        calls = {}
    )")
                .ok());
    std::unordered_set<osc::sim::EntityId> prev;
    std::vector<std::pair<osc::sim::EntityId, osc::u32>> prev_upgrades;
    const auto refresh = [&] { osc::app::refresh_selection(L, input, w.sim, prev, prev_upgrades); };
    input.set_selected({w.id});
    osc::app::dispatch_selection_change(L, prev, prev_upgrades, w.sim, input.selected(),
                                        input.take_selection_event());
    w.sim.entity_registry().destroy(w.unit());
    w.sim.tick();
    REQUIRE(w.ui.do_string("calls = {}").ok());

    osc::lua::SyncQueue sync;
    osc::app::world_beat(nullptr, &w.sim, L, sync, refresh);
    CHECK(input.selected().empty());
    auto r = w.ui.do_string(R"(
        assert(table.concat(calls, ', ') == 'selection 0, beat', table.concat(calls, ', '))
    )");
    INFO((r.ok() ? std::string() : r.error().message));
    CHECK(r.ok());
}

TEST_CASE("A selected unit that boards leaves the selection", "[selection]") {
    UiWorld w;
    osc::renderer::InputHandler input;
    w.unit().set_motion_type("RULEUMT_Land");
    input.set_selected({w.id});
    input.prune_selection(w.sim.entity_registry());
    REQUIRE(input.selected().size() == 1);
    w.unit().set_transport_id(osc::sim::EntityId::of(7, 1));
    input.prune_selection(w.sim.entity_registry());
    CHECK(input.selected().empty());
}

TEST_CASE("A selected unit's RequestRefreshUI reports the selection again", "[selection]") {
    UiWorld w;
    osc::renderer::InputHandler input;
    osc::lua::register_moho_bindings(w.sim_lua, w.sim);
    lua_State* S = w.sim_lua.raw();
    lua_newtable(S);
    lua_pushstring(S, "_c_object");
    lua_pushlightuserdata(S, &w.unit());
    lua_rawset(S, -3);
    lua_setglobal(S, "unit");
    input.set_selected({w.id});
    input.prune_selection(w.sim.entity_registry());
    REQUIRE(input.take_selection_event());
    input.prune_selection(w.sim.entity_registry());
    REQUIRE_FALSE(input.take_selection_event());

    REQUIRE(w.sim_lua.do_string("moho.entity_methods.RequestRefreshUI(unit)").ok());
    input.prune_selection(w.sim.entity_registry());
    CHECK(input.take_selection_event());
    CHECK(input.selected() == std::unordered_set<osc::sim::EntityId>{w.id});
    input.prune_selection(w.sim.entity_registry());
    CHECK_FALSE(input.take_selection_event());
}

TEST_CASE("A selected unit's caps, restrictions and upgrade report the selection again",
          "[selection]") {
    UiWorld w;
    osc::renderer::InputHandler input;
    osc::lua::register_moho_bindings(w.sim_lua, w.sim);
    osc::lua::register_sim_bindings(w.sim_lua, w.sim);
    auto from = std::make_unique<osc::sim::Unit>();
    from->set_army(0);
    const osc::sim::EntityId from_id = w.sim.entity_registry().register_entity(std::move(from));
    lua_State* S = w.sim_lua.raw();
    for (const auto& [name, id] : {std::pair{"unit", w.id}, std::pair{"from", from_id}}) {
        lua_newtable(S);
        lua_pushstring(S, "_c_object");
        lua_pushlightuserdata(S, w.sim.entity_registry().find(id));
        lua_rawset(S, -3);
        lua_setglobal(S, name);
    }
    input.set_selected({w.id});
    input.prune_selection(w.sim.entity_registry());
    REQUIRE(input.take_selection_event());

    for (const char* trigger : {
             "M.AddBuildRestriction(unit, 'TECH1')",
             "M.RemoveBuildRestriction(unit, 'TECH1')",
             "M.RestoreBuildRestrictions(unit)",
             "M.AddCommandCap(unit, 'RULEUCC_Move')",
             "M.RemoveCommandCap(unit, 'RULEUCC_Move')",
             "M.RestoreCommandCaps(unit)",
             "M.AddToggleCap(unit, 'RULEUTC_ShieldToggle')",
             "M.RemoveToggleCap(unit, 'RULEUTC_ShieldToggle')",
             "M.RestoreToggleCaps(unit)",
             "NotifyUpgrade(from, unit)",
         }) {
        INFO(trigger);
        input.prune_selection(w.sim.entity_registry());
        REQUIRE_FALSE(input.take_selection_event());
        REQUIRE(w.sim_lua.do_string(std::string("local M = moho.unit_methods ") + trigger).ok());
        input.prune_selection(w.sim.entity_registry());
        CHECK(input.take_selection_event());
    }
}

TEST_CASE("RestoreToggleCaps returns a unit to the toggles it started with", "[selection]") {
    UiWorld w;
    osc::lua::register_moho_bindings(w.sim_lua, w.sim);
    w.unit().add_toggle_cap("RULEUTC_ShieldToggle");
    w.unit().snapshot_toggle_caps();
    lua_State* S = w.sim_lua.raw();
    lua_newtable(S);
    lua_pushstring(S, "_c_object");
    lua_pushlightuserdata(S, &w.unit());
    lua_rawset(S, -3);
    lua_setglobal(S, "unit");
    REQUIRE(w.sim_lua
                .do_string("local M = moho.unit_methods\n"
                           "M.RemoveToggleCap(unit, 'RULEUTC_ShieldToggle')\n"
                           "M.AddToggleCap(unit, 'RULEUTC_CloakToggle')\n"
                           "M.RestoreToggleCaps(unit)")
                .ok());
    CHECK(w.unit().has_toggle_cap("RULEUTC_ShieldToggle"));
    CHECK_FALSE(w.unit().has_toggle_cap("RULEUTC_CloakToggle"));
}

TEST_CASE("A selected unit's settings, Stop and its army's build restrictions report the "
          "selection again",
          "[selection]") {
    osc::lua::LuaState lua;
    osc::blueprints::BlueprintStore store{lua.raw()};
    osc::sim::SimState sim{lua.raw(), &store};
    osc::lua::register_moho_bindings(lua, sim);
    osc::lua::register_sim_bindings(lua, sim);
    sim.add_army("ARMY_1", "ARMY_1");
    sim.add_army("ARMY_2", "ARMY_2");
    lua_State* S = lua.raw();
    std::array<osc::sim::EntityId, 2> ids{};
    for (const auto& [name, army] : {std::pair{"unit", 0}, std::pair{"enemy", 1}}) {
        auto u = std::make_unique<osc::sim::Unit>();
        u->set_army(army);
        u->add_command_cap("RULEUCC_Pause");
        u->add_toggle_cap("RULEUTC_ShieldToggle");
        const osc::sim::EntityId id = sim.entity_registry().register_entity(std::move(u));
        ids[static_cast<size_t>(army)] = id;
        lua_newtable(S);
        lua_pushstring(S, "_c_object");
        lua_pushlightuserdata(S, sim.entity_registry().find(id));
        lua_rawset(S, -3);
        lua_setglobal(S, name);
    }
    osc::renderer::InputHandler mine;
    osc::renderer::InputHandler theirs;
    mine.set_selected({ids[0]});
    theirs.set_selected({ids[1]});
    for (auto* input : {&mine, &theirs}) {
        input->prune_selection(sim.entity_registry());
        REQUIRE(input->take_selection_event());
    }

    for (const char* trigger : {
             "M.SetPaused(unit, true)",
             "M.SetRepeatQueue(unit, true)",
             "M.SetFireState(unit, 1)",
             "M.SetScriptBit(unit, 'RULEUTC_ShieldToggle', true)",
             "M.ToggleScriptBit(unit, 'RULEUTC_ShieldToggle')",
             "AddBuildRestriction(1, 'TECH1')",
             "RemoveBuildRestriction(1, 'TECH1')",
         }) {
        INFO(trigger);
        mine.prune_selection(sim.entity_registry());
        REQUIRE_FALSE(mine.take_selection_event());
        REQUIRE(lua.do_string(std::string("local M = moho.unit_methods ") + trigger).ok());
        mine.prune_selection(sim.entity_registry());
        CHECK(mine.take_selection_event());
        theirs.prune_selection(sim.entity_registry());
        CHECK_FALSE(theirs.take_selection_event());
    }
    // A script Stop waits in the queue; the player's Stop clears it and
    // reports the selected unit's changed orders immediately.
    REQUIRE(lua.do_string("IssueStop({unit})").ok());
    auto* selected = static_cast<osc::sim::Unit*>(sim.entity_registry().find(ids[0]));
    REQUIRE(selected->command_queue().size() == 1);
    mine.prune_selection(sim.entity_registry());
    CHECK_FALSE(mine.take_selection_event());
    osc::sim::UnitCommand stop;
    stop.type = osc::sim::CommandType::Stop;
    sim.route_command({ids[0]}, stop, true);
    CHECK(selected->command_queue().empty());
    mine.prune_selection(sim.entity_registry());
    CHECK(mine.take_selection_event());
    theirs.prune_selection(sim.entity_registry());
    CHECK_FALSE(theirs.take_selection_event());
}

TEST_CASE("A selected unit's head order of a refreshing type, taken off, reports the selection "
          "again",
          "[selection]") {
    using osc::sim::CommandType;
    UiWorld w;
    osc::renderer::InputHandler input;
    input.set_selected({w.id});
    input.prune_selection(w.sim.entity_registry());
    REQUIRE(input.take_selection_event());
    osc::u32 next_id = 1;
    for (const auto& [type, refreshes] : {
             std::pair{CommandType::BuildFactory, true},
             std::pair{CommandType::Reclaim, true},
             std::pair{CommandType::Repair, true},
             std::pair{CommandType::Capture, true},
             std::pair{CommandType::TransportLoad, true},
             std::pair{CommandType::TransportUnload, true},
             std::pair{CommandType::WaitForFerry, true},
             std::pair{CommandType::Upgrade, true},
             std::pair{CommandType::Dock, true},
             std::pair{CommandType::Move, false},
             std::pair{CommandType::BuildMobile, false},
             std::pair{CommandType::Attack, false},
         }) {
        INFO(static_cast<int>(type));
        osc::sim::UnitCommand head;
        head.type = type;
        head.command_id = next_id++;
        osc::sim::UnitCommand next;
        next.type = CommandType::Move;
        next.command_id = next_id++;
        w.unit().push_command(head, true);
        w.unit().push_command(next, false);
        w.unit().note_queue_head();
        input.prune_selection(w.sim.entity_registry());
        REQUIRE_FALSE(input.take_selection_event());
        osc::sim::SimContext ctx = w.sim.sim_context();
        w.unit().remove_command(head.command_id, ctx);
        w.unit().note_queue_head();
        input.prune_selection(w.sim.entity_registry());
        CHECK(input.take_selection_event() == refreshes);
        w.unit().clear_commands();
        w.unit().note_queue_head();
        input.prune_selection(w.sim.entity_registry());
        input.take_selection_event();
    }
}

TEST_CASE("A repair given and finished in one tick reports the selection again", "[selection]") {
    UiWorld w;
    osc::renderer::InputHandler input;
    input.set_selected({w.id});
    osc::sim::UnitCommand repair;
    repair.type = osc::sim::CommandType::Repair;
    repair.command_id = 1;
    repair.target_id = osc::sim::EntityId::of(9999, 1);
    w.unit().push_command(repair, true);
    input.prune_selection(w.sim.entity_registry());
    REQUIRE(input.take_selection_event());
    w.sim.tick();
    REQUIRE(w.unit().command_queue().empty());
    input.prune_selection(w.sim.entity_registry());
    CHECK(input.take_selection_event());
}

TEST_CASE("A dying unit leaves the selection and can't be selected or hovered", "[selection]") {
    UiWorld w;
    osc::renderer::InputHandler input;
    w.unit().set_motion_type("RULEUMT_Land");
    input.set_selected({w.id});
    input.prune_selection(w.sim.entity_registry());
    REQUIRE(input.selected().size() == 1);
    REQUIRE(input.unit_under(w.sim, 0.0f, 0.0f) == w.id);
    w.unit().begin_dying();
    input.prune_selection(w.sim.entity_registry());
    CHECK(input.selected().empty());
    CHECK_FALSE(osc::renderer::selectable(w.unit()));
    CHECK_FALSE(input.unit_under(w.sim, 0.0f, 0.0f));
}
