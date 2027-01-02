// Units standing on a build site hold up a mobile build, as Moho's
// CUnitMobileBuildTask does in TASKSTATE_Processing (faf-re
// CUnitMobileBuildTask.cpp; Steam 0x005FE4DB): Sim::LocationIsFree asks
// whether any unit stands on the site's cells, SIM_TryToBuild sends the
// army's own resting units off, and the task looks again 49 ticks later,
// failing once it has found the site taken 11 times.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/footprint.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/build_placement.hpp"
#include "sim/build_site_units.hpp"
#include "sim/manipulator.hpp"
#include "sim/occupancy.hpp"
#include "sim/script_class.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

using osc::f32;
using osc::sim::CommandType;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::test::tick_until;

namespace {

/// A flat map, two armies, an engineer of the first, and a land factory's
/// blueprint (ueb0101: a 5 by 5 footprint, an 8 by 8 skirt) to build.
struct Site {
    lua_State* L = lua_open();
    SimState sim{L, nullptr};
    Unit* engineer = nullptr;
    osc::sim::EntityId built_id{};

    Site() {
        luaopen_base(L);
        luaopen_table(L);
        lua_settop(L, 0);
        const std::string code = R"(
            __blueprints = {
                uel0105 = {
                    BlueprintId = 'uel0105',
                    Economy = { BuildableCategory = { 'ueb0101', 'ueb1101' } },
                },
                ueb0101 = {
                    BlueprintId = 'ueb0101',
                    Footprint = { SizeX = 5, SizeZ = 5 },
                    Physics = { SkirtSizeX = 8, SkirtSizeZ = 8, SkirtOffsetX = -1.5,
                                SkirtOffsetZ = -1.5 },
                    Economy = { BuildTime = 100, BuildCostMass = 1, BuildCostEnergy = 1,
                                BuildableCategory = { 'ueb0101', 'uel0201' } },
                },
                uel0201 = {
                    BlueprintId = 'uel0201',
                    Footprint = { SizeX = 1, SizeZ = 1 },
                    Physics = { MotionType = 'RULEUMT_Land' },
                    Economy = { BuildTime = 100, BuildCostMass = 1, BuildCostEnergy = 1 },
                },
                ueb1101 = {
                    BlueprintId = 'ueb1101',
                    Footprint = { SizeX = 2, SizeZ = 2 },
                    Physics = { SkirtSizeX = 4, SkirtSizeZ = 4, SkirtOffsetX = -1,
                                SkirtOffsetZ = -1 },
                    Economy = { BuildTime = 100, BuildCostMass = 1, BuildCostEnergy = 1 },
                },
            }
            __failed = 0
            Engineer = {
                OnFailedToBuild = function(self) __failed = __failed + 1 end,
                CheckBuildRestriction = function(self, bp) return true end,
            }
            Engineer.__index = Engineer
            Tank = { OnFailedToBeBuilt = function(self) __osc_destroy(self) end }
            Tank.__index = Tank
        )";
        REQUIRE(luaL_loadbuffer(L, code.c_str(), code.size(), "stub") == 0);
        REQUIRE(lua_pcall(L, 0, 0, 0) == 0);
        lua_pushstring(L, "__osc_create_building_unit");
        lua_pushlightuserdata(L, this);
        lua_pushcclosure(L, &Site::create_building_unit, 1);
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_pushlightuserdata(L, this);
        lua_pushcclosure(L, &Site::destroy, 1);
        lua_setglobal(L, "__osc_destroy");

        std::vector<osc::u16> heights(129 * 129, 0);
        osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.build_spatial_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");

        engineer = walker(0, 50.5f, 62.5f, 1.9f);
        engineer->set_blueprint_id("uel0105");
        engineer->set_build_rate(5.0f);
        engineer->set_max_build_distance(5.0f);
        bind(*engineer, "Engineer");
    }
    ~Site() { lua_close(L); }
    Site(const Site&) = delete;
    Site& operator=(const Site&) = delete;

