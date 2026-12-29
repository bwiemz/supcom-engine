// The checks of Moho's UNIT_IssueCommand and ProcessIssuedUnitCommand (faf-re sim/Sim.cpp).

#include <catch2/catch_test_macros.hpp>

#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/manipulator.hpp"
#include "sim/sim_state.hpp"
#include "sim/state_io.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"

extern "C" {
#include <lua.h>
}

#include <array>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using osc::sim::CommandType;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;

namespace {

struct IssueWorld {
    lua_State* L = lua_open();
    SimState sim{L, nullptr};

    IssueWorld() {
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
    }
    ~IssueWorld() { lua_close(L); }
    IssueWorld(const IssueWorld&) = delete;
    IssueWorld& operator=(const IssueWorld&) = delete;

    Unit& make(int army, std::initializer_list<const char*> categories,
               const char* motion = "RULEUMT_Air", osc::sim::Vector3 at = {}) {
        auto u = std::make_unique<Unit>();
        u->set_army(army);
        u->set_position(at);
        u->set_motion_type(motion);
        for (const char* c : categories) {
            u->add_category(c);
        }
        for (const char* cap : {"RULEUCC_Move", "RULEUCC_Guard", "RULEUCC_Patrol"}) {
            u->add_command_cap(cap);
        }
        Unit& made = *u;
        sim.entity_registry().register_entity(std::move(u));
        return made;
    }

    bool takes(Unit& u, CommandType type, osc::sim::EntityId target = {}, bool clear = false) {
        UnitCommand c;
        c.type = type;
        c.target_id = target;
        c.target_pos = {100.0f, 0.0f, 100.0f};
        const bool taken = sim.route_command({u.entity_id()}, c, clear) != 0;
        UnitCommand stop;
        stop.type = CommandType::Stop;
        sim.route_command({u.entity_id()}, stop, true);
        return taken;
    }
};

} // namespace

TEST_CASE("A carried unit takes a move or a guard only as a pod or from a carrier, and a reclaim, "
          "capture or repair only as a pod",
          "[routing][transport]") {
    struct Case {
        const char* holder;
        bool pod;
        std::array<bool, 7> taken;
    };
    const Case cases[] = {
        {nullptr, false, {true, true, true, true, true, true, true}},
        {nullptr, true, {true, true, true, true, true, true, true}},
        {"TRANSPORTATION", false, {false, false, false, false, false, false, false}},
        {"TRANSPORTATION", true, {true, true, true, true, true, true, true}},
        {"CARRIER", false, {true, true, true, true, false, false, false}},
        {"CARRIER", true, {true, true, true, true, true, true, true}},
    };
    const CommandType orders[] = {
        CommandType::Move,    CommandType::Patrol,  CommandType::AggressiveMove, CommandType::Guard,
        CommandType::Reclaim, CommandType::Capture, CommandType::Repair};
    for (const Case& c : cases) {
        IssueWorld w;
        Unit& u = c.pod ? w.make(0, {"POD", "RECLAIM", "CAPTURE", "REPAIR"})
                        : w.make(0, {"RECLAIM", "CAPTURE", "REPAIR"});
        if (c.holder) {
            u.set_transport_id(w.make(0, {c.holder}).entity_id());
        }
        Unit& friend_unit = w.make(0, {"RECLAIMABLE"}, "RULEUMT_Land");
        Unit& enemy = w.make(1, {"RECLAIMABLE"}, "RULEUMT_Land");
        for (size_t i = 0; i < std::size(orders); ++i) {
            const osc::sim::EntityId target = orders[i] == CommandType::Capture ? enemy.entity_id()
                                              : orders[i] == CommandType::Move ||
                                                      orders[i] == CommandType::Patrol ||
                                                      orders[i] == CommandType::AggressiveMove
                                                  ? osc::sim::EntityId{}
                                                  : friend_unit.entity_id();
            INFO((c.holder ? c.holder : "free")
                 << (c.pod ? " pod" : "") << ", order " << static_cast<int>(orders[i]));
            CHECK(w.takes(u, orders[i], target) == c.taken[i]);
        }
    }
}

