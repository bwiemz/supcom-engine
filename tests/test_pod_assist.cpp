#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/bone_data.hpp"
#include "sim/saved_game.hpp"
#include "sim/sim_state.hpp"
#include "sim/sim_snapshot.hpp"
#include "sim/transport_slots.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "support/target_bones.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using osc::f32;
using osc::sim::CommandType;
using osc::sim::PodPhase;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::sim::UnitState;
using osc::test::tick_until;

namespace {

osc::sim::BoneData host_skeleton() {
    osc::sim::BoneData skeleton;
    skeleton.bones.push_back({"root", {}, {}, -1, {}, {}});
    for (const auto& [name, x] : {std::pair{"AttachSpecial01", 0.5f}, {"AttachSpecial02", -0.5f}}) {
        osc::sim::BoneInfo point;
        point.name = name;
        point.parent_index = 0;
        point.local_position = point.world_position = {x, 2.0f, 0.0f};
        skeleton.bones.push_back(point);
    }
    skeleton.index_names();
    return skeleton;
}

struct World {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};
    osc::sim::BoneData skeleton = host_skeleton();

    World() {
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 3;
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        std::vector<osc::u16> heights(static_cast<size_t>(257) * 257, 1280);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_game_setup(game);
        lua_State* L = state.raw();
        const char* air = " Air = {CanFly = true, MaxAirspeed = 12, KMove = 0.8, KMoveDamping = 2,"
                          " StartTurnDistance = 5, AutoLandTime = 0},"
                          " Physics = {MotionType = 'RULEUMT_Air', MaxSpeed = 12, Elevation = 2},"
                          " Transport = {AirClass = true, TransportClass = 5},"
                          " Economy = {BuildRate = 5, MaxBuildDistance = 3},"
                          " AI = {GuardScanRadius = 10, InitialAutoMode = true}}";
        for (const std::string& bp : {
                 std::string("{BlueprintId = 'pod', Categories = {'AIR', 'MOBILE', 'POD',"
                             " 'REPAIR', 'RECLAIM', 'ENGINEER'}, Defense = {MaxHealth = 100},"
                             " SizeX = 1, SizeZ = 1, Footprint = {SizeX = 1, SizeZ = 1},") +
                     air,
                 std::string("{BlueprintId = 'drone', Categories = {'AIR', 'MOBILE', "
                             "'STATIONASSISTPOD', 'REPAIR', 'RECLAIM', 'ENGINEER'},"
                             " Defense = {MaxHealth = 100}, SizeX = 1, SizeZ = 1,"
                             " Footprint = {SizeX = 1, SizeZ = 1},") +
                     air,
                 std::string("{BlueprintId = 'hive', Categories = {'STRUCTURE', "
                             "'STATIONASSISTPOD', 'REPAIR', 'ENGINEER'},"
                             " Defense = {MaxHealth = 500}, SizeX = 2, SizeZ = 2,"
                             " Footprint = {SizeX = 2, SizeZ = 2},"
                             " Physics = {MotionType = 'RULEUMT_None'},"
                             " Economy = {BuildRate = 15, MaxBuildDistance = 15},"
                             " AI = {GuardScanRadius = 15, InitialAutoMode = true}}"),
                 std::string("{BlueprintId = 'host', Categories = {'LAND', 'MOBILE', "
                             "'PODSTAGINGPLATFORM'}, Defense = {MaxHealth = 1000},"
                             " SizeX = 1, SizeZ = 1, Footprint = {SizeX = 1, SizeZ = 1},"
                             " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 1}}"),
                 std::string("{BlueprintId = 'tank', Categories = {'LAND', 'MOBILE'},"
                             " Defense = {MaxHealth = 100}, SizeX = 1, SizeZ = 1,"
                             " Footprint = {SizeX = 1, SizeZ = 1},"
                             " Physics = {MotionType = 'RULEUMT_Land', MaxSpeed = 1}}"),
             }) {
            REQUIRE(state.do_string("return " + bp).ok());
            store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
            lua_pop(L, 1);
        }
        store.expose_to_lua(L);
        REQUIRE(state
                    .do_string("Plain = setmetatable({}, {__index = moho.unit_methods})"
                               " Plain.__index = Plain")
                    .ok());
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        for (const char* id : {"pod", "drone", "hive", "host", "tank"}) {
            lua_pushstring(L, id);
            lua_getglobal(L, "Plain");
            lua_rawset(L, -3);
        }
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0);
    }

    Unit& make(const char* bp, f32 x, f32 z) {
        REQUIRE(state
                    .do_string("made = CreateUnit('" + std::string(bp) + "', 1, " +
                               std::to_string(x) + ", 10, " + std::to_string(z) + ")")
                    .ok());
        Unit* found = nullptr;
        sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
            if (!found || e.entity_id() > found->entity_id()) {
                found = &static_cast<Unit&>(e);
            }
        });
        REQUIRE(found);
        REQUIRE(found->blueprint_id() == bp);
        lua_settop(state.raw(), 0);
        return *found;
    }

    Unit& host(f32 x, f32 z) {
        Unit& h = make("host", x, z);
        h.set_bone_data(&skeleton);
        return h;
    }

    Unit& pod(Unit& host, const osc::sim::Vector3& at, const char* bp = "pod") {
        Unit& p = make(bp, at.x, at.z);
        p.set_position(at);
        p.set_creator_id(host.entity_id());
        return p;
    }

    osc::sim::Vector3 bone(const Unit& host, int index) const {
        const auto& b = skeleton.bones[static_cast<size_t>(index)].local_position;
        return {host.position().x + b.x, host.position().y + b.y, host.position().z + b.z};
    }

    static const UnitCommand* assist(const Unit& u) {
        for (const UnitCommand& c : u.command_queue()) {
            if (c.type == CommandType::AssistCommander) {
                return &c;
            }
        }
        return nullptr;
    }
};

} // namespace

