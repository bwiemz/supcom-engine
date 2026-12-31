#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "core/game_state.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "lua/sim_sync.hpp"
#include "lua/user_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "renderer/input_handler.hpp"
#include "sim/army_brain.hpp"
#include "sim/manipulator.hpp"
#include "sim/prop.hpp"
#include "sim/script_class.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "sim/world_snapshot.hpp"
#include "ui/ui_control.hpp"

extern "C" {
#include <lua.h>
}

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using osc::sim::EntityId;
using osc::sim::Unit;

struct BlipWorld {
    osc::lua::LuaState sim_lua;
    osc::sim::SimState sim{sim_lua.raw(), nullptr};
    osc::lua::LuaState ui;
    osc::blueprints::BlueprintStore store{ui.raw()};
    osc::ui::UIControlRegistry registry;
    osc::GameStateManager game;
    osc::renderer::InputHandler input;
    osc::sim::WorldSnapshot world;
    std::vector<osc::sim::SimCallbackEntry> sent;
    Unit* own = nullptr;
    Unit* mate = nullptr;
    Unit* foe = nullptr;

    BlipWorld() {
        std::vector<osc::u16> heights(static_cast<size_t>(257) * 257, 1000);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        for (const char* army : {"ARMY_1", "ARMY_2", "ARMY_3"}) {
            sim.add_army(army, army);
        }
        sim.set_fog_of_war("explored");
        sim.set_victory_condition("sandbox");
        sim.build_intel_grids();
        sim.army_at(0)->set_alliance(1, osc::sim::Alliance::Ally);
        sim.army_at(1)->set_alliance(0, osc::sim::Alliance::Ally);
        own = &add(0, "uel0105", 100.0f, 100.0f);
        own->set_intel_radius("Vision", 40.0f);
        own->enable_intel("Vision");
        for (const char* cap : {"RULEUCC_Move", "RULEUCC_Guard", "RULEUCC_Attack"}) {
            own->add_command_cap(cap);
        }
        mate = &add(1, "ueb0101", 112.0f, 100.0f);
        foe = &add(2, "uel0201", 88.0f, 100.0f);

        osc::lua::register_moho_bindings(ui, sim);
        osc::lua::register_ui_bindings(ui, registry);
        osc::lua::register_user_bindings(ui);
        osc::lua::register_category_bindings(ui);
        ui.set_blueprint_store(&store);
        lua_State* L = ui.raw();
        for (const char* bp : {"{BlueprintId = 'uel0105', Categories = {'LAND', 'ENGINEER'}}",
                               "{BlueprintId = 'ueb0101', Categories = {'STRUCTURE', 'FACTORY'}}",
                               "{BlueprintId = 'uel0201', Categories = {'LAND', 'DIRECTFIRE'}}"}) {
            REQUIRE(ui.do_string(std::string("return ") + bp).ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        }
        lua_pushstring(L, "__osc_input_handler");
        lua_pushlightuserdata(L, &input);
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_pushstring(L, "__osc_game_state_mgr");
        lua_pushlightuserdata(L, &game);
        lua_rawset(L, LUA_REGISTRYINDEX);
        game.transition_to(osc::GameState::GAME, nullptr);
        REQUIRE(
            check("seen = {} function OnCommandIssued(command) table.insert(seen, command) end"));
        input.set_selected({own->entity_id()});
        focus(0);
        sim.set_local_callback_sink(
            [this](osc::sim::SimCallbackEntry cb) { sent.push_back(std::move(cb)); });
        for (int i = 0; i < 12 && !(blip(*mate) && blip(*foe)); ++i) {
            sim.tick();
        }
        REQUIRE(blip(*mate));
        REQUIRE(blip(*foe));
    }

    Unit& add(int army, const char* bp, osc::f32 x, osc::f32 z) {
        auto u = std::make_unique<Unit>();
        u->set_army(army);
        u->set_blueprint_id(bp);
        u->set_unit_id(bp);
        u->add_category("VISIBLETORECON");
        u->add_category("SELECTABLE");
        u->set_position({x, 7.8f, z});
        u->set_max_health(100.0f);
        u->set_health(100.0f);
        auto* raw = u.get();
        sim.entity_registry().register_entity(std::move(u));
        return *raw;
    }

    EntityId blip(const Unit& u) const {
        const osc::sim::ReconBlip* b = sim.blip_of(u, 0);
        return b ? b->id : EntityId();
    }

    void focus(int army) {
        osc::lua::set_focus_army(nullptr, ui.raw(), army);
        input.set_player_army(army);
    }

    void name(const char* global, EntityId id) {
        osc::sim::push_entity_id(ui.raw(), id);
        lua_setglobal(ui.raw(), global);
    }

    bool check(const std::string& code) {
        auto r = ui.do_string(code);
        UNSCOPED_INFO((r.ok() ? std::string() : r.error().message));
        return r.ok();
    }
};

const Unit& target_of(const BlipWorld& w, int which) {
    return which == 0 ? *w.own : which == 1 ? *w.mate : *w.foe;
}

} // namespace