TEST_CASE("An order whose target lies off the playable area or outside the No Rush zone is refused",
          "[routing][norush]") {
    struct Case {
        const char* what;
        CommandType type;
        osc::f32 x;
        bool at_unit;
        bool whole_map;
        bool no_rush;
        bool taken;
    };
    const Case cases[] = {
        {"a move inside", CommandType::Move, 90.0f, false, false, false, true},
        {"a move outside", CommandType::Move, 110.0f, false, false, false, false},
        {"a patrol outside", CommandType::Patrol, 110.0f, false, false, false, false},
        {"an attack-move outside", CommandType::AggressiveMove, 110.0f, false, false, false, false},
        {"a ground attack outside", CommandType::Attack, 110.0f, false, false, false, false},
        {"a guard of a unit outside", CommandType::Guard, 110.0f, true, false, false, false},
        {"a guard of a unit inside", CommandType::Guard, 90.0f, true, false, false, true},
        {"a move outside by a whole-map army", CommandType::Move, 110.0f, false, true, false, true},
        {"a stop, no target", CommandType::Stop, 110.0f, false, false, false, true},
        {"a move in the zone", CommandType::Move, 40.0f, false, false, true, true},
        {"a move out of the zone", CommandType::Move, 60.0f, false, false, true, false},
        {"a guard of a unit out of the zone", CommandType::Guard, 60.0f, true, false, true, false},
        {"a stop in No Rush", CommandType::Stop, 60.0f, false, false, true, true},
    };
    for (const Case& c : cases) {
        IssueWorld w;
        w.sim.set_playable_rect(0.0f, 0.0f, 100.0f, 100.0f);
        w.sim.get_army(0)->set_use_whole_map(c.whole_map);
        w.sim.get_army(0)->set_start_position({0.0f, 0.0f, 0.0f});
        if (c.no_rush) {
            w.sim.set_no_rush(300.0f, 50.0f);
        }
        Unit& u = w.make(0, {}, "RULEUMT_Land");
        UnitCommand order;
        order.type = c.type;
        order.target_pos = {c.x, 0.0f, 10.0f};
        if (c.at_unit) {
            Unit& target = w.make(0, {}, "RULEUMT_Land", {c.x, 0.0f, 10.0f});
            order.target_id = target.entity_id();
            order.target_pos = {};
        }
        INFO(c.what);
        CHECK(w.sim.takes_command(u, order) == c.taken);
    }
}

TEST_CASE("A cleared order that repeats its units' only order is dropped", "[routing]") {
    struct Case {
        const char* what;
        CommandType first;
        CommandType again;
        osc::f32 x;
        bool clear;
        bool both;
        bool queued_more;
        bool dropped;
    };
    const Case cases[] = {
        {"a move to the same point", CommandType::Move, CommandType::Move, 50.0f, true, false,
         false, true},
        {"queued, not cleared", CommandType::Move, CommandType::Move, 50.0f, false, false, false,
         false},
        {"to another point", CommandType::Move, CommandType::Move, 60.0f, true, false, false,
         false},
        {"to more units than hold it", CommandType::Move, CommandType::Move, 50.0f, true, true,
         false, false},
        {"behind another order", CommandType::Move, CommandType::Move, 50.0f, true, false, true,
         false},
        {"of another type", CommandType::Move, CommandType::Patrol, 50.0f, true, false, false,
         false},
        {"a patrol to the same point", CommandType::Patrol, CommandType::Patrol, 50.0f, true, false,
         false, true},
        {"an attack-move to the same point", CommandType::AggressiveMove,
         CommandType::AggressiveMove, 50.0f, true, false, false, true},
        {"a guard of the same unit", CommandType::Guard, CommandType::Guard, 50.0f, true, false,
         false, false},
        {"an attack on the same unit", CommandType::Attack, CommandType::Attack, 50.0f, true, false,
         false, true},
    };
    for (const Case& c : cases) {
        IssueWorld w;
        Unit& a = w.make(0, {}, "RULEUMT_Land");
        Unit& b = w.make(0, {}, "RULEUMT_Land");
        Unit& enemy = w.make(1, {}, "RULEUMT_Land", {50.0f, 0.0f, 50.0f});
        Unit& ward = w.make(0, {}, "RULEUMT_Land", {50.0f, 0.0f, 50.0f});
        const auto order = [&](CommandType type, osc::f32 x) {
            UnitCommand o;
            o.type = type;
            o.target_pos = {x, 0.0f, 50.0f};
            o.target_id = type == CommandType::Attack  ? enemy.entity_id()
                          : type == CommandType::Guard ? ward.entity_id()
                                                       : osc::sim::EntityId{};
            return o;
        };
        REQUIRE(w.sim.route_command({a.entity_id()}, order(c.first, 50.0f), true) != 0);
        if (c.queued_more) {
            w.sim.route_command({a.entity_id()}, order(CommandType::Move, 80.0f), false);
        }
        const osc::u32 before = a.command_queue().front().command_id;
        const size_t size = a.command_queue().size();
        std::vector<osc::sim::EntityId> to = {a.entity_id()};
        if (c.both) {
            to.push_back(b.entity_id());
        }
        w.sim.route_command(to, order(c.again, c.x), c.clear);
        INFO(c.what);
        CHECK((a.command_queue().front().command_id == before &&
               a.command_queue().size() == size) == c.dropped);
    }
}

