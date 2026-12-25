#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/footprint.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "renderer/command_graph_renderer.hpp"
#include "renderer/input_handler.hpp"
#include "sim/army_brain.hpp"
#include "sim/formation.hpp"
#include "sim/manipulator.hpp"
#include "sim/replay.hpp"
#include "sim/script_class.hpp"
#include "sim/sim_callback_queue.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "sim/world_snapshot.hpp"
#include "support/builder.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using osc::sim::CommandType;
using osc::sim::EntityId;
using osc::sim::SimCallbackEntry;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::test::tick_until;

namespace {

struct World {
    lua_State* L = lua_open();
    std::unique_ptr<SimState> sim = std::make_unique<SimState>(L, nullptr);

    World() {
        std::vector<osc::u16> heights(129 * 129, 1000);
        osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
        sim->set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim->build_pathfinding_grid();
        sim->add_army("ARMY_1", "ARMY_1");
        sim->add_army("ARMY_2", "ARMY_2");
        sim->set_fog_of_war("none");
        sim->set_victory_condition("sandbox");
    }
    ~World() {
        sim.reset();
        lua_close(L);
    }

    Unit& walker(osc::f32 x, osc::f32 z, int army = 0) {
        auto u = std::make_unique<Unit>();
        u->set_army(army);
        u->set_max_speed(5.0f);
        u->set_position({x, 0.0f, z});
        u->set_max_health(100.0f);
        u->set_health(100.0f);
        Unit::Drive drive;
        drive.max_accel = 50.0f;
        u->set_drive(drive);
        u->add_command_cap("RULEUCC_Patrol");
        auto* raw = u.get();
        sim->entity_registry().register_entity(std::move(u));
        return *raw;
    }

    void order(const std::vector<EntityId>& ids, CommandType type, osc::f32 x, osc::f32 z,
               bool clear = true, EntityId target = {}) {
        UnitCommand c;
        c.type = type;
        c.target_pos = {x, 0.0f, z};
        c.target_id = target;
        sim->set_human_input_active(true);
        sim->route_player_command(ids, c, clear);
        sim->set_human_input_active(false);
    }

    void ticks(int n) {
        for (int i = 0; i < n; ++i) {
            sim->tick();
        }
    }
};

SimCallbackEntry retarget(osc::u32 command, std::vector<EntityId> units, osc::f32 x, osc::f32 z) {
    SimCallbackEntry cb;
    cb.func_name = osc::sim::kSetCommandTargetCallback;
    cb.args["Command"] = static_cast<double>(command);
    cb.args["X"] = static_cast<double>(x);
    cb.args["Y"] = 0.0;
    cb.args["Z"] = static_cast<double>(z);
    cb.unit_ids = std::move(units);
    return cb;
}

osc::f32 distance(const Unit& u, osc::f32 x, osc::f32 z) {
    return std::hypot(u.position().x - x, u.position().z - z);
}

} // namespace

TEST_CASE("Moving an order's target sends every unit given it there", "[order_edit]") {
    World w;
    Unit& a = w.walker(10, 10);
    Unit& b = w.walker(10, 20);
    w.order({a.entity_id(), b.entity_id()}, CommandType::Move, 100, 15);
    w.ticks(2);
    REQUIRE(a.command_queue().size() == 1);
    const osc::u32 id = a.command_queue().front().command_id;
    REQUIRE(b.command_queue().front().command_id == id);

    w.sim->submit_callback(retarget(id, {a.entity_id(), b.entity_id()}, 30, 90));
    CHECK(a.command_queue().front().target_pos.x == 100.0f);
    w.ticks(1);
    CHECK(a.command_queue().front().target_pos.x == 30.0f);
    CHECK(b.command_queue().front().target_pos.z == 90.0f);
    tick_until([&] { w.sim->tick(); }, "both units reach the moved target", 600,
               [&] { return distance(a, 30, 90) < 3.0f && distance(b, 30, 90) < 3.0f; });
}

TEST_CASE("Another army's player can't move an order", "[order_edit]") {
    World w;
    Unit& a = w.walker(10, 10);
    w.order({a.entity_id()}, CommandType::Move, 100, 15);
    w.ticks(2);
    const osc::u32 id = a.command_queue().front().command_id;
    w.sim->begin_command_sources();
    w.sim->set_command_source(1, 1, true); // source 1 commands army 1
    w.sim->schedule_callback(1, retarget(id, {a.entity_id()}, 30, 90));
    w.ticks(2);
    CHECK(a.command_queue().front().target_pos.x == 100.0f);
    w.sim->set_command_source(0, 1, true);
    w.sim->schedule_callback(1, retarget(id, {a.entity_id()}, 30, 90));
    w.ticks(2);
    CHECK(a.command_queue().front().target_pos.x == 30.0f);
}

TEST_CASE("A moved order's target is kept to the playable area", "[order_edit]") {
    World w;
    Unit& a = w.walker(10, 10);
    w.sim->set_playable_rect(0, 0, 64, 64);
    w.order({a.entity_id()}, CommandType::Move, 50, 50);
    w.ticks(2);
    w.sim->submit_callback(retarget(a.command_queue().front().command_id, {a.entity_id()}, 90, 20));
    w.ticks(1);
    CHECK(a.command_queue().front().target_pos.x == 64.0f);
    CHECK(a.command_queue().front().target_pos.z == 20.0f);
}

TEST_CASE("A replay moves the order as the game did", "[order_edit][replay]") {
    osc::sim::Replay replay;
    osc::sim::Vector3 played;
    {
        World w;
        Unit& a = w.walker(10, 10);
        w.sim->set_recording(true);
        w.order({a.entity_id()}, CommandType::Move, 100, 15);
        w.ticks(2);
        w.sim->submit_callback(
            retarget(a.command_queue().front().command_id, {a.entity_id()}, 30, 90));
        w.ticks(100);
        played = a.position();
        REQUIRE(osc::sim::Replay::deserialize(w.sim->recorded_replay().serialize(), replay));
    }
    World w;
    Unit& a = w.walker(10, 10);
    w.sim->queue_replay(replay);
    w.ticks(102);
    CHECK(a.position().x == played.x);
    CHECK(a.position().z == played.z);
    REQUIRE_FALSE(a.command_queue().empty());
    CHECK(a.command_queue().front().target_pos.z == 90.0f);
}

TEST_CASE("A moved patrol point stays moved, lap after lap", "[order_edit][patrol]") {
    World w;
    Unit& a = w.walker(10, 10);
    w.order({a.entity_id()}, CommandType::Patrol, 60, 10);
    w.order({a.entity_id()}, CommandType::Patrol, 60, 60, false);
    w.ticks(2);
    REQUIRE(a.command_queue().size() == 2);
    const osc::u32 second = a.command_queue()[1].command_id;
    w.sim->submit_callback(retarget(second, {a.entity_id()}, 10, 60));
    int visits = 0;
    bool near = false;
    bool old_point = false;
    for (int t = 0; t < 1200; ++t) {
        w.sim->tick();
        const bool now = distance(a, 10, 60) < 9.0f;
        visits += now && !near ? 1 : 0;
        near = now;
        old_point = old_point || distance(a, 60, 60) < 9.0f;
    }
    CHECK(visits >= 2);
    CHECK_FALSE(old_point);
    REQUIRE(a.command_queue().size() == 2);
    for (const UnitCommand& c : a.command_queue()) {
        if (c.command_id == second) {
            CHECK(c.target_pos.x == 10.0f);
            CHECK(c.target_pos.z == 60.0f);
        }
    }
}

TEST_CASE("An order on a unit moves to another unit of the same army", "[order_edit]") {
    World w;
    Unit& a = w.walker(10, 10);
    a.add_command_cap("RULEUCC_Guard");
    Unit& friend1 = w.walker(40, 10);
    Unit& friend2 = w.walker(40, 40);
    Unit& enemy = w.walker(60, 60, 1);
    w.order({a.entity_id()}, CommandType::Guard, 40, 10, true, friend1.entity_id());
    w.ticks(2);
    REQUIRE(a.command_queue().front().target_id == friend1.entity_id());
    const osc::u32 id = a.command_queue().front().command_id;

    SimCallbackEntry cb = retarget(id, {a.entity_id()}, 0, 0);
    cb.args["Target"] = static_cast<double>(enemy.entity_id().key());
    w.sim->submit_callback(cb);
    w.ticks(1);
    CHECK(a.command_queue().front().target_id == friend1.entity_id());

    cb.args["Target"] = static_cast<double>(friend2.entity_id().key());
    w.sim->submit_callback(cb);
    w.ticks(1);
    CHECK(a.command_queue().front().target_id == friend2.entity_id());
}