TEST_CASE("An order on another army's unit names the player's blip of it, to the sim and to "
          "OnCommandIssued; an observer's names the unit",
          "[ui][blip][command_issued]") {
    const int which = GENERATE(1, 2, 0);
    const bool observer = GENERATE(false, true);
    CAPTURE(which, observer);
    BlipWorld w;
    Unit& extra = w.add(0, "uel0105", 100.0f, 104.0f);
    const Unit& target = which == 0 ? extra : target_of(w, which);
    const EntityId named = which != 0 && !observer ? w.blip(target) : target.entity_id();
    if (observer) {
        w.focus(-1);
    }
    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = which == 2 ? "RULEUCC_Attack" : "RULEUCC_Guard";
    const auto issued =
        w.input.click_in_command_mode(w.sim, mode, target.position().x, target.position().z, false);
    REQUIRE(issued);
    CHECK(issued->target_id == named);
    osc::lua::report_command_issued(w.ui.raw(), *issued);
    w.name("named", named);
    CHECK(w.check("local t = seen[1].Target"
                  " assert(t.Type == 'Entity' and t.EntityId == named, tostring(t.EntityId))"
                  " assert(GetUnitById(t.EntityId):GetArmy() == " +
                  std::to_string(target.army() + 1) + ")"));
    const auto scheduled = w.sim.command_scheduler().pending();
    REQUIRE(scheduled.size() == 1);
    CHECK(scheduled[0].command.target_id == named);
    if (observer || which == 2) {
        return;
    }
    w.sim.tick();
    REQUIRE_FALSE(w.own->command_queue().empty());
    const osc::sim::UnitCommand& order = w.own->command_queue().front();
    CHECK(order.target_id == target.entity_id());
    CHECK(order.blip == (which != 0 ? named : EntityId()));
}

TEST_CASE("A right click on an ally's unit guards the player's blip of it", "[ui][blip]") {
    const bool ally = GENERATE(true, false);
    CAPTURE(ally);
    BlipWorld w;
    Unit& extra = w.add(0, "ueb0101", 100.0f, 112.0f);
    const Unit& target = ally ? *w.mate : extra;
    const auto issued =
        w.input.right_click_at(w.sim, target.position().x, target.position().z, false);
    REQUIRE(issued.size() == 1);
    CHECK(issued[0].type == "Guard");
    CHECK(issued[0].target_id == (ally ? w.blip(target) : target.entity_id()));
}