TEST_CASE("Only a surfacing sub takes a Dive", "[routing]") {
    for (const auto& [motion, taken] :
         {std::pair{"RULEUMT_SurfacingSub", true}, std::pair{"RULEUMT_Water", false},
          std::pair{"RULEUMT_Land", false}, std::pair{"RULEUMT_Air", false}}) {
        IssueWorld w;
        Unit& u = w.make(0, {"SUBMERSIBLE"}, motion);
        u.add_command_cap("RULEUCC_Dive");
        INFO(motion);
        CHECK(w.takes(u, CommandType::Dive) == taken);
    }
}

TEST_CASE("An AssistMove is taken only with a finite goal", "[routing]") {
    const float inf = std::numeric_limits<float>::infinity();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    for (const auto& [goal, taken] : {std::pair{osc::sim::Vector3{100.0f, 0.0f, 100.0f}, true},
                                      std::pair{osc::sim::Vector3{0.0f, 0.0f, 0.0f}, false},
                                      std::pair{osc::sim::Vector3{nan, 0.0f, 100.0f}, false},
                                      std::pair{osc::sim::Vector3{100.0f, inf, 100.0f}, false},
                                      std::pair{osc::sim::Vector3{100.0f, 0.0f, -inf}, false}}) {
        IssueWorld w;
        Unit& u = w.make(0, {"MOBILE", "LAND"}, "RULEUMT_Land");
        UnitCommand c;
        c.type = CommandType::AssistMove;
        c.target_pos = goal;
        INFO(goal.x << ", " << goal.y << ", " << goal.z);
        CHECK((w.sim.route_command({u.entity_id()}, c, false) != 0) == taken);
    }
}

TEST_CASE("A capture, repair or sacrifice goes only to a target Moho's issue lets it have",
          "[routing]") {
    struct Case {
        const char* what;
        CommandType type;
        const char* target;
        bool taken;
    };
    const Case cases[] = {
        {"capture an enemy", CommandType::Capture, "enemy", true},
        {"capture an ally", CommandType::Capture, "ally", false},
        {"capture its own", CommandType::Capture, "own", false},
        {"capture an uncapturable enemy", CommandType::Capture, "uncapturable", false},
        {"capture an unfinished enemy", CommandType::Capture, "unfinished", false},
        {"capture nothing named", CommandType::Capture, nullptr, true},
        {"repair its own", CommandType::Repair, "own", true},
        {"repair an ally", CommandType::Repair, "ally", true},
        {"repair an unfinished one of its own", CommandType::Repair, "own unfinished", true},
        {"repair an enemy", CommandType::Repair, "enemy", false},
        {"repair itself", CommandType::Repair, "self", false},
        {"repair nothing named", CommandType::Repair, nullptr, false},
        {"sacrifice to its own", CommandType::Sacrifice, "own", true},
        {"sacrifice to an ally", CommandType::Sacrifice, "ally", true},
        {"sacrifice to an enemy", CommandType::Sacrifice, "enemy", false},
        {"sacrifice to itself", CommandType::Sacrifice, "self", false},
        {"sacrifice without the order", CommandType::Sacrifice, "no cap", false},
    };
    for (const Case& c : cases) {
        IssueWorld w;
        w.sim.add_army("ARMY_3", "ARMY_3");
        w.sim.get_army(0)->set_alliance(2, osc::sim::Alliance::Ally);
        w.sim.get_army(2)->set_alliance(0, osc::sim::Alliance::Ally);
        Unit& u = w.make(0, {"CAPTURE", "REPAIR"}, "RULEUMT_Land");
        const std::string target = c.target ? c.target : "";
        if (target != "no cap") {
            u.add_command_cap("RULEUCC_Sacrifice");
        }
        osc::sim::EntityId id;
        if (target == "self" || target == "no cap") {
            id = target == "self" ? u.entity_id() : w.make(0, {}, "RULEUMT_Land").entity_id();
        } else if (!target.empty()) {
            const int army = target == "ally" ? 2 : target.rfind("own", 0) == 0 ? 0 : 1;
            Unit& t = w.make(army, {}, "RULEUMT_Land");
            t.set_capturable(target != "uncapturable");
            if (target == "unfinished" || target == "own unfinished") {
                t.set_is_being_built(true);
            }
            id = t.entity_id();
        }
        INFO(c.what);
        CHECK(w.takes(u, c.type, id) == c.taken);
    }
}