    static int create_building_unit(lua_State* L) {
        auto* self = static_cast<Site*>(lua_touserdata(L, lua_upvalueindex(1)));
        auto u = std::make_unique<Unit>();
        u->set_blueprint_id(lua_tostring(L, 1));
        u->set_unit_id(lua_tostring(L, 1));
        u->set_position(
            {static_cast<f32>(lua_tonumber(L, 3)), 0.0f, static_cast<f32>(lua_tonumber(L, 5))});
        u->set_max_health(100.0f);
        u->set_health(0.0f);
        u->set_fraction_complete(0.0f);
        u->set_is_being_built(true);
        const bool tank = std::string(lua_tostring(L, 1)) == "uel0201";
        if (tank) {
            u->set_motion_type("RULEUMT_Land");
            u->set_footprint_size(1.0f, 1.0f);
            u->set_collision_shape(
                {osc::sim::CollisionShapeType::BOX, 0.0f, 0.25f, 0.0f, 0.35f, 0.25f, 0.45f});
        }
        Unit* raw = u.get();
        self->sim.entity_registry().register_entity(std::move(u));
        self->bind(*raw, tank ? "Tank" : nullptr);
        self->built_id = raw->entity_id();
        osc::sim::push_entity_key(L, raw->entity_id());
        lua_rawgeti(L, LUA_REGISTRYINDEX, raw->lua_table_ref());
        return 2;
    }

    static int destroy(lua_State* L) {
        auto* self = static_cast<Site*>(lua_touserdata(L, lua_upvalueindex(1)));
        lua_pushstring(L, "_c_object");
        lua_rawget(L, 1);
        auto* e = static_cast<osc::sim::Entity*>(lua_touserdata(L, -1));
        lua_pop(L, 1);
        if (e) {
            self->sim.entity_registry().destroy(*e);
        }
        return 0;
    }

    void bind(osc::sim::Entity& e, const char* cls) {
        lua_newtable(L);
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, &e);
        lua_rawset(L, -3);
        if (cls) {
            lua_getglobal(L, cls);
            lua_setmetatable(L, -2);
        }
        e.set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    }

    /// A land unit of `army` with a one-cell footprint and a Striker's
    /// collision box (0.7 by 0.5 by 0.9).
    Unit* walker(int army, f32 x, f32 z, f32 speed = 3.4f) {
        auto u = std::make_unique<Unit>();
        u->set_army(army);
        u->set_motion_type("RULEUMT_Land");
        u->set_max_speed(speed);
        u->set_position({x, 0.0f, z});
        u->set_max_health(100.0f);
        u->set_health(100.0f);
        Unit::Drive drive;
        drive.max_accel = 50.0f;
        u->set_drive(drive);
        u->set_footprint_size(1.0f, 1.0f);
        osc::blueprints::UnitFootprints footprints;
        footprints.main.size_x = 1;
        footprints.main.size_z = 1;
        footprints.main.caps = osc::blueprints::occupancy::kLand;
        u->set_footprints(footprints);
        u->set_collision_shape(
            {osc::sim::CollisionShapeType::BOX, 0.0f, 0.25f, 0.0f, 0.35f, 0.25f, 0.45f});
        Unit* raw = u.get();
        sim.entity_registry().register_entity(std::move(u));
        return raw;
    }

    /// A T1 land factory's shape (ueb0101) of the first army: its footprint the
    /// cells round (x, z) 5 by 5, its box 4.2 by 0.6 by 4.4.
    Unit* factory(f32 x, f32 z) {
        auto u = std::make_unique<Unit>();
        u->set_blueprint_id("ueb0101");
        u->set_army(0);
        u->set_position({x, 0.0f, z});
        u->set_max_health(100.0f);
        u->set_health(100.0f);
        u->set_footprint_size(5.0f, 5.0f);
        u->set_skirt(8.0f, 8.0f, -1.5f, -1.5f);
        u->set_build_rate(10.0f);
        u->add_category("FACTORY");
        u->set_collision_shape(
            {osc::sim::CollisionShapeType::BOX, 0.0f, 0.3f, 0.0f, 2.1f, 0.3f, 2.2f});
        Unit* raw = u.get();
        sim.entity_registry().register_entity(std::move(u));
        bind(*raw, "Engineer");
        return raw;
    }

    /// The engineer ordered to build the factory on the cells 48-53 by 48-53.
    void build() { build("ueb0101", 50.5f, 50.5f); }

    void build(const char* bp, f32 x, f32 z, osc::u32 id = 0) {
        UnitCommand c;
        c.type = CommandType::BuildMobile;
        c.blueprint_id = bp;
        c.target_pos = {x, 0.0f, z};
        c.command_id = id;
        engineer->push_command(c, true);
    }

    bool built() const { return static_cast<bool>(built_id); }
    bool ordered() const { return !engineer->command_queue().empty(); }
    bool held_by_units() const {
        return ordered() && engineer->command_queue().front().site_tries > 0;
    }
    int failed() {
        lua_getglobal(L, "__failed");
        const int n = static_cast<int>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        return n;
    }

    /// Whether `u`'s collision box reaches the site's cells.
    static bool on_site(const Unit& u) {
        const osc::sim::Vector3& p = u.position();
        constexpr f32 kReach = 0.58f; // the box's half-diagonal, turned any way
        return p.x + kReach > 48.0f && p.x - kReach < 53.0f && p.z + kReach > 48.0f &&
               p.z - kReach < 53.0f;
    }
};

} // namespace

