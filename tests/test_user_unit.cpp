// The UI state's units (Moho's UserUnit, M191 step 3): what a UI script
// changes on a unit reaches the sim as a command, so every lockstep peer and
// a replay see it at the same tick. It never changes the live sim.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "app/support.hpp"
#include "blueprints/blueprint_store.hpp"
#include "core/ui_registry_keys.hpp"
#include "lua/factory_queue.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "lua/sim_sync.hpp"
#include "lua/user_bindings.hpp"
#include "map/heightmap.hpp"
#include "renderer/camera.hpp"
#include "renderer/frustum.hpp"
#include "renderer/input_handler.hpp"
#include "sim/army_brain.hpp"
#include "sim/bone_data.hpp"
#include "sim/economy_event.hpp"
#include "sim/manipulator.hpp"
#include "sim/pose.hpp"
#include "sim/projectile.hpp"
#include "sim/prop.hpp"
#include "sim/saved_game.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"
#include "sim/world_snapshot.hpp"
#include "support/requested.hpp"
#include "ui/ui_control.hpp"

extern "C" {
#include <lua.h>
}

#include <array>
#include <cmath>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

using osc::test::Cost;

namespace {

/// A sim with one unit, and a UI Lua state bound to it with its callback
/// queue, as the game sets them up.
struct UiWorld {
    osc::lua::LuaState sim_lua;
    osc::sim::SimState sim{sim_lua.raw(), nullptr};
    osc::lua::LuaState ui;
    osc::blueprints::BlueprintStore store{ui.raw()};
    osc::sim::SimCallbackQueue queue;
    osc::sim::EntityId id{};

    UiWorld() {
        auto unit = std::make_unique<osc::sim::Unit>();
        unit->set_army(0);
        unit->set_blueprint_id("uel0001");
        unit->add_category("SELECTABLE");
        id = sim.entity_registry().register_entity(std::move(unit));
        osc::lua::register_moho_bindings(ui, sim);
        lua_State* L = ui.raw();
        // A UEF commander's blueprint, which the UI reads the unit's
        // categories from.
        ui.set_blueprint_store(&store);
        REQUIRE(ui.do_string("return {BlueprintId = 'uel0001', "
                             "CategoriesHash = {COMMAND = true, UEF = true}}")
                    .ok());
        store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
        lua_pop(L, 1);
        lua_pushstring(L, "__osc_sim_callback_queue");
        lua_pushlightuserdata(L, &queue);
        lua_rawset(L, LUA_REGISTRYINDEX);
        // The unit as the UI holds it (GetSelectedUnits and the like).
        osc::lua::push_units_for_ui(L, {id});
        lua_setglobal(L, "units");
    }

    osc::sim::Unit& unit() { return *static_cast<osc::sim::Unit*>(sim.entity_registry().find(id)); }
};

std::string text_arg(const osc::sim::SimCallbackEntry& cb, const char* key) {
    const auto it = cb.args.find(key);
    return it != cb.args.end() && std::holds_alternative<std::string>(it->second)
               ? std::get<std::string>(it->second)
               : std::string();
}

void sim_run(UiWorld& w, const std::string& code) {
    auto result = w.sim_lua.do_string(code);
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
}

void ask(UiWorld& w, const std::string& setter, double per_second) {
    lua_State* L = w.sim_lua.raw();
    lua_pushnumber(L, per_second);
    lua_setglobal(L, "rate");
    sim_run(w, "moho.unit_methods." + setter + "(units[1], rate)");
}

void switch_consumption(UiWorld& w, bool on) {
    sim_run(w, std::string("moho.unit_methods.SetConsumptionActive(units[1], ") +
                   (on ? "true)" : "false)"));
}

/// On FAF's exe, so that fractions show.
struct EconWorld : UiWorld {
    EconWorld() {
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_faf_exe(true);
        osc::lua::register_sim_bindings(sim_lua, sim);
        osc::lua::register_moho_bindings(sim_lua, sim);
        bind_units();
    }

    void bind_units() {
        osc::lua::push_units_for_ui(sim_lua.raw(), {id});
        lua_setglobal(sim_lua.raw(), "units");
        lua_settop(sim_lua.raw(), 0); // a save needs the sim's Lua thread at rest
    }

    Cost requested() { return osc::test::requested(sim, id); }

    void restore(EconWorld& saved) {
        const auto save = osc::sim::save_game(saved.sim, "requested");
        REQUIRE_FALSE(save.snapshot.empty());
        const std::string error = osc::sim::load_snapshot(sim, save.snapshot);
        INFO(error);
        REQUIRE(error.empty());
        bind_units();
    }
};

/// A second's rate as Moho reports it: a float tick's worth, ten times over.
float shown(double per_second) {
    return static_cast<float>(per_second) * 0.1f * 10.0f;
}

} // namespace

TEST_CASE("A unit's requested is the consumption its script last switched on",
          "[userunit][economy]") {
    EconWorld w;
    ask(w, "SetConsumptionPerSecondMass", 0.96);
    ask(w, "SetConsumptionPerSecondEnergy", 1.44);
    CHECK(w.requested() == Cost{0.0f, 0.0f});
    switch_consumption(w, true);
    CHECK(w.requested() == Cost{shown(0.96), shown(1.44)});
    ask(w, "SetConsumptionPerSecondEnergy", 30.75);
    CHECK(w.requested() == Cost{shown(0.96), shown(30.75)});

    w.unit().economy().consumption_mass = 50.0;
    CHECK(w.requested() == Cost{shown(0.96), shown(30.75)});
    switch_consumption(w, true);
    CHECK(w.requested() == Cost{shown(0.96), shown(30.75)});

    switch_consumption(w, false);
    ask(w, "SetConsumptionPerSecondMass", 5.0);
    CHECK(w.requested() == Cost{0.0f, 0.0f});
    switch_consumption(w, true);
    CHECK(w.requested() == Cost{shown(5.0), shown(30.75)});
}

TEST_CASE("An economy event's tick shows as requested until the event ends or goes",
          "[userunit][economy][economy_event]") {
    EconWorld w;
    w.sim.get_army(0)->set_extra_storage(1000.0, 1000.0);
    w.sim.get_army(0)->set_stored_resources(1000.0, 1000.0);
    sim_run(w, "drain = CreateEconomyEvent(units[1], 35, 5, 0.3)");
    CHECK(w.requested() == Cost{0.0f, 0.0f});
    const float third = 1.0f / 3.0f;
    const Cost tick{5.0f * third * 10.0f, 35.0f * third * 10.0f};
    for (int i = 0; i < 3; ++i) {
        w.sim.tick();
        CHECK(w.requested() == tick);
    }
    CHECK(w.sim.economy_events().count() == 0);
    w.sim.tick();
    CHECK(w.requested() == Cost{0.0f, 0.0f});

    sim_run(w, "drain = CreateEconomyEvent(units[1], 100, 10, 10)");
    w.sim.tick();
    CHECK(w.requested() == Cost{10.0f * 0.01f * 10.0f, 100.0f * 0.01f * 10.0f});
    sim_run(w, "RemoveEconomyEvent(units[1], drain)");
    CHECK(w.requested() == Cost{0.0f, 0.0f});
    w.sim.tick();
    CHECK(w.requested() == Cost{0.0f, 0.0f});
}

TEST_CASE("A unit's requested and its script's consumption survive a saved game",
          "[userunit][economy][snapshot]") {
    EconWorld a;
    ask(a, "SetConsumptionPerSecondMass", 0.96);
    ask(a, "SetConsumptionPerSecondEnergy", 1.44);
    switch_consumption(a, true);
    a.unit().economy().consumption_mass = 50.0;

    EconWorld b;
    b.restore(a);
    CHECK(b.requested() == Cost{shown(0.96), shown(1.44)});
    ask(b, "SetConsumptionPerSecondEnergy", 30.75);
    CHECK(b.requested() == Cost{shown(0.96), shown(30.75)});
}

TEST_CASE("An economy event that ended as the game was saved shows nothing requested a tick on",
          "[userunit][economy][economy_event][snapshot]") {
    EconWorld a;
    a.sim.get_army(0)->set_extra_storage(1000.0, 1000.0);
    a.sim.get_army(0)->set_stored_resources(1000.0, 1000.0);
    sim_run(a, "CreateEconomyEvent(units[1], 35, 5, 0.1)");
    a.sim.tick();
    REQUIRE(a.sim.economy_events().count() == 0);
    const Cost tick{5.0f * 10.0f, 35.0f * 10.0f};
    CHECK(a.requested() == tick);

    EconWorld b;
    b.restore(a);
    CHECK(b.requested() == tick);
    b.sim.tick();
    CHECK(b.requested() == Cost{0.0f, 0.0f});
}