TEST_CASE("A move with no target, a teleport or overcharge without the order, a ferry or unload "
          "by a unit that carries nothing, are refused",
          "[routing][transport]") {
    struct Case {
        const char* what;
        CommandType type;
        const char* kind;
        bool taken;
    };
    const Case cases[] = {
        {"a move with a target", CommandType::Move, "tank", true},
        {"a move with none", CommandType::Move, "tank no target", false},
        {"a patrol with none", CommandType::Patrol, "tank no target", false},
        {"a teleport with the order", CommandType::Teleport, "teleporter", true},
        {"a teleport without", CommandType::Teleport, "tank", false},
        {"an overcharge with the order", CommandType::Overcharge, "commander", true},
        {"an overcharge without", CommandType::Overcharge, "tank", false},
        {"a ferry by a transport", CommandType::Ferry, "transport", true},
        {"a ferry by a tank", CommandType::Ferry, "tank", false},
        {"a ferry by a carried transport", CommandType::Ferry, "carried transport", false},
        {"an unload by a transport", CommandType::TransportUnload, "transport", true},
        {"an unload by a tank", CommandType::TransportUnload, "tank", false},
        {"an unload by a carried tank", CommandType::TransportUnload, "carried tank", true},
        {"an unload by a transport on the seabed", CommandType::TransportUnload,
         "transport on the seabed", false},
    };
    for (const Case& c : cases) {
        IssueWorld w;
        const std::string kind = c.kind;
        Unit& u = kind.find("transport") != std::string::npos ? w.make(0, {"TRANSPORTATION"})
                                                              : w.make(0, {}, "RULEUMT_Land");
        if (kind.find("transport") != std::string::npos) {
            u.add_command_cap("RULEUCC_Transport");
        }
        if (kind == "teleporter") {
            u.add_command_cap("RULEUCC_Teleport");
        }
        if (kind == "commander") {
            u.add_command_cap("RULEUCC_Overcharge");
        }
        if (kind.rfind("carried", 0) == 0) {
            u.set_transport_id(w.make(0, {"TRANSPORTATION"}).entity_id());
        }
        if (kind == "transport on the seabed") {
            u.set_layer("Seabed");
        }
        UnitCommand order;
        order.type = c.type;
        if (kind.find("no target") == std::string::npos) {
            order.target_pos = {30.0f, 0.0f, 30.0f};
        }
        INFO(c.what);
        CHECK(w.sim.takes_command(u, order) == c.taken);
    }
}

