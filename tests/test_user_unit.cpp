#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "app/support.hpp"
#include "lua/factory_queue.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "lua/user_bindings.hpp"
#include "sim/army_brain.hpp"
#include "sim/manipulator.hpp"
#include "sim/projectile.hpp"
#include "sim/prop.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/weapon.hpp"
#include "sim/world_snapshot.hpp"
#include "support/ui_world.hpp"
#include "ui/ui_control.hpp"

extern "C" {
#include <lua.h>
}

#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

using osc::test::ui_world::hold;
using osc::test::ui_world::UiWorld;

namespace {

std::string text_arg(const osc::sim::SimCallbackEntry& cb, const char* key) {
    const auto it = cb.args.find(key);
    return it != cb.args.end() && std::holds_alternative<std::string>(it->second)
               ? std::get<std::string>(it->second)
               : std::string();
}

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