TEST_CASE("A UI script's SetCustomName reaches the sim as a command", "[userunit]") {
    // The rename dialog and gamemain's naming of the commander: Moho sends
    // ProcessInfoPair(id, "CustomName", name).
    UiWorld w;
    REQUIRE(w.ui.do_string("units[1]:SetCustomName('Fred')").ok());
    CHECK(w.unit().custom_name().empty()); // the live sim is untouched

    auto pending = w.queue.drain();
    REQUIRE(pending.size() == 1);
    CHECK(pending[0].func_name == osc::sim::kProcessInfoCallback);
    CHECK(text_arg(pending[0], "Action") == "CustomName");
    CHECK(text_arg(pending[0], "Value") == "Fred");
    CHECK(pending[0].unit_ids == std::vector<osc::sim::EntityId>{w.id});

    // Into the command stream, as the game loop submits it; it names the
    // unit at the tick.
    for (auto& cb : pending) w.sim.submit_callback(std::move(cb));
    w.sim.tick();
    CHECK(w.unit().custom_name() == "Fred");
}

TEST_CASE("A sim script's SetCustomName names the unit at once", "[userunit]") {
    // The sim's own scripts (a scenario naming a unit) run in the tick: no
    // command, and no callback queue in their state.
    osc::lua::LuaState sim_lua;
    osc::sim::SimState sim(sim_lua.raw(), nullptr);
    osc::lua::register_moho_bindings(sim_lua, sim);
    auto unit = std::make_unique<osc::sim::Unit>();
    const osc::sim::EntityId id = sim.entity_registry().register_entity(std::move(unit));
    lua_State* L = sim_lua.raw();
    osc::lua::push_units_for_ui(L, {id});
    lua_setglobal(L, "units");
    REQUIRE(sim_lua.do_string("moho.entity_methods.SetCustomName(units[1], 'Fred')").ok());
    CHECK(static_cast<osc::sim::Unit*>(sim.entity_registry().find(id))->custom_name() == "Fred");
}

TEST_CASE("A UI script's IsInCategory takes a category's name", "[userunit]") {
    // UserUnit:IsInCategory(category) takes a name: retail's UI passes
    // 'COMMAND' (gamemain's OnFirstUpdate, before it names the commander),
    // 'FACTORY', 'STRUCTURE' and the faction's name (the construction panel).
    UiWorld w; // a UEF commander's blueprint
    REQUIRE(w.ui.do_string(R"(
        is_command = units[1]:IsInCategory('COMMAND')
        is_uef = units[1]:IsInCategory('UEF')
        is_factory = units[1]:IsInCategory('FACTORY')
    )")
                .ok());
    lua_State* L = w.ui.raw();
    const auto global = [&](const char* name) {
        lua_pushstring(L, name);
        lua_rawget(L, LUA_GLOBALSINDEX);
        const bool v = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        return v;
    };
    CHECK(global("is_command"));
    CHECK(global("is_uef"));
    CHECK_FALSE(global("is_factory"));
}

TEST_CASE("A UI script sees a unit as the last tick left it", "[userunit]") {
    // UserUnit reads the tick's snapshot, not the live unit: a change the sim
    // makes shows once its tick is over, as Moho's user side sees it.
    UiWorld w;
    w.unit().set_max_health(100);
    w.unit().set_health(80);
    w.sim.tick();
    lua_State* L = w.ui.raw();
    const auto number = [&](const char* code) {
        REQUIRE(w.ui.do_string(code).ok());
        const double v = lua_tonumber(L, -1);
        lua_pop(L, 1);
        return v;
    };
    CHECK(number("return units[1]:GetHealth()") == 80.0);

    // Changed between ticks: the UI still sees the tick's 80.
    w.unit().set_health(30);
    CHECK(number("return units[1]:GetHealth()") == 80.0);
    CHECK(number("return units[1]:GetMaxHealth()") == 100.0);

    // A tick on, it sees 30.
    w.sim.tick();
    CHECK(number("return units[1]:GetHealth()") == 30.0);

    // Gone from the sim, the unit is dead to the UI after its tick.
    w.sim.entity_registry().unregister_entity(w.id);
    CHECK(number("return units[1]:IsDead() and 1 or 0") == 0.0);
    w.sim.tick();
    CHECK(number("return units[1]:IsDead() and 1 or 0") == 1.0);
    CHECK(number("return units[1]:GetHealth()") == 0.0);
}

TEST_CASE("A gone unit's UI object is dead, and GetEntityId on it raises", "[userunit][ids]") {
    UiWorld w;
    osc::lua::register_user_bindings(w.ui);
    w.sim.tick();
    REQUIRE(w.ui.do_string("id = units[1]:GetEntityId()").ok());
    w.sim.entity_registry().destroy(w.unit());
    w.sim.tick();
    auto r = w.ui.do_string(R"(
        local ok, err = pcall(units[1].GetEntityId, units[1])
        assert(not ok and string.find(err, 'Game object has been destroyed', 1, true),
               tostring(err))
        assert(units[1]:IsDead() and IsDestroyed(units[1]))
    )");
    INFO((r.ok() ? std::string() : r.error().message));
    CHECK(r.ok());
}

TEST_CASE("A UI unit has UserUnit's methods, not the sim's", "[userunit]") {
    // The sim's Unit methods change the unit (Kill, SetHealth, Destroy...);
    // the UI's reach it only through commands, as Moho's UserUnit does.
    UiWorld w;
    REQUIRE(w.ui.do_string(R"(
        local u = units[1]
        sim_methods = (u.Kill or u.SetHealth or u.Destroy or u.SetCustomName == nil) and 1 or 0
        user_methods = (u.GetHealth and u.IsIdle and u.ProcessInfo and u.GetSelectionSets) and 1 or 0
    )")
                .ok());
    lua_State* L = w.ui.raw();
    lua_getglobal(L, "sim_methods");
    CHECK(lua_tonumber(L, -1) == 0.0);
    lua_getglobal(L, "user_methods");
    CHECK(lua_tonumber(L, -1) == 1.0);
    lua_pop(L, 2);
}

TEST_CASE("A drawn game's UI reads the renderer's capture of the tick", "[userunit]") {
    // The renderer captures every tick; the UI's unit objects read that
    // capture rather than make their own when it is the sim's current tick.
    UiWorld w;
    w.unit().set_max_health(100);
    w.unit().set_health(80);
    osc::sim::WorldHistory history;
    history.capture(w.sim);
    osc::lua::set_ui_world_source(w.ui.raw(), &history);
    lua_State* L = w.ui.raw();
    const auto health = [&] {
        REQUIRE(w.ui.do_string("return units[1]:GetHealth()").ok());
        const double v = lua_tonumber(L, -1);
        lua_pop(L, 1);
        return v;
    };
    CHECK(health() == 80.0);
    // Captured again at the same tick: the UI reads the new capture, where a
    // copy of its own would still say 80.
    w.unit().set_health(30);
    history.capture(w.sim);
    CHECK(health() == 30.0);
    osc::lua::set_ui_world_source(w.ui.raw(), nullptr);
}

TEST_CASE("GetCommandQueue holds the orders given and not yet run", "[userunit]") {
    UiWorld w;
    lua_State* L = w.ui.raw();
    const auto queued = [&] {
        REQUIRE(w.ui.do_string("return table.getn(units[1]:GetCommandQueue())").ok());
        const double n = lua_tonumber(L, -1);
        lua_pop(L, 1);
        return n;
    };
    osc::sim::UnitCommand move;
    move.type = osc::sim::CommandType::Move;
    move.target_pos = {20.0f, 0.0f, 20.0f};
    CHECK(queued() == 0.0);
    w.sim.schedule_command(0, {w.id}, move, true);
    CHECK(queued() == 1.0);

    osc::sim::WorldHistory history;
    history.capture(w.sim);
    osc::lua::set_ui_world_source(L, &history);
    w.sim.schedule_command(0, {w.id}, move, false);
    CHECK(queued() == 2.0);
    CHECK(w.unit().command_queue().empty());
    osc::lua::set_ui_world_source(L, nullptr);
}