TEST_CASE("A unit takes no guard of, nor load at, the ferry beacon it is ferrying to",
          "[routing][transport]") {
    IssueWorld w;
    Unit& ferry = w.make(0, {"TRANSPORTATION"});
    Unit& other = w.make(0, {"TRANSPORTATION"});
    Unit& beacon = w.make(0, {"FERRYBEACON"}, "RULEUMT_None");
    UnitCommand route;
    route.type = CommandType::Ferry;
    route.target_pos = {30.0f, 0.0f, 30.0f};
    route.beacon_id = beacon.entity_id();
    ferry.push_command(route, true);
    UnitCommand guard;
    guard.type = CommandType::Guard;
    guard.target_id = beacon.entity_id();
    CHECK_FALSE(w.sim.takes_command(ferry, guard));
    CHECK(w.sim.takes_command(other, guard));
    UnitCommand load;
    load.type = CommandType::TransportLoad;
    load.target_id = beacon.entity_id();
    Unit& tank = w.make(0, {}, "RULEUMT_Land");
    tank.add_command_cap("RULEUCC_CallTransport");
    tank.push_command(route, true);
    CHECK_FALSE(w.sim.takes_command(tank, load));
    tank.push_command(guard, true);
    CHECK(w.sim.takes_command(tank, load));
}

TEST_CASE("A transport that can't carry the unit rejects its load", "[routing][transport]") {
    IssueWorld w;
    Unit& pad = w.make(0, {"AIRSTAGINGPLATFORM"}, "RULEUMT_None");
    pad.add_command_cap("RULEUCC_Transport");
    Unit& tank = w.make(0, {}, "RULEUMT_Land");
    Unit& plane = w.make(0, {"AIR"});
    for (Unit* u : {&tank, &plane}) {
        u->add_command_cap("RULEUCC_CallTransport");
    }
    UnitCommand load;
    load.type = CommandType::TransportLoad;
    load.target_id = pad.entity_id();
    bool rejected = false;
    CHECK_FALSE(w.sim.takes_command(tank, load, false, nullptr, &rejected));
    CHECK(rejected);
    rejected = false;
    CHECK(w.sim.takes_command(plane, load, false, nullptr, &rejected));
    CHECK_FALSE(rejected);
}

TEST_CASE("Past 500 orders a unit takes no more queued, but a cleared one", "[routing]") {
    IssueWorld w;
    Unit& u = w.make(0, {}, "RULEUMT_Land");
    for (int i = 0; i < 510; ++i) {
        UnitCommand move;
        move.type = CommandType::Move;
        move.target_pos = {10.0f + static_cast<osc::f32>(i % 10), 0.0f, 20.0f};
        w.sim.route_command({u.entity_id()}, move, false);
    }
    CHECK(u.command_queue().size() == 501);
    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {40.0f, 0.0f, 40.0f};
    w.sim.route_command({u.entity_id()}, move, true);
    CHECK(u.command_queue().size() == 1);
}

TEST_CASE("A special action goes only to a unit with RULEUCC_SpecialAction", "[routing]") {
    // ProcessIssuedUnitCommand's UNITCOMMAND_SpecialAction arm: HasCommandCap
    IssueWorld w;
    Unit& u = w.make(0, {}, "RULEUMT_Land");
    Unit& target = w.make(1, {}, "RULEUMT_Land", {20.0f, 0.0f, 20.0f});
    CHECK_FALSE(w.takes(u, CommandType::SpecialAction));
    CHECK_FALSE(w.takes(u, CommandType::SpecialAction, target.entity_id()));
    u.add_command_cap("RULEUCC_SpecialAction");
    CHECK(w.takes(u, CommandType::SpecialAction));
    CHECK(w.takes(u, CommandType::SpecialAction, target.entity_id()));
}