TEST_CASE("A moved build order snaps to its footprint, under way or not", "[order_edit]") {
    World w;
    const char* code = "__blueprints = { ueb0101 = { Footprint = { SizeX = 2, SizeZ = 2 } } }";
    REQUIRE(luaL_loadbuffer(w.L, code, std::strlen(code), "bp") == 0);
    REQUIRE(lua_pcall(w.L, 0, 0, 0) == 0);
    Unit& a = w.walker(10, 10);
    UnitCommand build;
    build.type = CommandType::BuildMobile;
    build.blueprint_id = "ueb0101";
    build.command_id = 5;
    build.target_pos = {60, 0, 60};
    UnitCommand stop;
    stop.type = CommandType::Move;
    stop.target_pos = {20, 0, 20};
    a.push_command(stop, true);
    a.push_command(build, false);
    w.sim->run_sim_callback(retarget(5, {a.entity_id()}, 30.3f, 40.6f));
    CHECK(a.command_queue()[1].target_pos.x == 30.0f);
    CHECK(a.command_queue()[1].target_pos.z == 41.0f);

    a.push_command(build, true);
    a.set_build_target_id(EntityId::of(99, 1));
    w.sim->run_sim_callback(retarget(5, {a.entity_id()}, 30, 40));
    CHECK(a.command_queue().front().target_pos.x == 30.0f);
}

TEST_CASE("An edit moves the newer of two orders the engine holds under one id", "[order_edit]") {
    World w;
    Unit& a = w.walker(10, 10);
    Unit& b = w.walker(10, 20);
    UnitCommand old;
    old.type = CommandType::Move;
    old.command_id = 7;
    old.serial = 3;
    old.target_pos = {50, 0, 50};
    a.push_command(old, true);
    UnitCommand newer = old;
    newer.serial = 9;
    b.push_command(newer, true);
    w.sim->run_sim_callback(retarget(7, {b.entity_id()}, 30, 40));
    CHECK(a.command_queue().front().target_pos.x == 50.0f);
    CHECK(b.command_queue().front().target_pos.x == 30.0f);
}

TEST_CASE("An order with no place is left alone", "[order_edit]") {
    World w;
    Unit& a = w.walker(10, 10);
    UnitCommand stop;
    stop.type = CommandType::Upgrade;
    stop.command_id = 3;
    a.push_command(stop, true);
    w.sim->run_sim_callback(retarget(3, {a.entity_id()}, 30, 30));
    CHECK(a.command_queue().front().target_pos.x == 0.0f);
}

namespace {

SimCallbackEntry removal(osc::u32 command, std::vector<EntityId> units) {
    SimCallbackEntry cb;
    cb.func_name = osc::sim::kRemoveCommandCallback;
    cb.args["Command"] = static_cast<double>(command);
    cb.unit_ids = std::move(units);
    return cb;
}

std::vector<osc::u32> ids_of(const Unit& u) {
    std::vector<osc::u32> ids;
    for (const UnitCommand& c : u.command_queue()) {
        ids.push_back(c.command_id);
    }
    return ids;
}

} // namespace

TEST_CASE("Taking an order off a queue leaves the orders either side", "[order_edit]") {
    World w;
    Unit& a = w.walker(10, 10);
    Unit& b = w.walker(10, 20);
    const std::vector<EntityId> both = {a.entity_id(), b.entity_id()};
    w.order(both, CommandType::Move, 60, 10);
    w.order(both, CommandType::Move, 60, 60, false);
    w.order(both, CommandType::Move, 10, 60, false);
    w.ticks(2);
    const auto before = ids_of(a);
    REQUIRE(before.size() == 3);
    w.sim->submit_callback(removal(before[1], both));
    w.ticks(1);
    CHECK(ids_of(a) == std::vector<osc::u32>{before[0], before[2]});
    CHECK(ids_of(b) == std::vector<osc::u32>{before[0], before[2]});
}

TEST_CASE("Taking off the order under way sends the unit on to the next", "[order_edit]") {
    World w;
    Unit& a = w.walker(10, 10);
    w.order({a.entity_id()}, CommandType::Move, 100, 10);
    w.order({a.entity_id()}, CommandType::Move, 10, 60, false);
    w.ticks(10);
    const auto before = ids_of(a);
    REQUIRE(before.size() == 2);
    w.sim->submit_callback(removal(before[0], {a.entity_id()}));
    tick_until([&] { w.sim->tick(); }, "the unit reaches the next order's point", 300,
               [&] { return distance(a, 10, 60) < 3.0f; });
    CHECK(a.position().x < 40.0f);
}

TEST_CASE("Another army's player can't take an order off", "[order_edit]") {
    World w;
    Unit& a = w.walker(10, 10);
    w.order({a.entity_id()}, CommandType::Move, 100, 10);
    w.ticks(2);
    const auto before = ids_of(a);
    w.sim->begin_command_sources();
    w.sim->set_command_source(1, 1, true); // source 1 commands army 1
    w.sim->schedule_callback(1, removal(before[0], {a.entity_id()}));
    w.ticks(2);
    CHECK(ids_of(a) == before);
    w.sim->set_command_source(0, 1, true);
    w.sim->schedule_callback(1, removal(before[0], {a.entity_id()}));
    w.ticks(2);
    CHECK(ids_of(a).empty());
}

TEST_CASE("A factory's rally order can be taken off", "[order_edit]") {
    World w;
    Unit& f = w.walker(10, 10);
    UnitCommand rally;
    rally.type = CommandType::Move;
    rally.command_id = 8;
    f.add_rally_order(rally);
    rally.command_id = 9;
    f.add_rally_order(rally);
    w.sim->run_sim_callback(removal(8, {f.entity_id()}));
    REQUIRE(f.rally_orders().size() == 1);
    CHECK(f.rally_orders()[0].command_id == 9);
}

namespace {

struct Ui {
    osc::sim::WorldSnapshot world;
    osc::renderer::InputHandler input;
    std::vector<SimCallbackEntry> sent;

    explicit Ui(SimState& sim) {
        osc::sim::capture_world(sim, world);
        input.set_frame_view(osc::sim::FrameView(&world, &world, 1.0f));
        input.set_player_army(0);
        sim.set_local_callback_sink([this](SimCallbackEntry cb) { sent.push_back(std::move(cb)); });
    }
};

double number(const SimCallbackEntry& cb, const char* key) {
    return std::get<double>(cb.args.at(key));
}

} // namespace

TEST_CASE("Dragging a waypoint sends one SetCommandTarget, on release", "[order_edit][input]") {
    World w;
    Unit& a = w.walker(10, 10);
    Unit& b = w.walker(10, 20);
    w.order({a.entity_id(), b.entity_id()}, CommandType::Move, 100, 15);
    w.ticks(2);
    const osc::u32 id = a.command_queue().front().command_id;
    Ui ui(*w.sim);
    REQUIRE(ui.input.begin_order_drag(id));
    for (osc::f32 x : {90.0f, 70.0f, 50.0f}) {
        ui.input.drag_order_to(*w.sim, x, 60);
        CHECK(ui.sent.empty());
        REQUIRE(ui.input.order_drag());
        CHECK(ui.input.order_drag()->at.x == x);
        CHECK(ui.input.order_drag()->held);
    }
    const auto sent = ui.input.release_order_drag(*w.sim, 30, 90);
    REQUIRE(ui.sent.size() == 1);
    CHECK(ui.sent[0].func_name == osc::sim::kSetCommandTargetCallback);
    CHECK(number(ui.sent[0], "Command") == id);
    CHECK(number(ui.sent[0], "X") == 30.0);
    CHECK(number(ui.sent[0], "Z") == 90.0);
    CHECK(ui.sent[0].unit_ids == std::vector<EntityId>{a.entity_id(), b.entity_id()});
    REQUIRE(ui.input.order_drag());
    CHECK_FALSE(ui.input.order_drag()->held);
    CHECK_FALSE(ui.input.release_order_drag(*w.sim, 30, 90));
    CHECK(ui.sent.size() == 1);
}