TEST_CASE("A POD or STATIONASSISTPOD with no order is given an AssistCommander at the end of its "
          "motion tick, numbered as the sim's",
          "[pod_assist]") {
    const std::string bp = GENERATE("pod", "drone", "hive", "tank");
    CAPTURE(bp);
    World w;
    Unit& u = w.make(bp.c_str(), 100.0f, 100.0f);
    w.sim.tick();
    const UnitCommand* cmd = World::assist(u);
    if (bp == "tank") {
        CHECK_FALSE(cmd);
        return;
    }
    REQUIRE(cmd);
    CHECK(u.command_queue().size() == 1);
    CHECK(cmd->command_id == 0x80000000u);
    CHECK(osc::sim::moho_command_number(*cmd) == 29);
}

TEST_CASE("A pod with an order is given no AssistCommander; once the order is done it is",
          "[pod_assist]") {
    const bool ordered = GENERATE(false, true);
    CAPTURE(ordered);
    World w;
    Unit& host = w.host(100.0f, 100.0f);
    Unit& pod = w.pod(host, w.bone(host, 1));
    if (ordered) {
        UnitCommand move;
        move.type = CommandType::Move;
        move.target_pos = {110.0f, 10.0f, 100.0f};
        CHECK(w.sim.route_command({pod.entity_id()}, move, true) == 0x80000000u);
    }
    w.sim.tick();
    CHECK(static_cast<bool>(World::assist(pod)) == !ordered);
    if (ordered) {
        tick_until([&] { w.sim.tick(); }, "the pod is given its AssistCommander", 300,
                   [&] { return World::assist(pod) != nullptr; });
        CHECK(World::assist(pod)->command_id == 0x80000001u);
    }
}

TEST_CASE("A mobile pod whose creator is gone dies as its AssistCommander comes up",
          "[pod_assist]") {
    const bool creator = GENERATE(false, true);
    CAPTURE(creator);
    World w;
    Unit& host = w.host(100.0f, 100.0f);
    Unit& pod = w.make("pod", 120.0f, 100.0f);
    if (creator) {
        pod.set_creator_id(host.entity_id());
    }
    const osc::sim::EntityId id = pod.entity_id();
    const auto dead = [&] {
        const osc::sim::Entity* e = w.sim.entity_registry().find(id);
        return !e || e->destroyed() || static_cast<const Unit*>(e)->is_dying();
    };
    w.sim.tick();
    CHECK_FALSE(dead());
    w.sim.tick();
    CHECK(dead() == !creator);
}