TEST_CASE("A mobile build fails on cells the occupancy grid holds for the ground, as Moho's task",
          "[build][build_site]") {
    namespace occupancy = osc::blueprints::occupancy;
    const bool ground = GENERATE(true, false);
    Site s;
    s.sim.occupy_cells(ground ? occupancy::kLand : occupancy::kWater, {52, 52, 53, 53}, true);
    s.sim.tick();
    s.build();
    tick_until([&] { s.sim.tick(); }, "the build fails or its frame stands", 100,
               [&] { return s.built() || !s.ordered(); });
    CHECK(s.built() == !ground);
    CHECK(s.failed() == (ground ? 1 : 0));
}

TEST_CASE("The sim's placement queries take a site across or beyond the playable area's edge, the "
          "UI's not, and a build across it goes up",
          "[build][build_site]") {
    Site s;
    s.sim.set_playable_rect(0.0f, 0.0f, 52.0f, 128.0f);
    const auto rules = [&s](const std::string& bp) {
        return osc::sim::structure_rules(s.L, s.sim, bp);
    };
    const osc::sim::StructurePlacement sim_queries(s.sim, 0, rules);
    const osc::sim::StructurePlacement ui(s.sim, 0, rules, true);
    for (const f32 x : {50.5f, 57.5f}) {
        CAPTURE(x);
        CHECK(sim_queries.location_free("ueb0101", x, 50.5f));
        CHECK(sim_queries.can_build("ueb0101", x, 50.5f));
        CHECK_FALSE(ui.can_build("ueb0101", x, 50.5f));
    }
    s.sim.tick();
    s.build();
    tick_until([&] { s.sim.tick(); }, "the build fails or its frame stands", 100,
               [&] { return s.built() || !s.ordered(); });
    CHECK(s.built());
    CHECK(s.failed() == 0);
}

TEST_CASE("Sim::LocationIsFree counts a unit whose shape meets the cells, not the builder, a "
          "flier, the dead or, asked for idle ones, one with an order",
          "[build][build_site]") {
    Site s;
    const osc::sim::OccupancyRect cells{48, 48, 53, 53};
    CHECK(osc::sim::location_is_free(s.sim, nullptr, cells, false));
    // The engineer stands off the site; another just outside it, its box clear.
    Unit* beside = s.walker(0, 53.5f, 50.5f);
    CHECK(osc::sim::location_is_free(s.sim, nullptr, cells, false));
    // Its box reaching the cells, once its move is committed.
    beside->set_position({53.3f, 0.0f, 50.5f});
    s.sim.entity_registry().advance_coords();
    CHECK_FALSE(osc::sim::location_is_free(s.sim, nullptr, cells, false));
    CHECK(osc::sim::location_is_free(s.sim, beside, cells, false));
    beside->set_layer("Air");
    CHECK(osc::sim::location_is_free(s.sim, nullptr, cells, false));
    beside->set_layer("Land");
    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {53.3f, 0.0f, 50.5f};
    beside->push_command(move, true);
    CHECK(osc::sim::location_is_free(s.sim, nullptr, cells, true));
    CHECK_FALSE(osc::sim::location_is_free(s.sim, nullptr, cells, false));
}