TEST_CASE("A waypoint pressed and let go where it was sends nothing", "[order_edit][input]") {
    World w;
    Unit& a = w.walker(10, 10);
    w.order({a.entity_id()}, CommandType::Move, 100, 15);
    w.ticks(2);
    Ui ui(*w.sim);
    REQUIRE(ui.input.begin_order_drag(a.command_queue().front().command_id));
    CHECK_FALSE(ui.input.release_order_drag(*w.sim, 100, 15));
    CHECK(ui.sent.empty());
    CHECK_FALSE(ui.input.begin_order_drag(0));
    ui.input.set_player_army(-1);
    CHECK_FALSE(ui.input.begin_order_drag(a.command_queue().front().command_id));
}

TEST_CASE("A waypoint dragged out of the No Rush zone is not sent", "[order_edit][input][norush]") {
    struct Case {
        const char* what;
        osc::f32 x;
        bool no_rush;
        bool sent;
    };
    const Case cases[] = {
        {"with no No Rush", 50.0f, false, true},
        {"in the zone", 30.0f, true, true},
        {"out of it", 50.0f, true, false},
    };
    for (const Case& c : cases) {
        World w;
        Unit& a = w.walker(10, 10);
        w.sim->get_army(0)->set_start_position({10.0f, 0.0f, 10.0f});
        w.order({a.entity_id()}, CommandType::Move, 40, 10);
        w.ticks(2);
        if (c.no_rush) {
            w.sim->set_no_rush(300.0f, 30.0f);
        }
        Ui ui(*w.sim);
        REQUIRE(ui.input.begin_order_drag(a.command_queue().front().command_id));
        ui.input.drag_order_to(*w.sim, c.x, 10);
        INFO(c.what);
        CHECK(ui.input.release_order_drag(*w.sim, c.x, 10).has_value() == c.sent);
        CHECK(ui.sent.size() == (c.sent ? 1u : 0u));
    }
}

TEST_CASE("A dragged load goes only onto a ferry beacon, a transport or an air staging platform",
          "[order_edit][input][transport]") {
    for (const auto& [category, sent] :
         {std::pair{"TRANSPORTATION", true}, std::pair{"FERRYBEACON", true},
          std::pair{"AIRSTAGINGPLATFORM", true}, std::pair{"LAND", false}}) {
        World w;
        Unit& a = w.walker(10, 10);
        a.set_motion_type("RULEUMT_Land");
        a.add_command_cap("RULEUCC_CallTransport");
        Unit& first = w.walker(40, 10);
        first.add_category("TRANSPORTATION");
        first.add_command_cap("RULEUCC_Transport");
        Unit& other = w.walker(40, 50);
        other.add_category(category);
        w.order({a.entity_id()}, CommandType::TransportLoad, 40, 10, true, first.entity_id());
        w.ticks(2);
        REQUIRE_FALSE(a.command_queue().empty());
        Ui ui(*w.sim);
        REQUIRE(ui.input.begin_order_drag(a.command_queue().front().command_id));
        ui.input.drag_order_to(*w.sim, 40, 50);
        INFO(category);
        CHECK(ui.input.release_order_drag(*w.sim, 40, 50).has_value() == sent);
    }
}

TEST_CASE("An order on a unit is dropped on the nearest unit of its target's army",
          "[order_edit][input]") {
    World w;
    Unit& a = w.walker(10, 10);
    a.add_command_cap("RULEUCC_Guard");
    Unit& friend1 = w.walker(40, 10);
    Unit& friend2 = w.walker(40, 60);
    w.walker(50, 50, 1);
    w.order({a.entity_id()}, CommandType::Guard, 40, 10, true, friend1.entity_id());
    w.ticks(2);
    Ui ui(*w.sim);
    REQUIRE(ui.input.begin_order_drag(a.command_queue().front().command_id));
    ui.input.drag_order_to(*w.sim, 50, 52);
    CHECK(ui.input.order_drag()->at.x == 50.0f);
    REQUIRE(ui.input.release_order_drag(*w.sim, 50, 52));
    REQUIRE(ui.sent.size() == 1);
    CHECK(number(ui.sent[0], "Target") == static_cast<double>(friend2.entity_id().key()));
    CHECK(ui.sent[0].args.count("X") == 0);
}

TEST_CASE("A build dropped where it can't stand is not sent; elsewhere it snaps",
          "[order_edit][input]") {
    World w;
    Unit& a = w.walker(10, 10);
    a.add_category("ENGINEER");
    osc::test::make_builder(w.L, a, "uel0105", {"pgen"});
    UnitCommand build;
    build.type = CommandType::BuildMobile;
    build.blueprint_id = "pgen";
    build.target_pos = {30, 0, 30};
    w.sim->set_human_input_active(true);
    w.sim->route_player_command({a.entity_id()}, build, true);
    w.sim->set_human_input_active(false);
    w.ticks(1);
    const osc::u32 id = a.command_queue().front().command_id;
    Ui ui(*w.sim);
    osc::u32 moving = 0;
    osc::renderer::CommandModeHooks hooks;
    hooks.can_place = [&](osc::i32, const std::string& bp, osc::f32 x, osc::f32, osc::u32 m) {
        osc::sim::PlacementRules r;
        r.size_x = r.size_z = 2.0f;
        w.sim->placement_rules(bp, [&] { return r; });
        moving = m;
        return x < 50.0f;
    };
    ui.input.set_command_mode_hooks(std::move(hooks));
    REQUIRE(ui.input.begin_order_drag(id));
    ui.input.drag_order_to(*w.sim, 60.4f, 30);
    CHECK_FALSE(ui.input.order_drag()->valid);
    CHECK_FALSE(ui.input.release_order_drag(*w.sim, 60.4f, 30));
    CHECK(ui.sent.empty());

    REQUIRE(ui.input.begin_order_drag(id));
    ui.input.drag_order_to(*w.sim, 40.4f, 30.6f);
    CHECK(ui.input.order_drag()->valid);
    REQUIRE(ui.input.release_order_drag(*w.sim, 40.4f, 30.6f));
    CHECK(moving == id);
    REQUIRE(ui.sent.size() == 1);
    CHECK(number(ui.sent[0], "X") == 40.0);
    CHECK(number(ui.sent[0], "Z") == 31.0);
}

TEST_CASE("Shift+Ctrl and the right button over a waypoint take its order off",
          "[order_edit][input]") {
    World w;
    Unit& a = w.walker(10, 10);
    Unit& b = w.walker(10, 20);
    const std::vector<EntityId> both = {a.entity_id(), b.entity_id()};
    w.order(both, CommandType::Move, 60, 10);
    w.order(both, CommandType::Move, 60, 60, false);
    w.ticks(2);
    const osc::u32 second = a.command_queue()[1].command_id;
    osc::sim::WorldSnapshot world;
    osc::sim::capture_world(*w.sim, world);
    osc::renderer::InputHandler input;
    input.set_frame_view(osc::sim::FrameView(&world, &world, 1.0f));
    input.set_player_army(0);
    CHECK(input.removes_order(second, true, true));
    CHECK_FALSE(input.removes_order(second, true, false));
    CHECK_FALSE(input.removes_order(second, false, true));
    CHECK_FALSE(input.removes_order(0, true, true));
    REQUIRE(input.remove_order(*w.sim, second));
    w.ticks(1);
    CHECK(a.command_queue().size() == 1);
    CHECK(b.command_queue().size() == 1);
    input.set_player_army(-1);
    CHECK_FALSE(input.removes_order(a.command_queue()[0].command_id, true, true));
    CHECK_FALSE(input.remove_order(*w.sim, a.command_queue()[0].command_id));
}