TEST_CASE("Bulk repeats_only_order drops identical repeats and updates on mixed-queue clears and "
          "insert_command swaps",
          "[routing]") {
    IssueWorld w;
    std::vector<Unit*> units;
    std::vector<osc::sim::EntityId> ids;
    // >8 units exercises CommandHolderSet's hash-index promotion path.
    for (int i = 0; i < 24; ++i) {
        Unit& u = w.make(0, {}, "RULEUMT_Land", {static_cast<osc::f32>(i), 0.0f, 10.0f});
        units.push_back(&u);
        ids.push_back(u.entity_id());
    }
    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {50.0f, 0.0f, 50.0f};
    const osc::u32 first_id = w.sim.route_command(ids, move, true);
    REQUIRE(first_id != 0);

    // Re-issue identical move with reversed + duplicate IDs: every unit drops the repeat.
    std::vector<osc::sim::EntityId> shuffled(ids.rbegin(), ids.rend());
    shuffled.push_back(ids.front());
    CHECK(w.sim.route_command(shuffled, move, true) == 0);
    for (const Unit* u : units) {
        REQUIRE(u->command_queue().size() == 1);
        CHECK(u->command_queue().front().command_id == first_id);
    }

    // Dying unit still counts as a holder of first_id (unlike delete_unheld_commands).
    units.back()->begin_dying();
    CHECK(w.sim.route_command(ids, move, true) == 0);

    // Mixed-queue edge case: unit 0 gets a second order, so unit 0 clears first_id during the
    // batch, causing all remaining units to see first_id no longer matches `ids` and replace it.
    UnitCommand extra;
    extra.type = CommandType::Move;
    extra.target_pos = {90.0f, 0.0f, 90.0f};
    REQUIRE(w.sim.route_command({ids.front()}, extra, false) != 0);
    const osc::u32 replaced_id = w.sim.route_command(ids, move, true);
    REQUIRE(replaced_id != 0);
    REQUIRE(replaced_id != first_id);
    for (const Unit* u : units) {
        REQUIRE(u->command_queue().size() == 1);
        CHECK(u->command_queue().front().command_id == (u->is_dying() ? first_id : replaced_id));
    }

    // insert_command ahead of a begun head swaps command_id in place; command_holders_ stays
    // synced.
    Unit& single = w.make(0, {}, "RULEUMT_Land", {5.0f, 0.0f, 5.0f});
    UnitCommand head_move;
    head_move.type = CommandType::Move;
    head_move.target_pos = {20.0f, 0.0f, 20.0f};
    head_move.command_id = 500;
    head_move.begun = true;
    single.push_command(head_move, true);
    UnitCommand ins;
    ins.type = CommandType::Move;
    ins.target_pos = {30.0f, 0.0f, 30.0f};
    ins.command_id = 501;
    ins.insert_before = 500;
    single.insert_command(ins);
    REQUIRE(single.command_queue().size() == 2);
    CHECK(w.sim.entity_registry().command_holders(500) != nullptr);
    CHECK(w.sim.entity_registry().command_holders(501) != nullptr);
    single.clear_commands();
    CHECK(w.sim.entity_registry().command_holders(500) == nullptr);
    CHECK(w.sim.entity_registry().command_holders(501) == nullptr);
}

TEST_CASE("A dead unit takes no order, nor a Stop that clears its queue", "[routing]") {
    enum class Life { Alive, Dying, OnDestroyRun };
    struct Case {
        bool player;
        Life life;
    };
    for (const Case c :
         {Case{false, Life::Alive}, Case{false, Life::Dying}, Case{false, Life::OnDestroyRun},
          Case{true, Life::Alive}, Case{true, Life::OnDestroyRun}}) {
        CAPTURE(c.player, static_cast<int>(c.life));
        IssueWorld w;
        Unit& u = w.make(0, {}, "RULEUMT_Land", {10.0f, 0.0f, 10.0f});
        u.set_block_command_queue(true);
        UnitCommand move;
        move.type = CommandType::Move;
        move.target_pos = {50.0f, 0.0f, 50.0f};
        const osc::u32 queued = w.sim.route_command({u.entity_id()}, move, false);
        REQUIRE(queued != 0);
        if (c.life == Life::Dying) {
            u.begin_dying();
        } else if (c.life == Life::OnDestroyRun) {
            u.set_script_destroy_notified();
        }
        UnitCommand stop;
        stop.type = CommandType::Stop;
        if (c.player) {
            w.sim.schedule_command(0, {u.entity_id()}, stop, true);
            w.sim.tick();
        } else {
            w.sim.route_command({u.entity_id()}, stop, true);
        }
        std::vector<osc::u32> kept;
        for (const UnitCommand& cmd : u.command_queue()) {
            kept.push_back(cmd.command_id);
        }
        CHECK(kept == (c.life == Life::Alive ? std::vector<osc::u32>{} : std::vector{queued}));
    }
}