TEST_CASE("GetCommandQueue names each order as Moho's number for it", "[userunit]") {
    using Type = osc::sim::CommandType;
    UiWorld w;
    std::string wanted;
    const auto queue = [&](Type type, const char* row, bool formed = false) {
        osc::sim::UnitCommand c;
        c.type = type;
        c.formed = formed;
        c.command_id = static_cast<osc::u32>(w.unit().command_queue().size()) + 1;
        if (type == Type::TransportUnload && std::string_view(row).ends_with("SpecificUnits")) {
            c.unload_ids = {w.id};
        }
        w.unit().push_command(c, false);
        wanted += std::string(row) + "\n";
    };
    queue(Type::Stop, "1 Stop");
    queue(Type::Move, "2 Move");
    queue(Type::Dive, "3 Dive");
    queue(Type::Move, "4 FormMove", true);
    queue(Type::SiloBuildTactical, "5 BuildSiloTactical");
    queue(Type::SiloBuildNuke, "6 BuildSiloNuke");
    queue(Type::BuildFactory, "7 BuildFactory");
    queue(Type::BuildMobile, "8 BuildMobile");
    queue(Type::Attack, "10 Attack");
    queue(Type::Attack, "11 FormAttack", true);
    queue(Type::Nuke, "12 Nuke");
    queue(Type::Tactical, "13 Tactical");
    queue(Type::Teleport, "14 Teleport");
    queue(Type::Guard, "15 Guard");
    queue(Type::Patrol, "16 Patrol");
    queue(Type::Ferry, "17 Ferry");
    queue(Type::Patrol, "18 FormPatrol", true);
    queue(Type::Reclaim, "19 Reclaim");
    queue(Type::Repair, "20 Repair");
    queue(Type::Capture, "21 Capture");
    queue(Type::TransportLoad, "22 TransportLoadUnits");
    queue(Type::WaitForFerry, "22 TransportLoadUnits");
    queue(Type::TransportReverseLoad, "23 TransportReverseLoadUnits");
    queue(Type::TransportUnload, "24 TransportUnloadUnits");
    queue(Type::TransportUnload, "25 TransportUnloadSpecificUnits");
    queue(Type::Upgrade, "27 Upgrade");
    queue(Type::Script, "28 Script");
    queue(Type::Enhance, "28 Script");
    queue(Type::DestroySelf, "31 DestroySelf");
    queue(Type::Sacrifice, "32 Sacrifice");
    queue(Type::Pause, "33 Pause");
    queue(Type::Overcharge, "34 OverCharge");
    queue(Type::AggressiveMove, "35 AggressiveMove");
    queue(Type::AggressiveMove, "36 FormAggressiveMove", true);
    queue(Type::AssistMove, "37 AssistMove");
    queue(Type::SpecialAction, "38 SpecialAction");
    queue(Type::Dock, "39 Dock");
    auto result = w.ui.do_string(R"(
        local text = ''
        for _, c in units[1]:GetCommandQueue() do
            text = text .. c.commandType .. ' ' .. c.type .. '\n'
        end
        return text
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    CHECK(std::string(lua_tostring(w.ui.raw(), -1)) == wanted);
}

TEST_CASE("GetIdleEngineers counts the orders given and not yet run", "[userunit]") {
    UiWorld w;
    osc::ui::UIControlRegistry registry;
    osc::lua::register_ui_bindings(w.ui, registry);
    w.unit().add_category("ENGINEER");
    const auto idle = [&] {
        auto result =
            w.ui.do_string("local e = GetIdleEngineers() return e and table.getn(e) or 0");
        INFO((result.ok() ? std::string() : result.error().message));
        REQUIRE(result.ok());
        const double n = lua_tonumber(w.ui.raw(), -1);
        lua_pop(w.ui.raw(), 1);
        return n;
    };
    CHECK(idle() == 1.0);
    osc::sim::UnitCommand move;
    move.type = osc::sim::CommandType::Move;
    move.target_pos = {20.0f, 0.0f, 20.0f};
    w.sim.schedule_command(0, {w.id}, move, true);
    CHECK(idle() == 0.0);

    w.unit().push_command(move, true);
    osc::sim::UnitCommand stop;
    stop.type = osc::sim::CommandType::Stop;
    w.sim.schedule_command(0, {w.id}, stop, true);
    CHECK(idle() == 1.0);
}

TEST_CASE("GetIdleEngineers leaves out commanders, scouts and untargetable units", "[userunit]") {
    const std::string category =
        GENERATE(as<std::string>{}, "", "COMMAND", "SCOUT", "UNTARGETABLE");
    CAPTURE(category);
    UiWorld w;
    osc::ui::UIControlRegistry registry;
    osc::lua::register_ui_bindings(w.ui, registry);
    w.unit().add_category("ENGINEER");
    if (!category.empty()) {
        w.unit().add_category(category);
    }
    auto result = w.ui.do_string("local e = GetIdleEngineers() return e and table.getn(e) or 0");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    CHECK(lua_tonumber(w.ui.raw(), -1) == (category.empty() ? 1.0 : 0.0));
}

TEST_CASE("GetIdleFactories holds the factories that are structures", "[userunit]") {
    const bool structure = GENERATE(false, true);
    CAPTURE(structure);
    UiWorld w;
    osc::ui::UIControlRegistry registry;
    osc::lua::register_ui_bindings(w.ui, registry);
    w.unit().add_category("FACTORY");
    if (structure) {
        w.unit().add_category("STRUCTURE");
    }
    auto result = w.ui.do_string("local f = GetIdleFactories() return f and table.getn(f) or 0");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    CHECK(lua_tonumber(w.ui.raw(), -1) == (structure ? 1.0 : 0.0));
}

namespace {

void hold(UiWorld& w, const std::string& by) {
    if (by.empty()) {
        return;
    }
    auto host = std::make_unique<osc::sim::Unit>();
    host->set_army(1);
    const osc::sim::EntityId host_id = w.sim.entity_registry().register_entity(std::move(host));
    if (by == "transport") {
        w.unit().set_transport_id(host_id);
    } else {
        w.unit().set_parent(host_id, 0);
    }
}

} // namespace

TEST_CASE("The idle lists leave out a unit aboard a transport or attached to an entity",
          "[userunit]") {
    const std::string query = GENERATE(as<std::string>{}, "GetIdleEngineers", "GetIdleFactories");
    const std::string by = GENERATE(as<std::string>{}, "", "transport", "parent");
    CAPTURE(query, by);
    UiWorld w;
    osc::ui::UIControlRegistry registry;
    osc::lua::register_ui_bindings(w.ui, registry);
    if (query == "GetIdleEngineers") {
        w.unit().add_category("ENGINEER");
    } else {
        w.unit().add_category("FACTORY");
        w.unit().add_category("STRUCTURE");
    }
    hold(w, by);
    auto result = w.ui.do_string("local u = " + query + "() return u and table.getn(u) or 0");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    CHECK(lua_tonumber(w.ui.raw(), -1) == (by.empty() ? 1.0 : 0.0));
}

TEST_CASE("UserUnit:IsIdle is false for a unit aboard a transport or attached to an entity",
          "[userunit]") {
    const std::string by = GENERATE(as<std::string>{}, "", "transport", "parent");
    CAPTURE(by);
    UiWorld w;
    hold(w, by);
    REQUIRE(w.ui.do_string("return units[1]:IsIdle()").ok());
    CHECK((lua_toboolean(w.ui.raw(), -1) != 0) == by.empty());
}

TEST_CASE("UserUnit:IsIdle counts the orders given and not yet run", "[userunit]") {
    UiWorld w;
    const auto idle = [&] {
        REQUIRE(w.ui.do_string("return units[1]:IsIdle()").ok());
        const bool b = lua_toboolean(w.ui.raw(), -1) != 0;
        lua_pop(w.ui.raw(), 1);
        return b;
    };
    CHECK(idle());
    osc::sim::UnitCommand move;
    move.type = osc::sim::CommandType::Move;
    move.target_pos = {20.0f, 0.0f, 20.0f};
    w.sim.schedule_command(0, {w.id}, move, true);
    CHECK_FALSE(idle());
}

TEST_CASE("A factory's GetCommandQueue is its rally orders, not its builds", "[userunit]") {
    UiWorld w;
    w.unit().add_category("FACTORY");
    osc::sim::UnitCommand build;
    build.type = osc::sim::CommandType::BuildFactory;
    w.unit().push_command(build, false);
    osc::sim::UnitCommand rally;
    rally.type = osc::sim::CommandType::Move;
    rally.target_pos = {40.0f, 0.0f, 60.0f};
    w.unit().add_rally_order(rally);
    auto result = w.ui.do_string(R"(
        local q = units[1]:GetCommandQueue()
        local last = q[table.getn(q)]
        return table.getn(q) .. ' ' .. last.type .. ' ' .. last.position[1] .. ' ' ..
               last.position[3]
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    CHECK(std::string(lua_tostring(w.ui.raw(), -1)) == "1 Move 40 60");
}

TEST_CASE("GetEconData reports the production banked this tick, without its reclaim",
          "[userunit][economy][banked]") {
    const bool natural = GENERATE(false, true);
    const double grant = GENERATE(0.0, 0.25, 0.5, 1.0);
    CAPTURE(natural, grant);
    UiWorld w;
    w.sim.add_army("ARMY_1", "ARMY_1");
    auto& u = w.unit();
    auto& econ = u.economy();
    econ.production_active = true;
    econ.production_mass = 4;
    econ.production_energy = 20;
    econ.consumption_active = true;
    econ.consumption_energy = 10;
    econ.natural_producer = natural;
    econ.consumption_request.granted.energy = static_cast<osc::f32>(grant);
    econ.reclaim_mass = 0.5f;
    econ.reclaim_energy = 2.0f;
    u.award_reclaim(w.sim.get_army(0), 1.0f, 1.0f);
    u.manage_resources(w.sim.get_army(0));
    const double mass = (natural ? 4 : 4 * grant) + 5;
    const double energy = (natural ? 20 : 20 * grant) + 20;

    // A later script callback changes the next tick's rates and request.
    // It cannot change what this tick already credited to the army.
    econ.production_mass = 1000;
    econ.production_energy = 2000;
    econ.consumption_active = false;
    econ.consumption_request.granted.energy = 1.0f;
    econ.reclaim_mass = 50;
    econ.reclaim_energy = 60;
    osc::sim::WorldSnapshot snapshot;
    osc::sim::capture_world(w.sim, snapshot);
    const auto* record = snapshot.find(w.id);
    REQUIRE(record);
    CHECK(record->mass_produced == mass - 5);
    CHECK(record->energy_produced == energy - 20);

    auto result =
        w.ui.do_string("local e = units[1]:GetEconData(); return e.massProduced, e.energyProduced");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    CHECK(lua_tonumber(w.ui.raw(), -2) == mass - 5);
    CHECK(lua_tonumber(w.ui.raw(), -1) == energy - 20);

    osc::lua::register_moho_bindings(w.sim_lua, w.sim);
    osc::lua::push_units_for_ui(w.sim_lua.raw(), {w.id});
    lua_setglobal(w.sim_lua.raw(), "units");
    result = w.sim_lua.do_string("local e = moho.unit_methods.GetEconData(units[1]); return "
                                 "e.massProduced, e.energyProduced");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    CHECK(lua_tonumber(w.sim_lua.raw(), -2) == mass);
    CHECK(lua_tonumber(w.sim_lua.raw(), -1) == energy);

    econ.production_active = false;
    econ.reclaim_mass = 0;
    econ.reclaim_energy = 0;
    u.award_reclaim(w.sim.get_army(0), 1.0f, 1.0f);
    u.manage_resources(w.sim.get_army(0));
    osc::sim::capture_world(w.sim, snapshot);
    const auto* stopped = snapshot.find(w.id);
    REQUIRE(stopped);
    CHECK(stopped->mass_produced == 0);
    CHECK(stopped->energy_produced == 0);
}

TEST_CASE("GetEconData reports whole units a second, as the original game's UI does",
          "[userunit][economy]") {
    const double rate = GENERATE(0.96, 1.44, 9.6);
    CAPTURE(rate);
    UiWorld w;
    w.sim.add_army("ARMY_1", "ARMY_1");
    auto& econ = w.unit().economy();
    econ.spent_mass = rate;
    econ.spent_energy = rate * 10.0;
    econ.produced_mass = rate;
    econ.produced_energy = rate * 10.0;
    osc::lua::register_moho_bindings(w.sim_lua, w.sim);
    osc::lua::push_units_for_ui(w.sim_lua.raw(), {w.id});
    lua_setglobal(w.sim_lua.raw(), "units");
    ask(w, "SetConsumptionPerSecondMass", rate);
    ask(w, "SetConsumptionPerSecondEnergy", rate * 10.0);
    switch_consumption(w, true);
    auto result = w.ui.do_string("local e = units[1]:GetEconData(); return e.massConsumed, "
                                 "e.energyConsumed, e.massProduced, e.energyProduced, "
                                 "e.massRequested, e.energyRequested");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    lua_State* L = w.ui.raw();
    for (int i = -6; i <= -1; ++i) {
        const double asked = (-i % 2 == 0) ? rate : rate * 10.0;
        CHECK(lua_tonumber(L, i) == static_cast<int>(static_cast<osc::f32>(asked)));
    }
}

TEST_CASE("On FAF's data GetEconData reports the float, as FAF's exe does", "[userunit][economy]") {
    UiWorld w;
    w.sim.add_army("ARMY_1", "ARMY_1");
    w.sim.set_faf_exe(true);
    auto& econ = w.unit().economy();
    // A T2 extractor's 6 beside storage, and a fraction of a unit
    econ.produced_mass = 6.75;
    econ.spent_energy = 1.44;
    auto result =
        w.ui.do_string("local e = units[1]:GetEconData(); return e.massProduced, e.energyConsumed");
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    lua_State* L = w.ui.raw();
    CHECK(lua_tonumber(L, -2) == 6.75);
    CHECK(lua_tonumber(L, -1) == static_cast<double>(1.44f));
}

TEST_CASE("Each UserUnit method reads the unit's tick", "[userunit]") {
    UiWorld w;
    auto& u = w.unit();
    u.set_unit_id("uel0001");
    u.set_custom_name("Fred");
    u.set_fuel_ratio(0.5f);
    u.set_shield_ratio(0.25f);
    u.set_build_rate(10);
    u.set_footprint_size(2, 3);
    u.set_auto_mode(true);
    u.set_repeat_queue(true);
    u.set_overcharge_paused(true);
    u.set_auto_surface_mode(true);
    u.set_stunned(2.0);
    u.set_fraction_complete(0.25f);
    u.economy().production_active = true;
    u.economy().production_mass = 2;
    u.economy().production_energy = 20;
    u.economy().consumption_active = true;
    u.economy().consumption_mass = 1;
    u.economy().consumption_energy = 5;
    w.sim.add_army("ARMY_1", "ARMY_1");
    u.economy().consumption_request.granted = {0.1f, 0.5f};
    u.manage_resources(w.sim.get_army(0));
    // Another unit: this one's creator, the focus of its build, and the one
    // it guards.
    auto other = std::make_unique<osc::sim::Unit>();
    other->set_army(0);
    const osc::sim::EntityId other_id = w.sim.entity_registry().register_entity(std::move(other));
    u.set_creator_id(other_id);
    u.set_build_target_id(other_id);
    osc::sim::UnitCommand guard;
    guard.type = osc::sim::CommandType::Guard;
    guard.target_id = other_id;
    u.push_command(guard, false);
    osc::sim::UnitCommand unload;
    unload.type = osc::sim::CommandType::TransportUnload;
    u.push_command(unload, false);
    // A unit of no army.
    auto neutral = std::make_unique<osc::sim::Unit>();
    const osc::sim::EntityId neutral_id =
        w.sim.entity_registry().register_entity(std::move(neutral));
    lua_State* L = w.ui.raw();
    osc::lua::push_units_for_ui(L, {neutral_id});
    lua_setglobal(L, "neutral");
    // The UI's first read captures the tick as it stands, before a tick
    // would run the unit's orders.
    auto result = w.ui.do_string(R"(
        local u = units[1]
        local function expect(what, got, want)
            if got ~= want then error(what .. ': ' .. tostring(got) .. ', ' .. tostring(want) .. ' expected') end
        end
        -- A string, as Moho's "%d" (faf-re): scripts key tables by it.
        expect('GetEntityId', u:GetEntityId(), ')" +
                                 std::to_string(osc::sim::EntityRegistry::moho_id(w.id)) + R"(')
        expect('EntityId', u.EntityId, u:GetEntityId())
        expect('GetArmy', u:GetArmy(), 1)
        expect('neutral GetArmy', neutral[1]:GetArmy(), -1)
        expect('GetUnitId', u:GetUnitId(), 'uel0001')
        expect('GetBlueprint', u:GetBlueprint().BlueprintId, 'uel0001')
        expect('GetCustomName', u:GetCustomName(), 'Fred')
        expect('GetFuelRatio', u:GetFuelRatio(), 0.5)
        expect('GetShieldRatio', u:GetShieldRatio(), 0.25)
        expect('GetBuildRate', u:GetBuildRate(), 10)
        expect('GetFootPrintSize', u:GetFootPrintSize(), 3)
        expect('IsAutoMode', u:IsAutoMode(), true)
        expect('IsRepeatQueue', u:IsRepeatQueue(), true)
        expect('IsOverchargePaused', u:IsOverchargePaused(), true)
        expect('IsAutoSurfaceMode', u:IsAutoSurfaceMode(), true)
        expect('IsStunned', u:IsStunned(), true)
        -- FAF's patched game's
        expect('GetFractionComplete', u:GetFractionComplete(), 0.25)
        expect('IsIdle', u:IsIdle(), false)
        local econ = u:GetEconData()
        expect('massProduced', econ.massProduced, 2)
        expect('energyConsumed', econ.energyConsumed, 5)
        local missiles = u:GetMissileInfo()
        expect('nukeSiloStorageCount', missiles.nukeSiloStorageCount, 0)
        local queue = u:GetCommandQueue()
        expect('GetCommandQueue', table.getn(queue), 2)
        expect('targetId', queue[1].targetId, ')" +
                                 std::to_string(osc::sim::EntityRegistry::moho_id(other_id)) + R"(')
        expect('HasUnloadCommandQueuedUp', u:HasUnloadCommandQueuedUp(), true)
        expect('GetFocus', u:GetFocus():GetEntityId(), ')" +
                                 std::to_string(osc::sim::EntityRegistry::moho_id(other_id)) + R"(')
        expect('GetCreator', u:GetCreator():GetArmy(), 1)
        expect('GetGuardedEntity', u:GetGuardedEntity():GetEntityId(), ')" +
                                 std::to_string(osc::sim::EntityRegistry::moho_id(other_id)) + R"(')
        u:AddSelectionSet('1')
        expect('HasSelectionSet', u:HasSelectionSet('1'), true)
        expect('GetSelectionSets', u:GetSelectionSets()[1], '1')
        u:RemoveSelectionSet('1')
        expect('RemoveSelectionSet', u:HasSelectionSet('1'), false)
        expect('GetStat', u:GetStat('KILLS', 7).Value, 7)
        u:ProcessInfo('SetRepeatQueue', 'false')
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    CHECK(result.ok());
    // ProcessInfo went to the queue, not the unit.
    CHECK(w.unit().repeat_queue());
    auto pending = w.queue.drain();
    REQUIRE_FALSE(pending.empty());
    CHECK(pending.back().func_name == osc::sim::kProcessInfoCallback);
    CHECK(text_arg(pending.back(), "Action") == "SetRepeatQueue");
    CHECK(pending.back().unit_ids == std::vector<osc::sim::EntityId>{w.id});
}

TEST_CASE("A UI script can't issue the engine's own callbacks", "[userunit][simcallback]") {
    // The engine's callbacks (a defeat, a post-load...) start with __osc_;
    // a script's SimCallback naming one is not sent.
    UiWorld w;
    osc::lua::register_user_bindings(w.ui);
    REQUIRE(w.ui.do_string("SimCallback({Func = '__osc_DefeatArmy', Args = {Army = 0}})").ok());
    REQUIRE(w.ui.do_string("SimCallback({Func = '__osc_PostLoad'})").ok());
    CHECK(w.queue.drain().empty());
    REQUIRE(w.ui.do_string("SimCallback({Func = 'OnRename', Args = {}})").ok());
    CHECK(w.queue.drain().size() == 1);
}

TEST_CASE("A guard fighting for its guard still guards, as a UI script sees it", "[userunit]") {
    // Moho keeps the guarded unit while the guard's attack task runs; the
    // engine's fight is an Attack ahead of the Guard (from_guard).
    UiWorld w;
    auto& u = w.unit();
    auto ward = std::make_unique<osc::sim::Unit>();
    ward->set_army(0);
    const osc::sim::EntityId ward_id = w.sim.entity_registry().register_entity(std::move(ward));
    osc::sim::UnitCommand fight;
    fight.type = osc::sim::CommandType::Attack;
    fight.from_guard = true;
    u.push_command(fight, false);
    osc::sim::UnitCommand guard;
    guard.type = osc::sim::CommandType::Guard;
    guard.target_id = ward_id;
    u.push_command(guard, false);
    auto result =
        w.ui.do_string(R"(
        local guarded = units[1]:GetGuardedEntity()
        if not guarded or guarded:GetEntityId() ~= ')" +
                       std::to_string(osc::sim::EntityRegistry::moho_id(ward_id)) + R"(' then
            error('guards ' .. tostring(guarded and guarded:GetEntityId()))
        end
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    CHECK(result.ok());
}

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

TEST_CASE("Only a SELECTABLE unit can be selected", "[selection]") {
    osc::sim::Unit beacon;
    beacon.set_motion_type("RULEUMT_None");
    CHECK_FALSE(osc::renderer::selectable(beacon));
    beacon.add_category("SELECTABLE");
    CHECK(osc::renderer::selectable(beacon));
}

TEST_CASE("A unit is in view when its mesh's box meets the view, else when its position is in it",
          "[selection]") {
    osc::renderer::Camera camera;
    camera.init(512.0f, 512.0f);
    camera.set_target(256.0f, 256.0f);
    camera.set_zoom(100.0f);
    const osc::renderer::Frustum view(camera.view_proj(16.0f / 9.0f));
    const osc::sim::Vector3 off{256.0f + 70.0f, 0.0f, 256.0f};
    REQUIRE_FALSE(view.is_sphere_visible(off.x, off.y, off.z, 0.0f));

    osc::sim::BoneData small_model;
    small_model.mesh_bounds = osc::sim::MeshBounds{{-1.0f, 0.0f, -1.0f}, {1.0f, 2.0f, 1.0f}};
    osc::sim::BoneData large_model;
    large_model.mesh_bounds = osc::sim::MeshBounds{{-40.0f, 0.0f, -4.0f}, {40.0f, 8.0f, 4.0f}};
    osc::sim::Unit unit;
    unit.set_position(off);
    CHECK_FALSE(osc::renderer::in_view(view, unit));
    unit.set_bone_data(&small_model);
    CHECK_FALSE(osc::renderer::in_view(view, unit));
    unit.set_bone_data(&large_model);
    CHECK(osc::renderer::in_view(view, unit));
    unit.set_orientation({0.0f, std::sqrt(0.5f), 0.0f, std::sqrt(0.5f)});
    CHECK_FALSE(osc::renderer::in_view(view, unit));

    osc::sim::Unit centred;
    centred.set_position({256.0f, 0.0f, 256.0f});
    CHECK(osc::renderer::in_view(view, centred));
}

TEST_CASE("A unit aboard can't be selected, unless a POD or a structure", "[selection]") {
    osc::sim::Unit unit;
    unit.add_category("SELECTABLE");
    unit.set_motion_type("RULEUMT_Land");
    CHECK(osc::renderer::selectable(unit));
    unit.set_transport_id(osc::sim::EntityId::of(7, 1));
    CHECK_FALSE(osc::renderer::selectable(unit));
    unit.set_transport_id(osc::sim::EntityId());
    unit.set_parent(osc::sim::EntityId::of(7, 1), 0);
    CHECK_FALSE(osc::renderer::selectable(unit));
    unit.add_category("POD");
    CHECK(osc::renderer::selectable(unit));

    osc::sim::Unit structure;
    structure.add_category("SELECTABLE");
    structure.set_motion_type("RULEUMT_None");
    structure.set_parent(osc::sim::EntityId::of(7, 1), 0);
    CHECK(osc::renderer::selectable(structure));
}

TEST_CASE("The cursor's unit is one its view takes in, but a close OOB-tested one by its ray",
          "[selection]") {
    UiWorld w;
    w.unit().set_motion_type("RULEUMT_Land");
    w.unit().set_position({128.0f, 10.0f, 128.0f});
    w.unit().place_now();
    const osc::map::Heightmap ground{256, 256, 1.0f / 128.0f,
                                     std::vector<osc::u16>(257 * 257, 10 * 128)};
    osc::renderer::Camera camera;
    camera.set_viewport(1024.0f, 768.0f);
    camera.set_ground(&ground, false, 0.0f);
    camera.init(256.0f, 256.0f);
    camera.set_target(128.0f, 128.0f);
    camera.set_eye_distance(400.0f);
    const auto at = osc::renderer::screen_point(camera.view_proj(1024.0f / 768.0f),
                                                {128.0f, 10.25f, 128.0f}, 1024.0f, 768.0f);
    REQUIRE(at);

    osc::renderer::InputHandler input;
    osc::f32 oob_zoom = 0.0f;
    osc::renderer::CommandModeHooks hooks;
    hooks.pick_blueprint = [&](const std::string&) {
        osc::renderer::PickBlueprint bp;
        bp.oob_test_zoom = oob_zoom;
        return bp;
    };
    input.set_command_mode_hooks(hooks);
    input.set_camera_zoom(400.0f);
    const auto under = [&](osc::f32 dx) {
        osc::f32 wx = 0;
        osc::f32 wz = 0;
        REQUIRE(camera.screen_to_world((*at)[0] + dx, (*at)[1], 1024.0f, 768.0f, 10.0f, wx, wz));
        input.set_cursor_view(camera, 1024.0f, 768.0f, (*at)[0] + dx, (*at)[1], wx, wz);
        return input.unit_under(w.sim, wx, wz);
    };
    CHECK(under(5.0f) == w.id);
    CHECK(under(-5.0f) == w.id);
    CHECK_FALSE(under(12.0f));

    oob_zoom = 200.0f;
    CHECK(under(5.0f) == w.id);
    input.set_camera_zoom(150.0f);
    CHECK_FALSE(under(5.0f));
    CHECK(under(0.0f) == w.id);
}

TEST_CASE("A unit is picked by its mesh's bounds, scaled by the model and its blueprint",
          "[selection]") {
    UiWorld w;
    w.unit().set_position({128.0f, 10.0f, 128.0f});
    w.unit().place_now();
    osc::sim::BoneData model;
    model.mesh_bounds = osc::sim::MeshBounds{{-2.5f, 0.0f, -2.5f}, {2.5f, 5.6f, 2.5f}};
    w.unit().set_bone_data(&model);
    osc::renderer::InputHandler input;
    CHECK(input.unit_under(w.sim, 130.3f, 128.0f) == w.id);
    CHECK_FALSE(input.unit_under(w.sim, 130.7f, 128.0f));
    model.model_scale = 0.5f;
    CHECK(input.unit_under(w.sim, 129.2f, 128.0f) == w.id);
    CHECK_FALSE(input.unit_under(w.sim, 130.3f, 128.0f));

    model.model_scale = 1.0f;
    model.mesh_bounds = osc::sim::MeshBounds{{8.0f, 0.0f, -0.5f}, {15.0f, 2.0f, 0.5f}};
    const osc::map::Heightmap ground{256, 256, 1.0f / 128.0f,
                                     std::vector<osc::u16>(257 * 257, 10 * 128)};
    osc::renderer::Camera camera;
    camera.set_viewport(1024.0f, 768.0f);
    camera.set_ground(&ground, false, 0.0f);
    camera.init(256.0f, 256.0f);
    camera.set_target(128.0f, 128.0f);
    camera.set_eye_distance(100.0f);
    const auto at = osc::renderer::screen_point(camera.view_proj(1024.0f / 768.0f),
                                                {142.0f, 10.5f, 128.0f}, 1024.0f, 768.0f);
    REQUIRE(at);
    osc::f32 scale_x = 1.0f;
    osc::renderer::CommandModeHooks hooks;
    hooks.pick_blueprint = [&](const std::string&) {
        osc::renderer::PickBlueprint bp;
        bp.mesh_scale_x = scale_x;
        return bp;
    };
    input.set_command_mode_hooks(hooks);
    const auto under_cursor = [&] {
        osc::f32 wx = 0;
        osc::f32 wz = 0;
        REQUIRE(camera.screen_to_world((*at)[0], (*at)[1], 1024.0f, 768.0f, 10.0f, wx, wz));
        input.set_cursor_view(camera, 1024.0f, 768.0f, (*at)[0], (*at)[1], wx, wz);
        return input.unit_under(w.sim, wx, wz);
    };
    CHECK(under_cursor() == w.id);
    scale_x = 0.2f;
    CHECK_FALSE(under_cursor());
}

TEST_CASE("A drag box takes a unit whose mesh box it meets, scaled by its blueprint without Shift",
          "[selection]") {
    UiWorld w;
    w.unit().set_position({128.0f, 10.0f, 128.0f});
    w.unit().place_now();
    osc::sim::BoneData model;
    model.mesh_bounds = osc::sim::MeshBounds{{-6.0f, 0.0f, -0.5f}, {6.0f, 2.0f, 0.5f}};
    w.unit().set_bone_data(&model);
    const osc::map::Heightmap ground{256, 256, 1.0f / 128.0f,
                                     std::vector<osc::u16>(257 * 257, 10 * 128)};
    osc::renderer::Camera camera;
    camera.set_viewport(1024.0f, 768.0f);
    camera.set_ground(&ground, false, 0.0f);
    camera.init(256.0f, 256.0f);
    camera.set_target(128.0f, 128.0f);
    camera.set_eye_distance(100.0f);
    const auto vp = camera.view_proj(1024.0f / 768.0f);
    osc::renderer::PickBlueprint bp;
    osc::renderer::CommandModeHooks hooks;
    hooks.pick_blueprint = [&](const std::string&) { return bp; };
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_command_mode_hooks(hooks);
    const auto boxed = [&](const osc::sim::Vector3& p, bool shift) {
        const auto at = osc::renderer::screen_point(vp, p, 1024.0f, 768.0f);
        REQUIRE(at);
        input.set_selected({});
        input.select_in_box(w.sim, vp, 1024.0f, 768.0f, (*at)[0] - 3, (*at)[1] - 3, (*at)[0] + 3,
                            (*at)[1] + 3, shift);
        return input.selected().count(w.id) == 1;
    };

    CHECK(boxed({133.0f, 11.0f, 128.0f}, false));
    CHECK_FALSE(boxed({137.0f, 11.0f, 128.0f}, false));
    bp.mesh_scale_x = 0.3f;
    CHECK_FALSE(boxed({133.0f, 11.0f, 128.0f}, false));
    CHECK(boxed({133.0f, 11.0f, 128.0f}, true));
    bp = {};
    bp.mesh_scale_z = 0.3f;
    CHECK(boxed({133.0f, 11.0f, 128.0f}, false));

    w.unit().set_orientation(osc::sim::quat_axis_angle('y', 1.5707964f));
    w.unit().place_now();
    bp = {};
    CHECK(boxed({128.0f, 11.0f, 133.0f}, false));
    bp.mesh_scale_x = 0.3f;
    CHECK_FALSE(boxed({128.0f, 11.0f, 133.0f}, false));

    w.unit().set_orientation(osc::sim::quat_axis_angle('z', 1.5707964f));
    w.unit().place_now();
    model.mesh_bounds = osc::sim::MeshBounds{{-0.5f, -6.0f, -0.5f}, {0.5f, 6.0f, 0.5f}};
    bp = {};
    CHECK(boxed({133.0f, 10.0f, 128.0f}, false));
    bp.mesh_scale_y = 0.3f;
    CHECK_FALSE(boxed({133.0f, 10.0f, 128.0f}, false));
    CHECK(boxed({133.0f, 10.0f, 128.0f}, true));
}

TEST_CASE("A drag box skips an upgrade's frame without Shift and deselects with Shift",
          "[selection]") {
    UiWorld w;
    w.unit().set_position({128.0f, 10.0f, 128.0f});
    w.unit().place_now();
    osc::sim::BoneData model;
    model.mesh_bounds = osc::sim::MeshBounds{{-1.0f, 0.0f, -1.0f}, {1.0f, 2.0f, 1.0f}};
    w.unit().set_bone_data(&model);
    auto other_unit = std::make_unique<osc::sim::Unit>();
    other_unit->set_army(0);
    other_unit->set_position({160.0f, 10.0f, 128.0f});
    other_unit->set_bone_data(&model);
    const osc::sim::EntityId other = w.sim.entity_registry().register_entity(std::move(other_unit));
    const osc::map::Heightmap ground{256, 256, 1.0f / 128.0f,
                                     std::vector<osc::u16>(257 * 257, 10 * 128)};
    osc::renderer::Camera camera;
    camera.set_viewport(1024.0f, 768.0f);
    camera.set_ground(&ground, false, 0.0f);
    camera.init(256.0f, 256.0f);
    camera.set_target(128.0f, 128.0f);
    camera.set_eye_distance(100.0f);
    const auto vp = camera.view_proj(1024.0f / 768.0f);
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    const auto box = [&](const std::unordered_set<osc::sim::EntityId>& before, bool shift) {
        const auto at = osc::renderer::screen_point(vp, {128.0f, 11.0f, 128.0f}, 1024.0f, 768.0f);
        REQUIRE(at);
        input.set_selected(before);
        input.select_in_box(w.sim, vp, 1024.0f, 768.0f, (*at)[0] - 3, (*at)[1] - 3, (*at)[0] + 3,
                            (*at)[1] + 3, shift);
        return input.selected();
    };
    using Ids = std::unordered_set<osc::sim::EntityId>;

    w.unit().set_motion_type("RULEUMT_None");
    w.unit().set_unit_state("BeingUpgraded", true);
    CHECK(box({}, false).empty());
    CHECK(box({}, true) == Ids{w.id});
    w.unit().set_motion_type("RULEUMT_Land");
    CHECK(box({}, false) == Ids{w.id});
    w.unit().set_unit_state("BeingUpgraded", false);
    w.unit().set_motion_type("RULEUMT_None");
    CHECK(box({}, false) == Ids{w.id});

    CHECK(box({w.id, other}, true) == Ids{other});
    CHECK(box({w.id}, true).empty());
    CHECK(box({other}, true) == Ids{w.id, other});
    CHECK(box({w.id, other}, false) == Ids{w.id});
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

TEST_CASE("A gone factory's queue reaches the UI as nil, once", "[userunit][ids]") {
    UiWorld w;
    w.unit().add_category("SHOWQUEUE");
    osc::sim::UnitCommand build;
    build.type = osc::sim::CommandType::BuildFactory;
    build.blueprint_id = "uel0105";
    build.count = 2;
    w.unit().push_command(build, false);
    lua_State* L = w.ui.raw();
    osc::lua::FactoryQueueDisplay queue;
    queue.set_current(L, &w.unit());
    lua_pop(L, 1);
    REQUIRE(w.ui.do_string(R"(
        __modules = __modules or {}
        __modules['/lua/ui/game/gamemain.lua'] = {
            OnQueueChanged = function(q)
                table.insert(told, q == nil and 'nil' or table.getn(q))
            end,
        }
        told = {}
    )")
                .ok());
    w.sim.entity_registry().destroy(w.unit());
    w.sim.tick();
    queue.report_change(L, w.sim);
    queue.report_change(L, w.sim);
    auto r = w.ui.do_string("assert(table.concat(told, ', ') == 'nil', table.concat(told, ', '))");
    INFO((r.ok() ? std::string() : r.error().message));
    CHECK(r.ok());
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

TEST_CASE("A Ctrl click selects every unit of its blueprint the player has", "[selection]") {
    osc::lua::LuaState lua;
    osc::sim::SimState sim{lua.raw(), nullptr};
    const auto add = [&](const char* bp, osc::i32 army, osc::f32 x, bool being_built = false) {
        auto unit = std::make_unique<osc::sim::Unit>();
        unit->set_army(army);
        unit->set_blueprint_id(bp);
        unit->add_category("SELECTABLE");
        unit->set_size_xz(1.0f, 1.0f);
        unit->set_size_y(1.0f);
        unit->set_is_being_built(being_built);
        const osc::sim::EntityId id = sim.entity_registry().register_entity(std::move(unit));
        sim.entity_registry().find(id)->set_position({x, 0.0f, 10.0f});
        sim.entity_registry().find(id)->place_now();
        return id;
    };
    const osc::sim::EntityId tank = add("uel0201", 0, 10.0f);
    const osc::sim::EntityId far_tank = add("uel0201", 0, 900.0f);
    add("uel0201", 0, 500.0f, true);
    add("uel0201", 1, 20.0f);
    const osc::sim::EntityId engineer = add("uel0105", 0, 30.0f);
    osc::renderer::InputHandler input;

    input.left_click_at(sim, 10.0f, 10.0f, false, true);
    CHECK(input.selected() == std::unordered_set<osc::sim::EntityId>{tank, far_tank});

    input.set_selected({engineer});
    input.left_click_at(sim, 200.0f, 10.0f, false, true);
    CHECK(input.selected() == std::unordered_set<osc::sim::EntityId>{engineer});

    input.left_click_at(sim, 10.0f, 10.0f, true, true);
    CHECK(input.selected() == std::unordered_set<osc::sim::EntityId>{engineer, tank, far_tank});

    input.set_selected({engineer, tank, far_tank});
    input.left_click_at(sim, 10.0f, 10.0f, true, true);
    CHECK(input.selected() == std::unordered_set<osc::sim::EntityId>{engineer});
}

TEST_CASE("A double-click on a wall selects its like only on FAF's data", "[selection]") {
    // Moho's HandleDoubleClickSelection passes over a wall; FAF's patched
    // exe drops the check (FA-Binary-Patches hooks/WallSelection.cpp)
    osc::lua::LuaState lua;
    osc::sim::SimState sim{lua.raw(), nullptr};
    const auto add = [&](const char* bp, osc::f32 x, bool wall) {
        auto unit = std::make_unique<osc::sim::Unit>();
        unit->set_army(0);
        unit->set_blueprint_id(bp);
        unit->add_category("SELECTABLE");
        if (wall) unit->add_category("WALL");
        unit->set_size_xz(1.0f, 1.0f);
        unit->set_size_y(1.0f);
        const osc::sim::EntityId id = sim.entity_registry().register_entity(std::move(unit));
        sim.entity_registry().find(id)->set_position({x, 0.0f, 10.0f});
        sim.entity_registry().find(id)->place_now();
        return id;
    };
    const osc::sim::EntityId wall = add("ueb5101", 10.0f, true);
    const osc::sim::EntityId next_wall = add("ueb5101", 12.0f, true);
    add("uel0201", 14.0f, false);
    // Everything in view: clip = world / 1000
    std::array<osc::f32, 16> view{};
    view[0] = view[5] = view[10] = 0.001f;
    view[15] = 1.0f;
    osc::renderer::InputHandler input;

    input.set_selected({wall});
    input.select_similar_in_view(sim, 10.0f, 10.0f, view);
    CHECK(input.selected() == std::unordered_set<osc::sim::EntityId>{wall});

    sim.set_faf_exe(true);
    input.select_similar_in_view(sim, 10.0f, 10.0f, view);
    CHECK(input.selected() == std::unordered_set<osc::sim::EntityId>{wall, next_wall});
}

TEST_CASE("UserUnit:CanAttackTarget holds a structure to its weapon's reach", "[userunit]") {
    UiWorld w;
    auto gun = std::make_unique<osc::sim::Weapon>();
    gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    gun->max_range = 10.0f;
    gun->fire_target_layer_caps = osc::sim::parse_layer_caps("Land");
    w.unit().add_weapon(std::move(gun));
    auto target = std::make_unique<osc::sim::Unit>();
    target->set_army(1);
    target->set_position({30.0f, 0.0f, 0.0f});
    const osc::sim::EntityId target_id = w.sim.entity_registry().register_entity(std::move(target));
    lua_State* L = w.ui.raw();
    osc::lua::push_units_for_ui(L, {target_id});
    lua_setglobal(L, "far");
    auto result = w.ui.do_string(R"(
        if units[1]:CanAttackTarget(far[1], true) then error('in reach with the range check') end
        if not units[1]:CanAttackTarget(far[1], false) then error('out of reach without it') end
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    CHECK(result.ok());
}

TEST_CASE("UserUnit resolves units via find_unit amidst static props and rejects prop ids",
          "[userunit][snapshot]") {
    UiWorld w;
    w.unit().set_max_health(250.0f);
    w.unit().set_health(175.0f);

    // Populate hundreds of static props and projectiles around the unit.
    osc::sim::EntityId prop_id{};
    for (int i = 0; i < 200; ++i) {
        auto prop = std::make_unique<osc::sim::Prop>();
        prop->set_position({static_cast<osc::f32>(i), 0.0f, 5.0f});
        const auto pid = w.sim.entity_registry().register_entity(std::move(prop));
        if (i == 100) prop_id = pid;
    }
    for (int i = 0; i < 50; ++i) {
        auto proj = std::make_unique<osc::sim::Projectile>();
        proj->set_army(0);
        w.sim.entity_registry().register_entity(std::move(proj));
    }

    // Queue a Reclaim command targeting a static prop: GetCommandQueue still resolves it.
    // Set creator_id to a prop id: GetCreator routes through push_user_unit_or_nil -> find_unit
    // and must return nil (not a UserUnit for a prop).
    osc::sim::UnitCommand reclaim;
    reclaim.type = osc::sim::CommandType::Reclaim;
    reclaim.target_id = prop_id;
    reclaim.target_pos = {100.0f, 0.0f, 5.0f};
    w.unit().push_command(reclaim, true);
    w.unit().set_creator_id(prop_id);

    auto other = std::make_unique<osc::sim::Unit>();
    other->set_army(0);
    other->set_max_health(90.0f);
    other->set_health(90.0f);
    const osc::sim::EntityId other_id = w.sim.entity_registry().register_entity(std::move(other));
    w.unit().set_build_target_id(other_id);

    osc::sim::WorldHistory history;
    history.capture(w.sim);
    osc::lua::set_ui_world_source(w.ui.raw(), &history);

    osc::lua::push_units_for_ui(w.ui.raw(), {prop_id});
    lua_setglobal(w.ui.raw(), "prop_handle");

    auto result = w.ui.do_string(R"(
        assert(units[1]:GetHealth() == 175, 'unit health mismatch')
        assert(not units[1]:IsDead(), 'unit should be alive')
        local q = units[1]:GetCommandQueue()
        assert(table.getn(q) == 1 and q[1].type == 'Reclaim', 'reclaim order missing')
        assert(q[1].targetId == ')" +
                                 std::to_string(osc::sim::EntityRegistry::moho_id(prop_id)) + R"(',
               'reclaim prop targetId mismatch')
        -- A non-unit EntityId is never returned as a UserUnit.
        assert(table.getn(prop_handle) == 0, 'prop id must not enter UserUnit list')
        assert(units[1]:GetCreator() == nil, 'GetCreator must reject non-unit id via find_unit')
        local focus = units[1]:GetFocus()
        assert(focus ~= nil and focus:GetHealth() == 90, 'GetFocus must resolve live unit via find_unit')
    )");
    INFO((result.ok() ? std::string() : result.error().message));
    CHECK(result.ok());
    osc::lua::set_ui_world_source(w.ui.raw(), nullptr);
}

namespace {

/// A unit of `army` in `w`'s sim, moved to army `then` if that isn't -1 (it keeps its id).
osc::sim::Unit& army_unit(UiWorld& w, int army, std::initializer_list<const char*> categories,
                          int then = -1) {
    auto unit = std::make_unique<osc::sim::Unit>();
    unit->set_army(army);
    unit->set_max_health(100);
    unit->set_health(100);
    for (const char* c : categories) {
        unit->add_category(c);
    }
    osc::sim::Unit& out = *unit;
    w.sim.entity_registry().register_entity(std::move(unit));
    if (then >= 0) {
        out.set_army(then);
    }
    return out;
}

std::string ids_of(std::initializer_list<const osc::sim::Unit*> units) {
    std::string out;
    for (const auto* u : units) {
        out += std::to_string(u->entity_id().moho()) + " ";
    }
    return out;
}

void set_ui_focus(UiWorld& w, int army) {
    lua_State* L = w.ui.raw();
    lua_pushstring(L, "__osc_focus_army");
    lua_pushnumber(L, army);
    lua_rawset(L, LUA_REGISTRYINDEX);
}

std::string ui_text(UiWorld& w, const std::string& code) {
    auto result = w.ui.do_string(code);
    INFO((result.ok() ? std::string() : result.error().message));
    REQUIRE(result.ok());
    std::string out = lua_tostring(w.ui.raw(), -1);
    lua_pop(w.ui.raw(), 1);
    return out;
}

} // namespace

TEST_CASE("OnFocusArmyUnitDamaged hears the focus army's units whose health fell, in id order",
          "[userunit][damage]") {
    UiWorld w;
    set_ui_focus(w, 1);
    REQUIRE(w.ui.do_string("heard = '' function OnFocusArmyUnitDamaged(u) "
                           "heard = heard .. u.EntityId .. ' ' end")
                .ok());
    const auto beat = [&] {
        REQUIRE(w.ui.do_string("heard = ''").ok());
        osc::lua::notify_focus_army_damage(w.ui.raw(), w.sim);
        return ui_text(w, "return heard");
    };
    osc::sim::Unit& first = army_unit(w, 1, {});
    osc::sim::Unit& taken = army_unit(w, 0, {}, 1); // made after `first`, numbered before it
    osc::sim::Unit& third = army_unit(w, 1, {});
    osc::sim::Unit& theirs = army_unit(w, 2, {});
    REQUIRE(taken.entity_id() < first.entity_id());
    CHECK(beat().empty());
    for (auto* u : {&first, &taken, &third, &theirs}) {
        u->set_health(90);
    }
    CHECK(beat() == ids_of({&taken, &first, &third}));
    CHECK(beat().empty());
    third.set_health(95);
    CHECK(beat().empty());
    third.set_health(94);
    CHECK(beat() == ids_of({&third}));

    osc::sim::Unit& made = army_unit(w, 1, {});
    made.set_health(50);
    theirs.set_army(1);
    theirs.set_health(10);
    w.sim.entity_registry().destroy(third);
    first.set_health(80);
    CHECK(beat() == ids_of({&first}));
    made.set_health(40);
    theirs.set_health(5);
    CHECK(beat() == ids_of({&made, &theirs}));
    set_ui_focus(w, 2);
    CHECK(beat().empty());
    set_ui_focus(w, 1);
    first.set_health(1);
    CHECK(beat().empty());

    // A new sim starts afresh, its ids and places the same as the last one's.
    UiWorld next;
    set_ui_focus(next, 1);
    army_unit(next, 1, {}).set_health(0.5f);
    osc::lua::notify_focus_army_damage(w.ui.raw(), next.sim);
    CHECK(ui_text(w, "return heard").empty());
}

TEST_CASE("The UI's army queries give the focus army's units in id order", "[userunit]") {
    UiWorld w;
    osc::ui::UIControlRegistry registry;
    osc::lua::register_ui_bindings(w.ui, registry);
    set_ui_focus(w, 1);
    const auto ids = [&](const char* query) {
        return ui_text(w, std::string("local out = '' for _, u in ipairs(") + query +
                              "() or {}) do out = out .. u.EntityId .. ' ' end return out");
    };
    const auto engineer = {"ENGINEER"};
    const auto factory = {"FACTORY", "STRUCTURE"};
    osc::sim::Unit& com = army_unit(w, 1, {"COMMAND", "ENGINEER"});
    osc::sim::Unit& e1 = army_unit(w, 1, engineer);
    osc::sim::Unit& e2 = army_unit(w, 0, engineer, 1);
    osc::sim::Unit& f1 = army_unit(w, 1, factory);
    osc::sim::Unit& f2 = army_unit(w, 0, factory, 1);
    osc::sim::Unit& com2 = army_unit(w, 0, {"COMMAND"}, 1);
    army_unit(w, 1, engineer, 2);
    army_unit(w, 2, factory);
    army_unit(w, 2, {"COMMAND"});
    CHECK(ids("GetArmyAvatars") == ids_of({&com2, &com}));
    CHECK(ids("GetIdleEngineers") == ids_of({&e2, &e1}));
    CHECK(ids("GetIdleFactories") == ids_of({&f2, &f1}));

    osc::sim::UnitCommand move;
    move.type = osc::sim::CommandType::Move;
    move.target_pos = {20.0f, 0.0f, 20.0f};
    w.sim.schedule_command(1, {e2.entity_id(), f1.entity_id()}, move, true);
    CHECK(ids("GetIdleEngineers") == ids_of({&e1}));
    CHECK(ids("GetIdleFactories") == ids_of({&f2}));
    w.sim.entity_registry().destroy(com2);
    CHECK(ids("GetArmyAvatars") == ids_of({&com}));
}

TEST_CASE("A world sound reaches the audio side's events with its names", "[userunit][sound]") {
    osc::lua::LuaState sim_lua;
    osc::sim::SimState sim(sim_lua.raw(), nullptr);
    osc::lua::register_moho_bindings(sim_lua, sim);
    const osc::sim::EntityId id =
        sim.entity_registry().register_entity(std::make_unique<osc::sim::Unit>());
    osc::lua::push_units_for_ui(sim_lua.raw(), {id});
    lua_setglobal(sim_lua.raw(), "units");
    // Longer than a short string holds, and past an embedded zero.
    REQUIRE(sim_lua
                .do_string(R"(
        local play = moho.entity_methods.PlaySound
        play(units[1], {Bank = 'UELWeapon', Cue = 'UEL0201_Cannon_Muzzle_Shot',
                        LodCutoff = 'Weapon_LodCutoff'})
        play(units[1], {Bank = 'B', Cue = 'C'})
        play(units[1], {Bank = 'UELWeapon', Cue = 'a\0b'})
    )")
                .ok());
    osc::sim::WorldHistory history;
    history.capture(sim);
    osc::sim::WorldEvents events;
    history.take_events(events);
    REQUIRE(events.sounds.size() == 3);
    CHECK(events.sounds[0].bank.str() == "UELWeapon");
    CHECK(events.sounds[0].cue.str() == "UEL0201_Cannon_Muzzle_Shot");
    CHECK(events.sounds[0].lod_cutoff.str() == "Weapon_LodCutoff");
    CHECK(events.sounds[1].bank.str() == "B");
    CHECK(events.sounds[1].cue.str() == "C");
    CHECK(events.sounds[1].lod_cutoff.str().empty());
    CHECK(events.sounds[2].cue.str() == std::string("a\0b", 3));
    CHECK(events.sounds[0].entity_id == id);
}

namespace {

void hear_selection_sets(UiWorld& w) {
    REQUIRE(w.ui.do_string(R"(
        heard = ''
        local selection = {
            AddUnitToSelectionSet = function(name, unit)
                heard = heard .. name .. ' ' .. unit:GetEntityId() .. '; '
            end,
        }
        function import(path)
            if path == '/lua/ui/game/selection.lua' then
                return selection
            end
        end
    )")
                .ok());
}

void check_heirs(UiWorld& w, osc::sim::EntityId heir, const std::string& heard,
                 const std::string& sets) {
    lua_State* L = w.ui.raw();
    osc::lua::push_units_for_ui(L, {heir});
    lua_setglobal(L, "heir");
    lua_pushstring(L, heard.c_str());
    lua_setglobal(L, "want_heard");
    lua_pushstring(L, sets.c_str());
    lua_setglobal(L, "want_sets");
    auto r = w.ui.do_string(R"(
        assert(heard == want_heard, heard)
        local sets = table.concat(heir[1]:GetSelectionSets(), ',')
        assert(sets == want_sets, sets)
    )");
    INFO((r.ok() ? std::string() : r.error().message));
    CHECK(r.ok());
}

} // namespace

TEST_CASE("A unit whose creator is a factory joins the factory's selection sets as the UI first "
          "sees it, as Moho's FinishUnitDataLinks",
          "[userunit][selection]") {
    const bool factory = GENERATE(true, false);
    CAPTURE(factory);
    UiWorld w;
    lua_State* L = w.ui.raw();
    REQUIRE(w.ui.do_string(std::string("return {BlueprintId = 'maker', CategoriesHash = {") +
                           (factory ? "FACTORY" : "ENGINEER") + " = true}}")
                .ok());
    w.store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
    lua_pop(L, 1);
    w.unit().set_blueprint_id("maker");
    hear_selection_sets(w);
    REQUIRE(w.ui.do_string("units[1]:AddSelectionSet('fac') units[1]:AddSelectionSet('2')").ok());
    auto made = std::make_unique<osc::sim::Unit>();
    made->set_army(0);
    made->set_blueprint_id("uel0001");
    made->set_creator_id(w.id);
    const osc::sim::EntityId made_id = w.sim.entity_registry().register_entity(std::move(made));
    w.sim.tick();

    osc::lua::SyncQueue sync;
    osc::app::world_beat(nullptr, &w.sim, L, sync);
    osc::app::world_beat(nullptr, &w.sim, L, sync);
    const std::string id = std::to_string(made_id.moho());
    check_heirs(w, made_id, factory ? "2 " + id + "; fac " + id + "; " : "",
                factory ? "2,fac" : "");
}

TEST_CASE("A selected unit gone from the game hands its successor its place in the selection and "
          "its selection sets, as Moho's ~UserUnit",
          "[userunit][selection]") {
    const bool selected = GENERATE(true, false);
    CAPTURE(selected);
    UiWorld w;
    lua_State* L = w.ui.raw();
    osc::renderer::InputHandler input;
    lua_pushstring(L, "__osc_input_handler");
    lua_pushlightuserdata(L, &input);
    lua_rawset(L, LUA_REGISTRYINDEX);
    auto next = std::make_unique<osc::sim::Unit>();
    next->set_army(0);
    next->set_blueprint_id("uel0001");
    next->add_category("SELECTABLE");
    const osc::sim::EntityId next_id = w.sim.entity_registry().register_entity(std::move(next));
    w.unit().set_selection_inheritor(next_id);
    hear_selection_sets(w);
    REQUIRE(w.ui.do_string("units[1]:AddSelectionSet('mex') units[1]:AddSelectionSet('4')").ok());
    if (selected) {
        input.set_selected({w.id});
    }
    std::unordered_set<osc::sim::EntityId> prev;
    std::vector<std::pair<osc::sim::EntityId, osc::u32>> prev_upgrades;
    const auto refresh = [&] { osc::app::refresh_selection(L, input, w.sim, prev, prev_upgrades); };
    osc::lua::SyncQueue sync;
    osc::app::world_beat(nullptr, &w.sim, L, sync, refresh);
    w.sim.entity_registry().destroy(w.unit());
    w.sim.tick();

    osc::app::world_beat(nullptr, &w.sim, L, sync, refresh);
    const std::string id = std::to_string(next_id.moho());
    check_heirs(w, next_id, selected ? "4 " + id + "; mex " + id + "; " : "",
                selected ? "4,mex" : "");
    CHECK(input.selected() == (selected ? std::unordered_set<osc::sim::EntityId>{next_id}
                                        : std::unordered_set<osc::sim::EntityId>{}));
}