TEST_CASE("Another army's orders shown on the graph can't be moved or taken off",
          "[order_edit][input]") {
    World w;
    Unit& theirs = w.walker(10, 10, 1);
    w.order({theirs.entity_id()}, CommandType::Move, 60, 10);
    w.ticks(2);
    const osc::u32 id = theirs.command_queue().front().command_id;
    Ui ui(*w.sim);
    ui.input.set_selected({theirs.entity_id()});
    CHECK_FALSE(ui.input.remove_order(*w.sim, id));
    REQUIRE(ui.input.begin_order_drag(id));
    ui.input.drag_order_to(*w.sim, 30, 30);
    CHECK_FALSE(ui.input.release_order_drag(*w.sim, 30, 30));
    CHECK(ui.sent.empty());
}

TEST_CASE("A dragged waypoint draws its order's legs to where it is", "[order_edit][renderer]") {
    osc::sim::WorldSnapshot world;
    for (osc::u32 id : {1u, 2u}) {
        osc::sim::EntityRecord e;
        e.id = EntityId::of(id, 1);
        e.army = 0;
        e.is_unit = true;
        e.command_offset = static_cast<osc::u32>(world.commands.size());
        e.command_count = 1;
        osc::sim::CommandRecord move;
        move.type = CommandType::Move;
        move.command_id = 7;
        move.target_pos = {static_cast<osc::f32>(40 + 20 * (id - 1)), 0, 50};
        world.commands.push_back(move);
        world.entities.push_back(e);
    }
    osc::renderer::CommandGraphStyle style;
    auto paths = osc::renderer::command_graph_paths(
        osc::sim::FrameView(&world, &world, 1.0f), nullptr, 0, [&](CommandType) { return &style; });
    osc::renderer::preview_paths(paths, 7, {80, 0, 20});
    CHECK(paths[0].chain[1].x == 70.0f);
    CHECK(paths[1].chain[1].x == 90.0f);
    CHECK(paths[1].chain[1].z == 20.0f);
    CHECK(osc::renderer::command_graph_nodes(paths)[0].position.x == 80.0f);
}

TEST_CASE("A click on an earlier move's waypoint makes the moves from it a patrol",
          "[order_edit][input][patrol]") {
    World w;
    Unit& a = w.walker(10, 10);
    Unit& b = w.walker(10, 20);
    const std::vector<EntityId> both = {a.entity_id(), b.entity_id()};
    w.order(both, CommandType::Move, 60, 10);
    w.order(both, CommandType::Move, 60, 60, false);
    w.order(both, CommandType::Move, 10, 60, false);
    w.ticks(2);
    const auto ids = ids_of(a);
    REQUIRE(ids.size() == 3);
    Ui ui(*w.sim);
    ui.input.set_selected({a.entity_id(), b.entity_id()});
    CHECK(ui.input.moves_to_patrol(*w.sim, ids[2]).empty());
    REQUIRE(ui.input.moves_to_patrol(*w.sim, ids[1]) == std::vector<osc::u32>{ids[1], ids[2]});
    ui.input.restart_as_patrol(*w.sim, ids[1]);
    REQUIRE(ui.sent.size() == 2);
    CHECK(ui.sent[0].func_name == osc::sim::kSetCommandTypeCallback);
    CHECK(number(ui.sent[0], "Command") == ids[1]);
    CHECK(ui.sent[0].unit_ids == both);
    w.sim->set_local_callback_sink(nullptr);
    for (const SimCallbackEntry& cb : ui.sent) {
        w.sim->submit_callback(cb);
    }
    w.ticks(1);
    for (const Unit* u : {&a, &b}) {
        REQUIRE(u->command_queue().size() == 3);
        CHECK(u->command_queue()[0].type == CommandType::Move);
        CHECK(u->command_queue()[1].type == CommandType::Patrol);
        CHECK(u->command_queue()[2].type == CommandType::Patrol);
    }
    w.ticks(600);
    CHECK(a.command_queue().size() == 2);
    CHECK(a.command_queue().front().type == CommandType::Patrol);
}

TEST_CASE("A queue with more than moves, or not holding the waypoint, starts no patrol",
          "[order_edit][input][patrol]") {
    World w;
    Unit& a = w.walker(10, 10);
    Unit& b = w.walker(10, 20);
    w.order({a.entity_id(), b.entity_id()}, CommandType::Move, 60, 10);
    w.order({a.entity_id()}, CommandType::Move, 60, 60, false);
    w.order({b.entity_id()}, CommandType::Patrol, 60, 60, false);
    w.ticks(2);
    const osc::u32 first = a.command_queue()[0].command_id;
    Ui ui(*w.sim);
    ui.input.set_selected({a.entity_id()});
    CHECK(ui.input.moves_to_patrol(*w.sim, first).size() == 2);
    ui.input.set_selected({a.entity_id(), b.entity_id()});
    CHECK(ui.input.moves_to_patrol(*w.sim, first).empty());
    ui.input.set_selected({a.entity_id()});
    CHECK(ui.input.moves_to_patrol(*w.sim, b.command_queue()[1].command_id).empty());
    CHECK(ui.input.restart_as_patrol(*w.sim, b.command_queue()[1].command_id).empty());
    CHECK(ui.sent.empty());
}

namespace {

struct CursorText {
    std::string text;
    std::string color;
    osc::f32 x = 0;
    osc::f32 y = 0;
    osc::f32 seconds = 0;
    bool flash = false;
};

void hear_cursor_text(osc::renderer::InputHandler& input, std::vector<CursorText>& heard) {
    osc::renderer::CommandModeHooks hooks;
    hooks.start_cursor_text = [&heard](osc::f32 x, osc::f32 y, const char* text, const char* color,
                                       osc::f32 seconds, bool flash) {
        heard.push_back({text, color, x, y, seconds, flash});
    };
    hooks.stop_cursor_text = [&heard] { heard.push_back({}); };
    input.set_command_mode_hooks(std::move(hooks));
}

} // namespace

TEST_CASE("Over a waypoint that starts a patrol the cursor text says which click does it",
          "[order_edit][input][patrol]") {
    World w;
    Unit& a = w.walker(10, 10);
    Unit& b = w.walker(10, 20);
    const std::vector<EntityId> both = {a.entity_id(), b.entity_id()};
    w.order(both, CommandType::Move, 60, 10);
    w.order(both, CommandType::Move, 60, 60, false);
    w.order(both, CommandType::Move, 10, 60, false);
    w.ticks(2);
    const auto ids = ids_of(a);
    REQUIRE(ids.size() == 3);
    Ui ui(*w.sim);
    std::vector<CursorText> heard;
    hear_cursor_text(ui.input, heard);
    ui.input.set_selected({a.entity_id(), b.entity_id()});
    osc::renderer::CommandMode order;
    order.mode = "order";
    order.name = "RULEUCC_Move";

    ui.input.set_hovered_command(ids[1]);
    ui.input.world_mouse_event(*w.sim, {}, 300, 200);
    CHECK(ui.input.converts_to_patrol());
    ui.input.world_mouse_event(*w.sim, order, 310, 210);
    ui.input.set_hovered_command(ids[2]);
    ui.input.world_mouse_event(*w.sim, {}, 320, 220);
    CHECK_FALSE(ui.input.converts_to_patrol());
    ui.input.set_hovered_command(0);
    ui.input.world_mouse_event(*w.sim, {}, 330, 230);

    REQUIRE(heard.size() == 4);
    CHECK(heard[0].text == "<LOC Engine0010>Right-click to convert moves into patrol");
    CHECK(heard[0].color == "ffffffff");
    CHECK(heard[0].x == 300.0f);
    CHECK(heard[0].y == 200.0f);
    CHECK(heard[0].seconds == -1.0f);
    CHECK_FALSE(heard[0].flash);
    CHECK(heard[1].text == "<LOC Engine0009>Left-click to convert moves into patrol");
    CHECK(heard[1].x == 310.0f);
    CHECK(heard[2].text.empty());
    CHECK(heard[3].text.empty());
}