TEST_CASE("A waypoint dragged onto another army's unit retargets the order to the player's blip "
          "of it",
          "[ui][blip][order_edit]") {
    BlipWorld w;
    Unit& other = w.add(1, "ueb0101", 112.0f, 112.0f);
    for (int i = 0; i < 12 && !w.blip(other); ++i) {
        w.sim.tick();
    }
    REQUIRE(w.blip(other));
    osc::sim::UnitCommand guard;
    guard.type = osc::sim::CommandType::Guard;
    guard.target_id = w.blip(*w.mate);
    w.sim.set_human_input_active(true);
    w.sim.route_player_command({w.own->entity_id()}, guard, true);
    w.sim.set_human_input_active(false);
    w.sim.tick();
    REQUIRE_FALSE(w.own->command_queue().empty());
    osc::sim::capture_world(w.sim, w.world);
    w.input.set_frame_view(osc::sim::FrameView(&w.world, &w.world, 1.0f));
    REQUIRE(w.input.begin_order_drag(w.own->command_queue().front().command_id));
    w.input.drag_order_to(w.sim, 112.0f, 111.0f);
    REQUIRE(w.input.release_order_drag(w.sim, 112.0f, 111.0f));
    REQUIRE(w.sent.size() == 1);
    CHECK(std::get<double>(w.sent[0].args.at("Target")) ==
          static_cast<double>(w.blip(other).key()));
}