TEST_CASE("Sim::LocationIsFree counts a structure only where its skirt overlaps the cells",
          "[build][build_site]") {
    Site s;
    // A one-cell structure whose skirt is its footprint, (54, 50) to (55, 51), and whose box
    // reaches 0.1 past it, onto the cells 48-54.
    Unit* post = s.walker(1, 54.5f, 50.5f);
    post->set_motion_type("RULEUMT_None");
    post->set_skirt(1.0f, 1.0f, 0.0f, 0.0f);
    post->set_collision_shape(
        {osc::sim::CollisionShapeType::BOX, 0.0f, 0.4f, 0.0f, 0.6f, 0.4f, 0.6f});
    CHECK(osc::sim::location_is_free(s.sim, nullptr, {48, 48, 54, 53}, false));
    CHECK_FALSE(osc::sim::location_is_free(s.sim, nullptr, {48, 48, 55, 53}, false));
    // A mobile unit there counts by its box alone.
    post->set_motion_type("RULEUMT_Land");
    CHECK_FALSE(osc::sim::location_is_free(s.sim, nullptr, {48, 48, 54, 53}, false));
}

TEST_CASE("SIM_TryToBuild sends only its army's resting land units, each to its own place off "
          "the cells",
          "[build][build_site]") {
    Site s;
    const osc::sim::OccupancyRect cells{48, 47, 54, 53};
    Unit* a = s.walker(0, 50.5f, 50.5f);
    Unit* b = s.walker(0, 50.5f, 51.5f);
    Unit* foe = s.walker(1, 52.5f, 49.5f);
    s.sim.tick();
    s.sim.tick();
    osc::sim::SimContext ctx = s.sim.sim_context();
    osc::sim::try_to_build(ctx, 0, cells, false);
    CHECK(a->stepping_aside());
    CHECK(b->stepping_aside());
    CHECK_FALSE(foe->stepping_aside());
    CHECK_FALSE(foe->navigator().busy());
    const osc::sim::Vector3 ga = a->navigator().goal();
    const osc::sim::Vector3 gb = b->navigator().goal();
    CHECK((ga.x != gb.x || ga.z != gb.z));
    for (const osc::sim::Vector3& g : {ga, gb}) {
        CAPTURE(g.x, g.z);
        // A one-cell footprint's corner cell, clear of the cells and their edges.
        CHECK(
            (g.x - 0.5f < 47.0f || g.x - 0.5f > 54.0f || g.z - 0.5f < 46.0f || g.z - 0.5f > 53.0f));
    }
    // Nothing stays reserved.
    CHECK_FALSE(s.sim.occupancy().reserved_any({0, 0, 128, 128}));
    tick_until([&] { s.sim.tick(); }, "both walk off", 120,
               [&] { return !a->stepping_aside() && !b->stepping_aside(); });
    // Off it but for the other army's tank.
    CHECK_FALSE(osc::sim::location_is_free(s.sim, nullptr, cells, false));
    CHECK(osc::sim::location_is_free(s.sim, foe, cells, false));
    CHECK(a->command_queue().empty());
    CHECK(b->command_queue().empty());
}