TEST_CASE("A right button pressed on a waypoint that starts a patrol starts it when let go",
          "[order_edit][input][patrol]") {
    World w;
    Unit& a = w.walker(10, 10);
    w.order({a.entity_id()}, CommandType::Move, 60, 10);
    w.order({a.entity_id()}, CommandType::Move, 60, 60, false);
    w.order({a.entity_id()}, CommandType::Move, 10, 60, false);
    w.ticks(2);
    const auto ids = ids_of(a);
    REQUIRE(ids.size() == 3);
    Ui ui(*w.sim);
    std::vector<CursorText> heard;
    hear_cursor_text(ui.input, heard);
    ui.input.set_selected({a.entity_id()});

    ui.input.set_hovered_command(ids[1]);
    ui.input.world_mouse_event(*w.sim, {}, 400, 250);
    ui.input.right_press(*w.sim, 60, 60, false);
    CHECK(ui.sent.empty());
    CHECK(heard.size() == 1);

    ui.input.set_hovered_command(0);
    ui.input.world_mouse_event(*w.sim, {}, 500, 300);
    heard.clear();
    CHECK(ui.input.right_release(*w.sim).empty());
    CHECK(w.sim->queues_with_pending().empty());
    REQUIRE(ui.sent.size() == 2);
    CHECK(ui.sent[0].func_name == osc::sim::kSetCommandTypeCallback);
    CHECK(number(ui.sent[0], "Command") == ids[1]);
    CHECK(number(ui.sent[1], "Command") == ids[2]);
    REQUIRE(heard.size() == 1);
    CHECK(heard[0].text == "<LOC Engine0012>Patrol Initiated to location!");
    CHECK(heard[0].color == "ff00ff00");
    CHECK(heard[0].x == 400.0f);
    CHECK(heard[0].y == 250.0f);
    CHECK(heard[0].seconds == 3.0f);
    CHECK(heard[0].flash);
}

TEST_CASE(
    "A right button let go on a waypoint that starts a patrol, but pressed off it, orders a move",
    "[order_edit][input][patrol]") {
    World w;
    Unit& a = w.walker(10, 10);
    w.order({a.entity_id()}, CommandType::Move, 60, 10);
    w.order({a.entity_id()}, CommandType::Move, 60, 60, false);
    w.order({a.entity_id()}, CommandType::Move, 10, 60, false);
    w.ticks(2);
    const auto ids = ids_of(a);
    REQUIRE(ids.size() == 3);
    Ui ui(*w.sim);
    ui.input.set_selected({a.entity_id()});
    // The last waypoint starts none
    for (const osc::u32 pressed_on : {0u, ids[2]}) {
        ui.input.set_hovered_command(pressed_on);
        ui.input.world_mouse_event(*w.sim, {}, 300, 200);
        ui.input.right_press(*w.sim, 10, 60, true);
        ui.input.set_hovered_command(ids[1]);
        ui.input.world_mouse_event(*w.sim, {}, 400, 250);
        const auto issued = ui.input.right_release(*w.sim);
        CHECK(ui.sent.empty());
        REQUIRE(issued.size() == 1);
        CHECK(issued[0].type == "Move");
        CHECK(issued[0].position.x == 10.0f);
    }
}

TEST_CASE("A Move order click on a waypoint that starts a patrol makes it one and issues nothing",
          "[order_edit][input][patrol]") {
    World w;
    Unit& a = w.walker(10, 10);
    a.add_command_cap("RULEUCC_Move");
    w.order({a.entity_id()}, CommandType::Move, 60, 10);
    w.order({a.entity_id()}, CommandType::Move, 60, 60, false);
    w.order({a.entity_id()}, CommandType::Move, 10, 60, false);
    w.ticks(2);
    const auto ids = ids_of(a);
    REQUIRE(ids.size() == 3);
    Ui ui(*w.sim);
    std::vector<CursorText> heard;
    hear_cursor_text(ui.input, heard);
    ui.input.set_selected({a.entity_id()});
    osc::renderer::CommandMode move;
    move.mode = "order";
    move.name = "RULEUCC_Move";

    ui.input.set_hovered_command(ids[1]);
    ui.input.world_mouse_event(*w.sim, move, 400, 250);
    CHECK_FALSE(ui.input.click_in_command_mode(*w.sim, move, 60, 60, true));
    CHECK(w.sim->queues_with_pending().empty());
    REQUIRE(ui.sent.size() == 2);
    CHECK(ui.sent[0].func_name == osc::sim::kSetCommandTypeCallback);
    REQUIRE(heard.size() == 2);
    CHECK(heard[1].text == "<LOC Engine0012>Patrol Initiated to location!");
    CHECK(heard[1].x == 400.0f);
    CHECK(heard[1].y == 250.0f);

    ui.input.set_hovered_command(0);
    ui.input.world_mouse_event(*w.sim, move, 410, 250);
    const auto issued = ui.input.click_in_command_mode(*w.sim, move, 60, 60, true);
    REQUIRE(issued);
    CHECK(issued->type == "Move");
    CHECK_FALSE(w.sim->queues_with_pending().empty());
    CHECK(ui.sent.size() == 2);
    CHECK(heard.size() == 3);
}

TEST_CASE("Only a move is made a patrol, and only of the sender's units", "[order_edit][patrol]") {
    World w;
    Unit& a = w.walker(10, 10);
    a.add_weapon(std::make_unique<osc::sim::Weapon>());
    Unit& theirs = w.walker(10, 20, 1);
    w.order({a.entity_id()}, CommandType::Move, 60, 10);
    w.order({a.entity_id()}, CommandType::Attack, 60, 60, false);
    w.order({theirs.entity_id()}, CommandType::Move, 60, 60);
    w.ticks(2);
    const auto patrol = [](osc::u32 command, EntityId unit, CommandType type) {
        SimCallbackEntry cb;
        cb.func_name = osc::sim::kSetCommandTypeCallback;
        cb.args["Command"] = static_cast<double>(command);
        cb.args["Type"] = static_cast<double>(type);
        cb.unit_ids = {unit};
        return cb;
    };
    w.sim->begin_command_sources();
    w.sim->set_command_source(0, 1, true); // source 1 commands army 0
    w.sim->schedule_callback(
        1, patrol(a.command_queue()[1].command_id, a.entity_id(), CommandType::Patrol));
    w.sim->schedule_callback(
        1, patrol(a.command_queue()[0].command_id, a.entity_id(), CommandType::Attack));
    w.sim->schedule_callback(
        1, patrol(theirs.command_queue()[0].command_id, theirs.entity_id(), CommandType::Patrol));
    w.ticks(2);
    CHECK(a.command_queue()[0].type == CommandType::Move);
    CHECK(a.command_queue()[1].type == CommandType::Attack);
    CHECK(theirs.command_queue()[0].type == CommandType::Move);
    w.sim->schedule_callback(
        1, patrol(a.command_queue()[0].command_id, a.entity_id(), CommandType::Patrol));
    w.ticks(2);
    CHECK(std::any_of(a.command_queue().begin(), a.command_queue().end(),
                      [](const UnitCommand& c) { return c.type == CommandType::Patrol; }));
}

namespace {

osc::renderer::InputHandler formation_input(const std::vector<EntityId>& selected) {
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({selected.begin(), selected.end()});
    osc::renderer::CommandModeHooks hooks;
    hooks.formation_scripts = [](bool) {
        return std::vector<std::string>{"AttackFormation", "GrowthFormation"};
    };
    input.set_command_mode_hooks(hooks);
    return input;
}

UnitCommand pending_order(const SimState& sim, EntityId unit) {
    const auto queues = sim.queues_with_pending();
    const auto it = queues.find(unit);
    REQUIRE(it != queues.end());
    REQUIRE_FALSE(it->second.orders.empty());
    return it->second.orders.back();
}

} // namespace

TEST_CASE("A right button held moves the selection in formation, facing the drag",
          "[order_edit][input][formation]") {
    World w;
    Unit& a = w.walker(10, 10);
    Unit& b = w.walker(14, 10);
    auto input = formation_input({a.entity_id(), b.entity_id()});
    input.right_press(*w.sim, 60, 60, false);
    CHECK(w.sim->queues_with_pending().empty());
    input.right_drag(std::array<osc::f32, 2>{70, 60}, 0.3);
    input.right_drag(std::array<osc::f32, 2>{70, 60}, 0.3);
    REQUIRE(input.formation_drag());
    CHECK(input.formation_drag()->settled());
    input.right_release(*w.sim);
    for (const Unit* u : {&a, &b}) {
        const UnitCommand c = pending_order(*w.sim, u->entity_id());
        CHECK(c.type == CommandType::Move);
        CHECK(c.formation == "AttackFormation");
        CHECK(c.has_facing);
        CHECK(std::abs(c.facing - 3.14159265f / 2) < 1e-4f);
        CHECK(c.target_pos.x == 60.0f);
        CHECK(c.target_pos.z == 60.0f);
    }
    CHECK_FALSE(input.formation_drag());
}