TEST_CASE("A unit being built takes a Stop into its queue if it takes orders, and hears it once "
          "finished",
          "[routing]") {
    struct Case {
        bool built;
        bool factory;
    };
    for (const bool player : {false, true}) {
        for (const Case c : {Case{true, false}, Case{false, true}, Case{false, false}}) {
            CAPTURE(c.built, c.factory, player);
            IssueWorld w;
            Unit& u = c.factory ? w.make(0, {"FACTORY"}, "RULEUMT_None", {10.0f, 0.0f, 10.0f})
                                : w.make(0, {}, "RULEUMT_None", {10.0f, 0.0f, 10.0f});
            auto launcher = std::make_unique<osc::sim::Weapon>();
            launcher->enabled = true;
            launcher->counted_projectile = true;
            u.add_weapon(std::move(launcher));
            u.set_auto_mode(true);
            u.set_is_being_built(!c.built);
            UnitCommand move;
            move.type = CommandType::Move;
            move.target_pos = {50.0f, 0.0f, 50.0f};
            move.command_id = 7;
            u.push_command(move, false);
            UnitCommand stop;
            stop.type = CommandType::Stop;
            if (player) {
                w.sim.schedule_command(0, {u.entity_id()}, stop, true);
                w.sim.tick();
            } else {
                w.sim.route_command({u.entity_id()}, stop, true);
            }
            std::vector<CommandType> queued;
            for (const UnitCommand& cmd : u.command_queue()) {
                queued.push_back(cmd.type);
            }
            const std::vector<CommandType> expected = c.built     ? std::vector<CommandType>{}
                                                      : c.factory ? std::vector{CommandType::Stop}
                                                                  : std::vector{CommandType::Move};
            CHECK(queued == expected);
            CHECK(u.auto_mode() == !c.built);
            if (!c.built) {
                u.set_is_being_built(false);
                w.sim.tick();
                CHECK(u.auto_mode() == !c.factory);
            }
        }
    }
}

TEST_CASE("AssistMove uses command-holder counts across bulk groups and StateIO round-trips",
          "[routing][transport][save]") {
    SECTION("Bulk land-only group drops AssistMove") {
        IssueWorld w;
        std::vector<Unit*> land;
        std::vector<osc::sim::EntityId> ids;
        for (int i = 0; i < 12; ++i) {
            Unit& u = w.make(0, {"MOBILE", "LAND"}, "RULEUMT_Land",
                             {static_cast<osc::f32>(i * 2), 0.0f, 10.0f});
            land.push_back(&u);
            ids.push_back(u.entity_id());
        }
        UnitCommand assist;
        assist.type = CommandType::AssistMove;
        assist.target_pos = {80.0f, 0.0f, 80.0f};
        REQUIRE(w.sim.route_command(ids, assist, true) != 0);
        w.sim.tick();
        for (const Unit* u : land) {
            CHECK(u->command_queue().empty());
        }
    }

    SECTION("Bulk land + transport group keeps AssistMove, including after StateIO load") {
        auto add_flat_terrain = [](SimState& sim) {
            std::vector<osc::u16> heights(129 * 129, 0);
            osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
            sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
            sim.build_pathfinding_grid();
        };
        IssueWorld w;
        add_flat_terrain(w.sim);
        std::vector<osc::sim::EntityId> ids;
        for (int i = 0; i < 10; ++i) {
            Unit& u = w.make(0, {"MOBILE", "LAND"}, "RULEUMT_Land",
                             {10.0f + static_cast<osc::f32>(i * 2), 0.0f, 10.0f});
            u.set_max_speed(5.0f);
            ids.push_back(u.entity_id());
        }
        Unit& trans =
            w.make(0, {"AIR", "MOBILE", "TRANSPORTATION"}, "RULEUMT_Air", {5.0f, 10.0f, 5.0f});
        ids.push_back(trans.entity_id());
        UnitCommand assist;
        assist.type = CommandType::AssistMove;
        assist.target_pos = {80.0f, 0.0f, 80.0f};
        REQUIRE(w.sim.route_command(ids, assist, true) != 0);

        const auto bytes = osc::sim::save_sim_state(w.sim);
        IssueWorld loaded;
        add_flat_terrain(loaded.sim);
        REQUIRE(osc::sim::load_sim_state(loaded.sim, bytes).empty());
        loaded.sim.tick();

        auto* loaded_land = static_cast<Unit*>(loaded.sim.entity_registry().find(ids.front()));
        REQUIRE(loaded_land != nullptr);
        REQUIRE(!loaded_land->command_queue().empty());
        CHECK(loaded_land->command_queue().front().assist_phase == osc::sim::AssistPhase::Walking);
    }
}