TEST_CASE("A builder in reach on ground the occupancy grid holds walks to the place nearest it "
          "clear of the site's skirt grown by a cell, held for it until its order ends; on free "
          "ground it builds where it stands",
          "[build][build_site]") {
    namespace occupancy = osc::blueprints::occupancy;
    const bool held = GENERATE(false, true);
    CAPTURE(held);
    Site s;
    if (held) {
        s.sim.occupy_cells(occupancy::kLand, {50, 62, 51, 63}, true);
    }
    s.sim.tick();
    s.build("ueb0101", 50.5f, 50.5f, 1);
    s.sim.tick();
    const osc::sim::OccupancyRect place{50, 56, 51, 57};
    CHECK(s.engineer->navigator().busy() == held);
    if (held) {
        CHECK(s.engineer->navigator().goal().x == 50.5f);
        CHECK(s.engineer->navigator().goal().z == 56.5f);
    }
    CHECK(s.sim.occupancy().reserved_any(place) == held);
    tick_until([&] { s.sim.tick(); }, "the frame stands", 300, [&] { return s.built(); });
    const osc::sim::Vector3& p = s.engineer->position();
    CAPTURE(p.x, p.z);
    if (held) {
        CHECK(p.z < 58.0f);
        CHECK(s.sim.footprint_fits_at(s.engineer->footprint(), p.x, p.z) != 0);
    } else {
        CHECK(p.x == 50.5f);
        CHECK(p.z == 62.5f);
    }
    CHECK(s.sim.occupancy().reserved_any(place) == held);
    CHECK(s.failed() == 0);

    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {20.5f, 0.0f, 90.5f};
    move.command_id = 2;
    s.engineer->push_command(move, true);
    s.sim.tick();
    CHECK_FALSE(s.sim.occupancy().reserved_any(place));
}

namespace {

Unit* guard_engineer(Site& s, f32 x, f32 z, const char* bp) {
    Unit* g = s.walker(0, x, z, 1.9f);
    g->set_blueprint_id(bp);
    g->add_category("ENGINEER");
    g->add_category("REPAIR");
    g->set_build_rate(5.0f);
    g->set_max_build_distance(5.0f);
    s.bind(*g, "Engineer");
    return g;
}

UnitCommand guard_of(const Unit& ward, osc::u32 id) {
    UnitCommand c;
    c.type = CommandType::Guard;
    c.target_id = ward.entity_id();
    c.target_pos = ward.position();
    c.command_id = id;
    return c;
}

} // namespace

TEST_CASE("A guard that walked to a build it took up gives up the ground it reserved as the build "
          "ends",
          "[build][build_site][guard]") {
    Site s;
    s.engineer->add_category("ENGINEER");
    s.engineer->set_position({50.5f, 0.0f, 56.5f});
    Unit* g = guard_engineer(s, 64.5f, 56.5f, "uel0105");
    s.build("ueb1101", 50.0f, 52.0f, 1);
    g->push_command(guard_of(*s.engineer, 2), true);

    tick_until([&] { s.sim.tick(); }, "both build the frame", 300,
               [&] {
                   return s.built() && s.engineer->build_target_id() == s.built_id &&
                          g->build_target_id() == s.built_id;
               });
    CHECK(g->order_reservation().held);
    static_cast<Unit*>(s.sim.entity_registry().find(s.built_id))->set_fraction_complete(1.0f);

    s.sim.tick();
    REQUIRE(g->command_queue().size() == 1);
    CHECK(g->command_queue().front().type == CommandType::Guard);
    CHECK_FALSE(g->order_reservation().held);
}