TEST_CASE("In a campaign's cinematic a right button's drag drops its formation",
          "[order_edit][input][formation]") {
    // Moho's CFormation::UpdateOrientation resets the formation once its drag
    // moves on while gamemain.IsNISMode() says an NIS runs: let go, the move
    // has none.
    World w;
    Unit& a = w.walker(10, 10);
    Unit& b = w.walker(14, 10);
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({a.entity_id(), b.entity_id()});
    osc::renderer::CommandModeHooks hooks;
    hooks.formation_scripts = [](bool) {
        return std::vector<std::string>{"AttackFormation", "GrowthFormation"};
    };
    hooks.nis_mode = [] { return true; };
    input.set_command_mode_hooks(hooks);
    input.right_press(*w.sim, 60, 60, false);
    REQUIRE(input.formation_drag());
    input.right_drag(std::array<osc::f32, 2>{70, 60}, 0.3);
    input.right_drag(std::array<osc::f32, 2>{70, 60}, 0.3);
    CHECK_FALSE(input.formation_drag());
    input.right_release(*w.sim);
    const UnitCommand c = pending_order(*w.sim, a.entity_id());
    CHECK(c.type == CommandType::Move);
    CHECK(c.formation.empty());
}

TEST_CASE("A right click let go before the formation settles moves to the formation's slots",
          "[order_edit][input][formation]") {
    World w;
    Unit& a = w.walker(10, 10);
    Unit& b = w.walker(14, 10);
    auto input = formation_input({a.entity_id(), b.entity_id()});
    input.right_press(*w.sim, 60, 60, false);
    input.right_drag(std::array<osc::f32, 2>{70, 60}, 0.3);
    input.right_release(*w.sim);
    const UnitCommand c = pending_order(*w.sim, a.entity_id());
    CHECK(c.type == CommandType::Move);
    CHECK(c.formation == "AttackFormation");
    CHECK_FALSE(c.form_move);
}

TEST_CASE("A left press in a drag formation takes the next script, from then on",
          "[order_edit][input][formation]") {
    World w;
    Unit& a = w.walker(10, 10);
    Unit& b = w.walker(14, 10);
    auto input = formation_input({a.entity_id(), b.entity_id()});
    input.right_press(*w.sim, 12, 60, false);
    REQUIRE(input.cycle_formation());
    input.right_release(*w.sim);
    const UnitCommand c = pending_order(*w.sim, a.entity_id());
    CHECK(c.formation == "GrowthFormation");
    CHECK(c.has_facing);
    CHECK(std::abs(c.facing) < 1e-4f);
    input.right_press(*w.sim, 12, 60, false);
    REQUIRE(input.formation_drag());
    CHECK(input.formation_drag()->script == "GrowthFormation");
}

namespace {

/// Two units of army 0 at (10, 10) and (14, 10), selected, and an enemy at (60, 60)
struct GroupWorld : World {
    Unit& a = walker(10, 10);
    Unit& b = walker(14, 10);
    Unit& enemy = walker(60, 60, 1);
    osc::renderer::InputHandler input = formation_input({a.entity_id(), b.entity_id()});

    GroupWorld() {
        for (Unit* u : {&a, &b}) {
            u->set_motion_type("RULEUMT_Land");
            for (const char* cap : {"RULEUCC_Move", "RULEUCC_Attack", "RULEUCC_Guard"}) {
                u->add_command_cap(cap);
            }
            auto weapon = std::make_unique<osc::sim::Weapon>();
            weapon->fire_target_layer_caps = osc::sim::parse_layer_caps("Land");
            u->add_weapon(std::move(weapon));
        }
    }

    std::vector<EntityId> both() const { return {a.entity_id(), b.entity_id()}; }

    std::optional<osc::renderer::IssuedCommand> click(const char* cap, osc::f32 x, osc::f32 z,
                                                      bool ctrl = false) {
        osc::renderer::CommandMode mode;
        mode.mode = "order";
        mode.name = cap;
        return input.click_in_command_mode(*sim, mode, x, z, false, ctrl);
    }

    void settle() {
        input.right_drag(std::array<osc::f32, 2>{90, 60}, 0.3);
        input.right_drag(std::array<osc::f32, 2>{90, 60}, 0.3);
        REQUIRE(input.formation_drag());
        REQUIRE(input.formation_drag()->settled());
    }

    /// The orders given since the last call
    std::vector<osc::sim::ScheduledCommand> given() {
        const auto pending = sim->command_scheduler().pending();
        std::vector<osc::sim::ScheduledCommand> fresh(
            pending.begin() + static_cast<std::ptrdiff_t>(given_), pending.end());
        given_ = pending.size();
        return fresh;
    }

    std::size_t given_ = 0;
};

osc::f32 heading(osc::f32 dx, osc::f32 dz) {
    return std::atan2(dx, dz);
}

void no_formation_fits(osc::renderer::InputHandler& input) {
    osc::renderer::CommandModeHooks hooks;
    hooks.formation_scripts = [](bool) { return std::vector<std::string>{}; };
    input.set_command_mode_hooks(hooks);
}

} // namespace

TEST_CASE("A right button's attack on a unit carries the drag formation",
          "[order_edit][input][formation]") {
    GroupWorld w;
    for (const bool settled : {false, true}) {
        for (const bool ctrl : {false, true}) {
            CAPTURE(settled, ctrl);
            w.input.right_press(*w.sim, 60, 60, false, ctrl);
            REQUIRE(w.input.formation_drag());
            if (settled) {
                w.settle();
            }
            w.input.right_release(*w.sim);
            const auto given = w.given();
            REQUIRE(given.size() == 1);
            CHECK(given[0].unit_ids == w.both());
            const UnitCommand& c = given[0].command;
            CHECK(c.type == CommandType::Attack);
            CHECK(c.target_id == w.enemy.entity_id());
            CHECK(c.formation == "AttackFormation");
            CHECK(c.has_facing);
            CHECK(std::abs(c.facing - (settled ? heading(1, 0) : heading(48, 50))) < 1e-4f);
            CHECK_FALSE(c.form_move);
            // The recording and the network don't carry it (command_codec.cpp)
            CHECK_FALSE(c.form_attack);
        }
    }
    w.input.set_selected({w.a.entity_id()});
    w.input.right_press(*w.sim, 60, 60, false);
    w.input.right_release(*w.sim);
    CHECK(w.given().at(0).command.formation.empty());
}

TEST_CASE("A right button's guard held until its formation settles moves in it to the press",
          "[order_edit][input][formation][guard]") {
    GroupWorld w;
    Unit& ward = w.walker(40, 60);
    w.input.right_press(*w.sim, 40.25f, 60, false);
    REQUIRE(w.input.formation_drag());
    w.input.right_release(*w.sim);
    auto given = w.given();
    REQUIRE(given.size() == 1);
    CHECK(given[0].command.type == CommandType::Guard);
    CHECK(given[0].command.target_id == ward.entity_id());
    CHECK(given[0].command.formation.empty());

    w.input.right_press(*w.sim, 40.25f, 60, false);
    w.settle();
    const auto issued = w.input.right_release(*w.sim);
    REQUIRE(issued.size() == 1);
    CHECK(issued[0].type == "Move");
    given = w.given();
    REQUIRE(given.size() == 1);
    CHECK(given[0].unit_ids == w.both());
    const UnitCommand& c = given[0].command;
    CHECK(c.type == CommandType::Move);
    CHECK_FALSE(c.target_id);
    CHECK(c.target_pos.x == 40.25f);
    CHECK(c.formation == "AttackFormation");
    CHECK(c.form_move);
    CHECK(std::abs(c.facing - heading(1, 0)) < 1e-4f);
}