TEST_CASE("A pod on its host's AttachSpecial bone is taken aboard as its AssistCommander comes up, "
          "and looks for its host's work every 9 ticks",
          "[pod_assist]") {
    World w;
    Unit& host = w.host(100.0f, 100.0f);
    Unit& pod = w.pod(host, w.bone(host, 1));
    w.sim.tick();
    CHECK(pod.transport_id() == osc::sim::EntityId());
    w.sim.tick();
    REQUIRE(pod.transport_id() == host.entity_id());
    CHECK(pod.has_unit_state(UnitState::AssistingCommander));
    CHECK(World::assist(pod)->pod_phase == PodPhase::Complete);
    const osc::sim::TransportSlots* slots = host.built_transport_slots();
    REQUIRE(slots);
    REQUIRE(slots->slot_of(pod.entity_id()));
    CHECK(slots->slot_of(pod.entity_id())->bone == 1);
    for (int t = 0; t < 3; ++t) {
        w.sim.tick();
    }
    host.set_unit_state(UnitState::Enhancing, true);
    for (int t = 5; t < 11; ++t) {
        w.sim.tick();
        INFO("tick " << t + 1);
        REQUIRE(pod.transport_id() == host.entity_id());
    }
    w.sim.tick();
    CHECK(pod.transport_id() == osc::sim::EntityId());
    REQUIRE(pod.command_queue().size() == 2);
    const UnitCommand& task = pod.command_queue().front();
    CHECK(task.type == CommandType::Repair);
    CHECK(task.from_guard);
    CHECK(task.target_id == host.entity_id());
    CHECK(task.command_id == 0x80000000u);
    CHECK(World::assist(pod)->pod_phase == PodPhase::Preparing);
    CHECK(slots->slot_of(pod.entity_id()) == nullptr);
}

TEST_CASE("An order queued behind a docked pod's AssistCommander waits for its next look; one "
          "that clears the queue takes the pod off at once",
          "[pod_assist]") {
    const bool clear = GENERATE(false, true);
    CAPTURE(clear);
    World w;
    Unit& host = w.host(100.0f, 100.0f);
    Unit& pod = w.pod(host, w.bone(host, 1));
    w.sim.tick();
    w.sim.tick();
    REQUIRE(pod.transport_id() == host.entity_id());
    for (int t = 2; t < 5; ++t) {
        w.sim.tick();
    }
    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {100.0f, 10.0f, 120.0f};
    pod.push_command(move, clear);
    const int off = tick_until([&] { w.sim.tick(); }, "the pod leaves its host", 20,
                               [&] { return pod.transport_id() == osc::sim::EntityId(); });
    CHECK(off == (clear ? 1 : 7));
    CHECK_FALSE(World::assist(pod));
    CHECK_FALSE(pod.has_unit_state(UnitState::AssistingCommander));
    REQUIRE(pod.command_queue().size() == 1);
    CHECK(pod.command_queue().front().type == CommandType::Move);
    CHECK(pod.command_queue().front().begun);
}

TEST_CASE("A pod above its host's bone comes straight down to it and is taken aboard once within "
          "half a unit of it",
          "[pod_assist]") {
    World w;
    Unit& host = w.host(100.0f, 100.0f);
    const osc::sim::Vector3 bone = w.bone(host, 1);
    Unit& pod = w.pod(host, {bone.x, bone.y + 1.1f, bone.z});
    w.sim.tick();
    f32 last_gap = 2.0f;
    tick_until(
        [&] {
            const osc::sim::Vector3 at = pod.position();
            last_gap =
                std::sqrt((bone.z - at.z) * (bone.z - at.z) + (bone.y - at.y) * (bone.y - at.y) +
                          (bone.x - at.x) * (bone.x - at.x));
            w.sim.tick();
            if (pod.transport_id() == osc::sim::EntityId()) {
                CHECK(pod.position().x == bone.x);
                CHECK(pod.position().z == bone.z);
                CHECK(pod.position().y < at.y + 1e-6f);
                CHECK(pod.vert_event() == "Down");
                CHECK(pod.motion_horz() == Unit::MotionHorz::Stopped);
            }
        },
        "the pod is taken aboard", 200, [&] { return pod.transport_id() == host.entity_id(); });
    CHECK(last_gap < 0.5f);
}