TEST_CASE("A guard whose own work makes its ward's building whole takes the ward's build up "
          "again while the ward's order is on, and moves on two ticks later",
          "[build][build_site][guard][guard_abort]") {
    Site s;
    s.sim.get_army(0)->set_extra_storage(100000.0, 100000.0);
    s.sim.get_army(0)->set_stored_resources(100000.0, 100000.0);
    s.engineer->add_category("ENGINEER");
    s.engineer->set_position({50.5f, 0.0f, 56.5f});
    s.engineer->place_now();
    Unit* g = guard_engineer(s, 53.5f, 56.5f, "uel0105");
    s.build("ueb1101", 50.0f, 52.0f, 1);
    g->push_command(guard_of(*s.engineer, 2), true);
    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {90.5f, 0.0f, 90.5f};
    move.command_id = 3;
    g->push_command(move, false);

    tick_until([&] { s.sim.tick(); }, "both build the frame", 300,
               [&] {
                   return s.built() && s.engineer->build_target_id() == s.built_id &&
                          g->build_target_id() == s.built_id;
               });
    for (int t = 0; t < 3; ++t) {
        s.sim.tick();
    }
    auto* frame = static_cast<Unit*>(s.sim.entity_registry().find(s.built_id));
    frame->add_category("STRUCTURE");
    frame->set_footprint_size(2.0f, 2.0f);
    frame->set_skirt(4.0f, 4.0f, -1.0f, -1.0f);
    s.engineer->set_build_rate(0.0001f);
    frame->set_fraction_complete(0.999f);

    s.sim.tick();
    CHECK(frame->fraction_complete() == 1.0f);
    CHECK_FALSE(frame->is_being_built());
    CHECK(s.ordered());
    REQUIRE(g->command_queue().size() == 3);
    CHECK(g->command_queue().front().from_guard);
    CHECK_FALSE(g->build_target_id());

    s.sim.tick();
    CHECK_FALSE(s.ordered());
    CHECK(g->command_queue().size() == 3);

    s.sim.tick();
    REQUIRE(g->command_queue().size() == 1);
    CHECK(g->command_queue().front().command_id == 3);
    CHECK(s.failed() == 1);
}

TEST_CASE("Sim::LocationIsFree counts a unit destroyed until it is gone at the tick's end, as "
          "Moho's entity queued for delete",
          "[build][build_site]") {
    Site s;
    const osc::sim::OccupancyRect cells{48, 48, 53, 53};
    Unit* tank = s.walker(0, 50.5f, 50.5f);
    s.sim.entity_registry().advance_coords();
    REQUIRE_FALSE(osc::sim::location_is_free(s.sim, nullptr, cells, false));
    s.sim.entity_registry().destroy(*tank);
    CHECK_FALSE(osc::sim::location_is_free(s.sim, nullptr, cells, false));
    s.sim.tick();
    CHECK(osc::sim::location_is_free(s.sim, nullptr, cells, false));
}

TEST_CASE("A factory whose build is cancelled waits for the unfinished unit its script "
          "destroys, as for any idle unit on its footprint, and starts its next build at its "
          "next look",
          "[build][build_site]") {
    Site s;
    Unit* factory = s.factory(80.5f, 50.5f);
    UnitCommand tank;
    tank.type = CommandType::BuildFactory;
    tank.blueprint_id = "uel0201";
    tank.command_id = 1;
    factory->push_command(tank, true);
    UnitCommand next = tank;
    next.blueprint_id = "ueb0101";
    next.command_id = 2;
    factory->push_command(next, false);
    s.sim.tick();
    REQUIRE(s.built());
    const osc::sim::EntityId first = s.built_id;
    s.built_id = {};
    factory->decrease_build_count(1, 1, s.sim.entity_registry(), s.L);
    s.sim.tick();
    CHECK_FALSE(s.built());
    CHECK_FALSE(s.sim.entity_registry().find(first));
    const int ticks =
        tick_until([&] { s.sim.tick(); }, "the factory builds", 100, [&] { return s.built(); });
    CHECK(ticks == 49);
}

TEST_CASE("SIM_TryToBuild asked for idle units sends off its army's resting land units with no "
          "order, one being built among them",
          "[build][build_site]") {
    Site s;
    Unit* frame = s.walker(0, 81.0f, 50.5f);
    frame->set_is_being_built(true);
    s.sim.tick();
    s.sim.tick();
    REQUIRE(frame->command_queue().empty());
    osc::sim::SimContext ctx = s.sim.sim_context();
    osc::sim::try_to_build(ctx, 0, osc::sim::OccupancyRect{78, 48, 83, 53}, true);
    CHECK(frame->stepping_aside());
}