TEST_CASE("Ctrl makes a group's move a formation move on retail's exe, not on FAF's",
          "[order_edit][input][formation]") {
    for (const bool faf : {false, true}) {
        for (const bool ctrl : {false, true}) {
            CAPTURE(faf, ctrl);
            GroupWorld w;
            w.sim->set_faf_exe(faf);
            w.input.right_press(*w.sim, 30, 90, false, ctrl);
            w.input.right_release(*w.sim);
            const auto issued = w.click("RULEUCC_Move", 30, 90, ctrl);
            REQUIRE(issued);
            const auto given = w.given();
            REQUIRE(given.size() == 2);
            for (const auto& order : given) {
                CHECK(order.command.type == CommandType::Move);
                CHECK(order.command.formation == "AttackFormation");
                CHECK(std::abs(order.command.facing - heading(18, 80)) < 1e-4f);
                CHECK(order.command.form_move == (ctrl && !faf));
            }
        }
    }
}

TEST_CASE("A command mode's attack on a unit carries the formation chosen at the click",
          "[order_edit][input][formation]") {
    GroupWorld w;
    REQUIRE(w.click("RULEUCC_Attack", 60, 60));
    const auto given = w.given();
    REQUIRE(given.size() == 1);
    const UnitCommand& c = given[0].command;
    CHECK(c.type == CommandType::Attack);
    CHECK(c.target_id == w.enemy.entity_id());
    CHECK(c.formation == "AttackFormation");
    CHECK(std::abs(c.facing - heading(48, 50)) < 1e-4f);
    CHECK_FALSE(c.form_move);
}

TEST_CASE("A command mode's attack on the ground attack-moves in formation, as one with Ctrl",
          "[order_edit][input][formation]") {
    for (const bool faf : {false, true}) {
        for (const bool ctrl : {false, true}) {
            CAPTURE(faf, ctrl);
            GroupWorld w;
            w.sim->set_faf_exe(faf);
            Unit& holds = w.walker(12, 10);
            holds.set_motion_type("RULEUMT_Land");
            holds.add_command_cap("RULEUCC_Attack");
            holds.set_fire_state(1);
            w.input.set_selected({w.a.entity_id(), w.b.entity_id(), holds.entity_id()});
            REQUIRE(w.click("RULEUCC_Attack", 30, 90, ctrl));
            int moves = 0;
            int attacks = 0;
            for (const auto& order : w.given()) {
                const UnitCommand& c = order.command;
                CHECK(c.target_pos.x == 30.0f);
                CHECK(c.target_pos.z == 90.0f);
                if (c.type == CommandType::AggressiveMove) {
                    ++moves;
                    CHECK(order.unit_ids == w.both());
                    CHECK(c.formation == "AttackFormation");
                    CHECK(c.has_facing);
                    CHECK(c.form_move == ctrl);
                } else {
                    ++attacks;
                    CHECK(c.type == CommandType::Attack);
                    CHECK(order.unit_ids == std::vector<EntityId>{holds.entity_id()});
                    CHECK(c.formation.empty());
                }
            }
            CHECK(moves == 1);
            CHECK(attacks == 1);
        }
    }
}

TEST_CASE("A command mode's patrol carries a formation, facing the unit under the click",
          "[order_edit][input][formation][patrol]") {
    GroupWorld w;
    REQUIRE(w.click("RULEUCC_Patrol", 60.25f, 60, true));
    auto given = w.given();
    REQUIRE(given.size() == 2);
    for (const auto& order : given) {
        CHECK(order.command.type == CommandType::Patrol);
        CHECK(order.command.formation == "AttackFormation");
        CHECK(order.command.has_facing);
        CHECK(std::abs(order.command.facing - heading(48, 50)) < 1e-5f);
        CHECK_FALSE(order.command.form_move);
    }
    CHECK(given[0].command.target_pos.x == 12.0f);
    CHECK(given[1].command.target_pos.x == 60.25f);

    w.input.set_selected({w.a.entity_id()});
    REQUIRE(w.click("RULEUCC_Patrol", 30, 90));
    given = w.given();
    REQUIRE(given.size() == 2);
    CHECK(given[1].command.formation.empty());
}

TEST_CASE("A command mode's patrol goes to the point clicked, on a unit or not, and tells of "
          "both its orders",
          "[order_edit][input][formation][patrol]") {
    for (const osc::f32 z : {60.0f, 90.0f}) {
        CAPTURE(z);
        GroupWorld w;
        std::vector<osc::renderer::IssuedCommand> heard;
        osc::renderer::CommandModeHooks hooks;
        hooks.formation_scripts = [](bool) { return std::vector<std::string>{"AttackFormation"}; };
        hooks.issued = [&](const osc::renderer::IssuedCommand& c) { heard.push_back(c); };
        w.input.set_command_mode_hooks(hooks);
        const auto issued = w.click("RULEUCC_Patrol", 60, z);
        REQUIRE(issued);
        const auto given = w.given();
        REQUIRE(given.size() == 2);
        for (const auto& order : given) {
            CHECK(order.unit_ids == w.both());
            CHECK(order.command.type == CommandType::Patrol);
            CHECK_FALSE(order.command.target_id);
        }
        CHECK(given[0].command.target_pos.x == 12.0f);
        CHECK(given[1].command.target_pos.x == 60.0f);
        CHECK(given[1].command.target_pos.z == z);

        REQUIRE(heard.size() == 1);
        CHECK(heard[0].type == "Patrol");
        CHECK(heard[0].position.x == 12.0f);
        CHECK_FALSE(heard[0].target_id);
        CHECK(heard[0].clear);
        CHECK(heard[0].units == w.both());
        CHECK(issued->type == "Patrol");
        CHECK(issued->position.x == 60.0f);
        CHECK(issued->position.z == z);
        CHECK_FALSE(issued->target_id);
        CHECK_FALSE(issued->clear);
        CHECK(issued->units == w.both());
    }
}

TEST_CASE("A command mode's guard on the ground sends the mobile units, in a formation",
          "[order_edit][input][formation][guard]") {
    GroupWorld w;
    Unit& structure = w.walker(12, 14);
    structure.set_motion_type("RULEUMT_None");
    structure.add_command_cap("RULEUCC_Guard");
    w.input.set_selected({w.a.entity_id(), w.b.entity_id(), structure.entity_id()});
    const auto issued = w.click("RULEUCC_Guard", 30, 90);
    REQUIRE(issued);
    CHECK(issued->type == "Guard");
    CHECK(issued->units == w.both());
    const auto given = w.given();
    REQUIRE(given.size() == 1);
    CHECK(given[0].unit_ids == w.both());
    const UnitCommand& c = given[0].command;
    CHECK(c.type == CommandType::Guard);
    CHECK_FALSE(c.target_id);
    CHECK(c.target_pos.x == 30.0f);
    CHECK(c.formation == "AttackFormation");
    CHECK(c.has_facing);
    CHECK_FALSE(c.form_move);

    w.input.set_selected({w.a.entity_id()});
    REQUIRE(w.click("RULEUCC_Guard", 30, 90));
    CHECK(w.given().at(0).command.formation.empty());
    w.input.set_selected({structure.entity_id()});
    CHECK_FALSE(w.click("RULEUCC_Guard", 30, 90));
}

TEST_CASE("A group no formation fits is given no patrol and no guard on the ground",
          "[order_edit][input][formation]") {
    GroupWorld w;
    no_formation_fits(w.input);
    CHECK_FALSE(w.click("RULEUCC_Patrol", 30, 90));
    CHECK_FALSE(w.click("RULEUCC_Guard", 30, 90));
    CHECK(w.given().empty());
    CHECK(w.click("RULEUCC_Move", 30, 90));
    CHECK(w.click("RULEUCC_Attack", 30, 90));
    w.input.set_selected({w.a.entity_id()});
    CHECK(w.click("RULEUCC_Patrol", 30, 90));
    CHECK(w.click("RULEUCC_Guard", 30, 90));
    w.a.add_category("RALLYPOINT");
    w.b.add_category("RALLYPOINT");
    w.input.set_selected({w.a.entity_id(), w.b.entity_id()});
    CHECK(w.click("RULEUCC_Patrol", 30, 90));
}