TEST_CASE("A hive repairs a damaged ally in its scan radius as its AssistCommander comes up",
          "[pod_assist]") {
    const std::string tank = GENERATE("damaged", "unhurt", "far");
    CAPTURE(tank);
    World w;
    Unit& hive = w.make("hive", 100.0f, 100.0f);
    Unit& t = w.make("tank", tank == "far" ? 120.0f : 108.0f, 106.0f);
    if (tank != "unhurt") {
        t.set_health(50.0f);
    }
    w.sim.tick();
    REQUIRE(World::assist(hive));
    w.sim.tick();
    const bool repairs = tank == "damaged";
    REQUIRE(hive.command_queue().size() == (repairs ? 2u : 1u));
    if (repairs) {
        CHECK(hive.command_queue().front().type == CommandType::Repair);
        CHECK(hive.command_queue().front().target_id == t.entity_id());
        CHECK(hive.command_queue().front().from_guard);
    }
}

TEST_CASE("A pod sent to reclaim its host's target draws an aim point on a unit with target bones",
          "[pod_assist][targetpoints]") {
    const bool bones = GENERATE(false, true);
    CAPTURE(bones);
    const osc::sim::BoneData target_bones = osc::test::two_target_bones();
    World w;
    w.sim.random().set_mt19937(true);
    w.sim.random().seed(1);
    Unit& host = w.host(100.0f, 100.0f);
    Unit& t = w.make("tank", 104.0f, 100.0f);
    if (bones) {
        t.set_bone_data(&target_bones);
    }
    Unit& pod = w.pod(host, w.bone(host, 1));
    w.sim.tick();
    host.set_unit_state(UnitState::Reclaiming, true);
    host.set_focus_entity_id(t.entity_id());
    const osc::u64 drawn = w.sim.random().words_drawn();
    w.sim.tick();
    REQUIRE(pod.command_queue().size() == 2);
    CHECK(pod.command_queue().front().type == CommandType::Reclaim);
    CHECK(pod.command_queue().front().target_id == t.entity_id());
    CHECK(w.sim.random().words_drawn() - drawn == (bones ? 1u : 0u));
}

TEST_CASE("A game saved while a pod repairs its enhancing host loads and goes on as the original",
          "[pod_assist]") {
    World a;
    Unit& host = a.host(100.0f, 100.0f);
    Unit& pod = a.pod(host, {104.0f, 12.0f, 100.0f});
    host.set_unit_state(UnitState::Enhancing, true);
    a.sim.set_recording(true);
    tick_until([&] { a.sim.tick(); }, "the pod repairs its host", 20,
               [&] { return pod.command_queue().size() == 2; });
    REQUIRE(pod.has_unit_state(UnitState::AssistingCommander));
    REQUIRE(World::assist(pod)->pod_phase == PodPhase::Preparing);
    const osc::sim::SavedGame save = osc::sim::save_game(a.sim, "pod");
    REQUIRE_FALSE(save.snapshot.empty());
    World b;
    b.make("host", 100.0f, 100.0f);
    b.make("pod", 104.0f, 100.0f);
    const std::string err = osc::sim::load_snapshot(b.sim, save.snapshot);
    INFO(err);
    REQUIRE(err.empty());
    for (int t = 0; t < 20; ++t) {
        a.sim.tick();
        b.sim.tick();
        INFO("tick " << t);
        REQUIRE(b.sim.compute_sync_checksum() == a.sim.compute_sync_checksum());
    }
}

TEST_CASE("A docked pod takes its host's layer in its motion tick, and Air again as it leaves",
          "[pod_assist]") {
    World w;
    Unit& host = w.host(100.0f, 100.0f);
    Unit& pod = w.pod(host, w.bone(host, 1));
    w.sim.tick();
    w.sim.tick();
    REQUIRE(pod.transport_id() == host.entity_id());
    CHECK(pod.vert_event() == "Bottom");
    CHECK(pod.layer() == "Land");
    w.sim.tick();
    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {100.0f, 10.0f, 120.0f};
    pod.push_command(move, true);
    w.sim.tick();
    REQUIRE(pod.transport_id() == osc::sim::EntityId());
    CHECK(pod.layer() == "Air");
}