TEST_CASE("GetUnitById finds the blip the player holds of another army's unit, which answers as "
          "Moho's blip does",
          "[ui][blip][units]") {
    BlipWorld w;
    osc::sim::UnitCommand move;
    move.type = osc::sim::CommandType::Move;
    move.target_pos = {120.0f, 7.8f, 120.0f};
    w.sim.route_command({w.foe->entity_id()}, move, true);
    REQUIRE_FALSE(w.foe->command_queue().empty());
    w.name("blip", w.blip(*w.foe));
    w.name("unit", w.foe->entity_id());
    CHECK(w.check(R"(
        assert(GetUnitById(unit) == nil, 'the unit by its own id')
        local b = GetUnitById(blip)
        assert(b, 'no blip')
        assert(b:GetEntityId() == blip and b:GetArmy() == 3, b:GetArmy())
        assert(b:GetBlueprint().BlueprintId == 'uel0201' and b:GetUnitId() == 'uel0201')
        assert(b:IsInCategory('DIRECTFIRE') and not b:IsInCategory('FACTORY'))
        local p = b:GetPosition()
        assert(p[1] == 88 and p[3] == 100, p[1] .. ' ' .. p[3])
        assert(table.getn(b:GetCommandQueue()) == 0 and b:IsIdle(), 'orders')
        assert(b:GetFocus() == nil and b:GetGuardedEntity() == nil and b:GetCreator() == nil)
        assert(b:GetBuildRate() == 1, b:GetBuildRate())
        assert(not IsDestroyed(b))
        assert(EntityCategoryContains(categories.DIRECTFIRE, b), 'not in its category')
        assert(table.getn(EntityCategoryFilterDown(categories.LAND, {b})) == 1, 'filtered out')
        assert(table.getn(EntityCategoryFilterOut(categories.LAND, {b})) == 0, 'kept')
        assert(table.getn(ValidateUnitsList({b})) == 1, 'not valid')
    )"));

    w.focus(2);
    CHECK(w.check("assert(GetUnitById(blip) == nil, 'its own army holds no blip of it')"));
}

TEST_CASE("AddBlinkyBox takes the id of a blip the player holds", "[ui][blip]") {
    BlipWorld w;
    w.name("blip", w.blip(*w.foe));
    CHECK(w.check("AddBlinkyBox(tonumber(blip), 0.1, 0.1, 1)"));
    w.focus(2);
    CHECK_FALSE(w.check("AddBlinkyBox(tonumber(blip), 0.1, 0.1, 1)"));
}

TEST_CASE("GetRolloverInfo answers for the unit under the cursor, and nil for a selection with "
          "nothing under it",
          "[ui][blip][rollover]") {
    BlipWorld w;
    CHECK(w.check("assert(GetRolloverInfo() == nil, 'the selection')"));
    w.input.set_hovered(w.own->entity_id());
    CHECK(w.check("assert(GetRolloverInfo().blueprintId == 'uel0105')"));
}

TEST_CASE("GetRolloverInfo of the player's unit: its custom name, and what it works on: its "
          "target, else its focus, else the unit it guards, each one the session holds",
          "[ui][blip][rollover]") {
    const char* work =
        GENERATE("named", "target", "build", "upgrade", "prop", "ally's", "guard", "guard ally");
    CAPTURE(work);
    BlipWorld w;
    const std::string what = work;
    Unit& extra = w.add(0, "uel0105", 100.0f, 104.0f);
    auto prop = std::make_unique<osc::sim::Prop>();
    prop->set_blueprint_id("/env/rock01_prop.bp");
    prop->set_position({101.0f, 7.8f, 96.0f});
    const EntityId rock = w.sim.entity_registry().register_entity(std::move(prop));
    const auto guard = [&](const Unit& ward) {
        osc::sim::UnitCommand order;
        order.type = osc::sim::CommandType::Guard;
        order.target_id = ward.entity_id();
        w.sim.route_command({w.own->entity_id()}, order, true);
        REQUIRE(w.own->guarded_unit_id() == ward.entity_id());
    };
    if (what == "named") {
        w.own->set_custom_name("Bob");
    } else if (what == "target") {
        auto gun = std::make_unique<osc::sim::Weapon>();
        gun->set_target_entity(w.foe->entity_id());
        w.own->add_weapon(std::move(gun));
    } else if (what == "build" || what == "upgrade") {
        w.own->set_build_target_id(extra.entity_id());
        w.own->set_unit_state(osc::sim::UnitState::Upgrading, what == "upgrade");
    } else if (what == "prop") {
        w.own->set_focus_entity_id(rock);
    } else if (what == "ally's") {
        w.own->set_focus_entity_id(w.mate->entity_id());
    } else if (what == "guard") {
        guard(extra);
    } else {
        guard(*w.mate);
    }
    w.input.set_hovered(w.own->entity_id());
    w.name("extra", extra.entity_id());
    const std::map<std::string, std::string> expect = {
        {"named", "assert(info.customName == 'Bob' and not info.focus)"},
        {"target", "local f = info.focus"
                   " assert(f.blueprintId == 'uel0201' and f.health == 100 and f.maxHealth == 100)"
                   " assert(f.userUnit == nil and f.entityId == nil and info.customName == nil)"},
        {"build", "assert(info.focus.entityId == extra and info.focus.userUnit"
                  " and not info.focusUpgrade)"},
        {"upgrade", "assert(info.focusUpgrade.entityId == extra and not info.focus)"},
        {"prop", "assert(info.focusProp.blueprintId == '/env/rock01_prop.bp'"
                 " and info.focusProp.fractionComplete == 1)"},
        {"ally's", "assert(not info.focus and not info.focusProp and not info.guarded)"},
        {"guard", "assert(info.guarded.entityId == extra and info.guarded.userUnit"
                  " and not info.focus)"},
        {"guard ally", "assert(not info.guarded and not info.focus)"},
    };
    CHECK(w.check("local info = GetRolloverInfo() " + expect.at(what)));
}

TEST_CASE("A unit object's focus, guarded unit and creator are nil where the player's session "
          "doesn't hold them, an ally's too; an observer's holds them",
          "[ui][blip][units]") {
    const bool ally = GENERATE(true, false);
    const bool observer = GENERATE(false, true);
    const char* link = GENERATE("GetFocus", "GetGuardedEntity", "GetCreator");
    CAPTURE(ally, observer, link);
    BlipWorld w;
    Unit& extra = w.add(0, "uel0105", 100.0f, 104.0f);
    const Unit& other = ally ? *w.mate : extra;
    const std::string name = link;
    if (name == "GetFocus") {
        w.own->set_focus_entity_id(other.entity_id());
    } else if (name == "GetCreator") {
        w.own->set_creator_id(other.entity_id());
    } else {
        osc::sim::UnitCommand order;
        order.type = osc::sim::CommandType::Guard;
        order.target_id = other.entity_id();
        w.sim.route_command({w.own->entity_id()}, order, true);
    }
    if (observer) {
        w.focus(-1);
    }
    w.name("own", w.own->entity_id());
    w.name("other", other.entity_id());
    const bool held = observer || !ally;
    CHECK(w.check("local u = GetUnitById(own):" + name + "()" +
                  (held ? " assert(u and u:GetEntityId() == other, tostring(u))"
                        : " assert(u == nil, u and u:GetEntityId())")));
}

TEST_CASE("The interface hands out one object for a unit or a blip, which keeps what a script "
          "puts in it, until the unit is gone",
          "[ui][blip][units]") {
    BlipWorld w;
    w.name("own", w.own->entity_id());
    w.name("blip", w.blip(*w.foe));
    CHECK(w.check(R"(
        assert(GetUnitById(own) == GetUnitById(own), 'two objects of a unit')
        assert(GetUnitById(blip) == GetUnitById(blip), 'two objects of a blip')
        assert(GetSelectedUnits()[1] == GetUnitById(own), 'the selection has another')
        GetUnitById(own).mark = 'kept'
        kept = GetUnitById(own)
    )"));
    w.sim.tick();
    CHECK(w.check("assert(GetUnitById(own).mark == 'kept')"));
    w.input.set_selected({});
    w.sim.entity_registry().destroy(*w.own);
    w.sim.tick();
    w.sim.tick();
    CHECK(w.check("assert(GetUnitById(own) == nil and IsDestroyed(kept))"));
}

TEST_CASE("A jammer's fake the player can't tell from real is under the cursor, an order's target "
          "and a unit object, and rolls over as an unknown blip",
          "[ui][blip][jammer]") {
    BlipWorld w;
    Unit& jammer = w.add(2, "uel0201", 100.0f, 170.0f);
    jammer.set_motion_type("RULEUMT_Land");
    jammer.set_jammer(3, 5.0f, 15.0f);
    jammer.init_intel("Jammer", 20.0f);
    jammer.enable_intel("Jammer");
    w.own->init_intel("Radar", 90.0f);
    w.own->enable_intel("Radar");
    std::optional<osc::sim::SimState::HeldFake> fake;
    for (int i = 0; i < 12 && !fake; ++i) {
        w.sim.tick();
        for (const auto& f : w.sim.held_fakes(0)) {
            if (f.sensed && !f.known_fake) {
                fake = f;
                break;
            }
        }
    }
    REQUIRE(fake);
    CHECK(w.input.unit_under(w.sim, fake->position.x, fake->position.z) == fake->blip);

    osc::renderer::CommandMode mode;
    mode.mode = "order";
    mode.name = "RULEUCC_Attack";
    const auto issued =
        w.input.click_in_command_mode(w.sim, mode, fake->position.x, fake->position.z, false);
    REQUIRE(issued);
    CHECK(issued->target_id == fake->blip);
    osc::lua::report_command_issued(w.ui.raw(), *issued);
    w.name("fake", fake->blip);
    w.input.set_hovered(fake->blip);
    CHECK(w.check(R"(
        local id = seen[1].Target.EntityId
        assert(id == fake, tostring(id))
        local b = GetUnitById(id)
        assert(b and b:GetArmy() == 3 and b:GetEntityId() == fake)
        local info = GetRolloverInfo()
        assert(info.blueprintId == 'unknown' and info.armyIndex == 2 and info.entityId == nil)
    )"));
    CHECK(osc::lua::blinky_box_unit(w.sim, fake->blip) == fake->blip);
    CHECK(osc::lua::blinky_box_unit(w.sim, w.blip(*w.foe)) == w.foe->entity_id());
    w.focus(2);
    CHECK(w.check("assert(GetUnitById(fake) == nil, 'its own army holds no fake of it')"));
}