namespace {

void attack_formation(lua_State* L) {
    const std::string chunk = "function import(path) return { AttackFormation = function() "
                              "return { { -5, 0, {}, 0, true }, { 5, 0, {}, 0, true } } end } "
                              "end function EntityCategoryContains() return true end";
    REQUIRE(luaL_loadbuffer(L, chunk.data(), chunk.size(), "formations") == 0);
    REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
}

} // namespace

TEST_CASE("The sim keeps a plain patrol or attack given a formation at its own place, moved or not",
          "[order_edit][input][formation]") {
    for (const char* cap : {"RULEUCC_Patrol", "RULEUCC_Attack"}) {
        CAPTURE(cap);
        GroupWorld w;
        attack_formation(w.L);
        const bool attack = std::string(cap) == "RULEUCC_Attack";
        REQUIRE(w.click(cap, 60, attack ? 60.0f : 90.0f));
        w.ticks(3);
        const auto check = [&] {
            for (const Unit* u : {&w.a, &w.b}) {
                REQUIRE_FALSE(u->command_queue().empty());
                for (const UnitCommand& c : u->command_queue()) {
                    CHECK(c.formation == "AttackFormation");
                    CHECK_FALSE(c.formed);
                    CHECK_FALSE(c.goal_prepared);
                    CHECK_FALSE(c.has_slot);
                }
            }
        };
        check();
        if (!attack) {
            w.sim->submit_callback(
                retarget(w.a.command_queue().back().command_id, w.both(), 90, 30));
            w.ticks(2);
            CHECK(w.a.command_queue().back().target_pos.x == 90.0f);
            check();
        }
    }
}

TEST_CASE("A guard of the ground given a formation takes places in it about its point, moved or "
          "not",
          "[order_edit][input][formation]") {
    GroupWorld w;
    attack_formation(w.L);
    osc::blueprints::UnitFootprints footprints;
    footprints.main.size_x = 1;
    footprints.main.size_z = 1;
    footprints.main.caps = osc::blueprints::occupancy::kLand;
    footprints.main.max_slope = 0.75f;
    for (Unit* u : {&w.a, &w.b}) {
        u->set_footprints(footprints);
        lua_newtable(w.L);
        u->set_lua_table_ref(luaL_ref(w.L, LUA_REGISTRYINDEX));
    }
    REQUIRE(w.click("RULEUCC_Guard", 60, 90));
    w.ticks(3);
    const auto check = [&](osc::f32 x, osc::f32 z) {
        std::vector<osc::sim::Vector3> places;
        for (const Unit* u : {&w.a, &w.b}) {
            REQUIRE(u->command_queue().size() == 1);
            const UnitCommand& c = u->command_queue().front();
            CHECK(c.formation == "AttackFormation");
            CHECK_FALSE(c.formed);
            REQUIRE(c.goal_prepared);
            places.push_back(c.prepared_goal);
        }
        CHECK(std::hypot(places[0].x - places[1].x, places[0].z - places[1].z) > 20);
        CHECK(std::abs((places[0].x + places[1].x) * 0.5f - x) <= 1);
        CHECK(std::abs((places[0].z + places[1].z) * 0.5f - z) <= 1);
    };
    check(60, 90);
    w.sim->submit_callback(retarget(w.a.command_queue().back().command_id, w.both(), 90, 30));
    w.ticks(8);
    CHECK(w.a.command_queue().back().target_pos.x == 90.0f);
    check(90, 30);
}

TEST_CASE("A drag formation's scripts are formations.lua's air or surface ones", "[formation]") {
    lua_State* L = lua_open();
    const std::string chunk = "function import(path) return { SurfaceFormations = { 'A', 'B' }, "
                              "AirFormations = { 'C' } } end";
    REQUIRE(luaL_loadbuffer(L, chunk.data(), chunk.size(), "formations") == 0);
    REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
    CHECK(osc::sim::formation_scripts(L, false) == std::vector<std::string>{"A", "B"});
    CHECK(osc::sim::formation_scripts(L, true) == std::vector<std::string>{"C"});
    CHECK(lua_gettop(L) == 0);
    lua_close(L);
}

TEST_CASE("A settled drag formation shows each unit's ghost in its slot, facing the drag",
          "[order_edit][input][formation]") {
    World w;
    Unit& a = w.walker(10, 10);
    Unit& b = w.walker(14, 10);
    osc::blueprints::UnitFootprints footprints;
    footprints.main.size_x = 1;
    footprints.main.size_z = 1;
    a.set_footprints(footprints);
    b.set_footprints(footprints);
    lua_State* L = lua_open();
    const std::string chunk = "function import(path) return { Line = function(units) return "
                              "{ { -1, 0, {}, 0, true }, { 1, 0, {}, 0, true } } end } end "
                              "function EntityCategoryContains() return true end";
    REQUIRE(luaL_loadbuffer(L, chunk.data(), chunk.size(), "formations") == 0);
    REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
    osc::renderer::InputHandler input;
    input.set_player_army(0);
    input.set_selected({a.entity_id(), b.entity_id()});
    osc::renderer::CommandModeHooks hooks;
    hooks.formation_scripts = [](bool) { return std::vector<std::string>{"Line"}; };
    hooks.formation_slots = [&](const std::vector<osc::sim::FormationMember>& units,
                                const std::string& script, osc::f32 facing) {
        osc::i32 max_size = 0;
        return osc::sim::plan_formation(
                   L, units,
                   [](lua_State* s, const osc::sim::FormationMember& u) {
                       osc::sim::push_entity_id(s, u.id);
                   },
                   script, facing, max_size)
            .slots;
    };
    input.set_command_mode_hooks(hooks);
    const auto sorted = [&](bool xs) {
        std::vector<osc::f32> v;
        for (const auto& g : input.formation_ghosts(*w.sim)) {
            v.push_back(std::round(xs ? g.position.x : g.position.z));
        }
        std::sort(v.begin(), v.end());
        return v;
    };

    input.right_press(*w.sim, 60, 60, false);
    input.right_drag(std::array<osc::f32, 2>{60, 70}, 0.3);
    CHECK(input.formation_ghosts(*w.sim).empty());
    input.right_drag(std::array<osc::f32, 2>{70, 60}, 0.3);
    REQUIRE(input.formation_ghosts(*w.sim).size() == 2);
    CHECK(std::abs(input.formation_ghosts(*w.sim)[0].heading - 3.14159265f / 2) < 1e-4f);
    CHECK(sorted(true) == std::vector<osc::f32>{60, 60});
    CHECK(sorted(false) == std::vector<osc::f32>{57, 63});
    input.right_drag(std::array<osc::f32, 2>{60, 50}, 0.1);
    CHECK(sorted(true) == std::vector<osc::f32>{57, 63});
    CHECK(sorted(false) == std::vector<osc::f32>{60, 60});
    input.right_release(*w.sim);
    CHECK(input.formation_ghosts(*w.sim).empty());
    lua_close(L);
}

TEST_CASE("Taking a guard off its queue takes the build it runs for the guard with it",
          "[order_edit][guard]") {
    const bool move_after = GENERATE(true, false);
    const bool by_count = GENERATE(false, true);
    World w;
    Unit& a = w.walker(10, 10);
    Unit& ward = w.walker(30, 10);
    UnitCommand own;
    own.type = CommandType::BuildMobile;
    own.blueprint_id = "ueb1101";
    own.target_pos = {40, 0, 40};
    own.command_id = 5;
    own.from_guard = true;
    UnitCommand guard;
    guard.type = CommandType::Guard;
    guard.target_id = ward.entity_id();
    guard.command_id = 5;
    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {60, 0, 60};
    move.command_id = 6;
    a.push_command(own, true);
    a.push_command(guard, false);
    if (move_after) {
        a.push_command(move, false);
    }
    SimCallbackEntry cb = removal(5, {a.entity_id()});
    if (by_count) {
        cb.func_name = osc::sim::kDecreaseCommandCountCallback;
        cb.args["Count"] = 1.0;
    }
    w.sim->run_sim_callback(cb);
    CHECK(ids_of(a) == (move_after ? std::vector<osc::u32>{6} : std::vector<osc::u32>{}));
}
