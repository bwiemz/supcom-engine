#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "blueprints/footprint.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/manipulator.hpp"
#include "sim/projectile.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <cstring>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using Catch::Approx;
using osc::f32;
using osc::sim::CollisionShape;
using osc::sim::CollisionShapeType;
using osc::sim::CommandType;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;
namespace oc = osc::blueprints::occupancy;

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

constexpr f32 kGround = 1000.0f / 128.0f;

void flat(SimState& sim) {
    std::vector<osc::u16> heights(129 * 129, 1000);
    osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
    sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
    sim.build_pathfinding_grid();
    sim.add_army("ARMY_1", "ARMY_1");
    sim.set_fog_of_war("none");
    sim.set_victory_condition("sandbox");
}

// UEB0101's deck, then a ramp rising 1 along x beside it.
std::vector<f32> decks() {
    return {-1.1f, -1.6f, 0.5f, 1.1f, -1.6f, 0.5f, -1.1f, 1.9f, 0.5f, 1.1f, 1.9f, 0.5f,
            1.1f,  -1.6f, 0.0f, 2.1f, -1.6f, 1.0f, 1.1f,  1.9f, 0.0f, 2.1f, 1.9f, 1.0f};
}

Unit* factory(SimState& sim, f32 x, f32 z, f32 box_x = 2.1f) {
    auto u = std::make_unique<Unit>();
    u->set_army(0);
    u->set_position({x, kGround, z});
    u->set_max_health(100.0f);
    u->set_health(100.0f);
    u->set_size_xz(4.2f, 4.4f);
    u->set_size_y(0.6f);
    CollisionShape box;
    box.type = CollisionShapeType::BOX;
    box.cy = 0.3f;
    box.sx = box_x;
    box.sy = 0.3f;
    box.sz = 2.2f;
    u->set_default_collision_shape(box);
    u->set_raised_platforms(decks());
    auto* raw = u.get();
    sim.entity_registry().register_entity(std::move(u));
    return raw;
}

Unit* tank(SimState& sim, f32 x, f32 z, const char* motion = "RULEUMT_Land") {
    auto u = std::make_unique<Unit>();
    u->set_army(0);
    u->set_max_speed(1.0f);
    u->set_motion_type(motion);
    u->set_position({x, kGround, z});
    u->set_max_health(100.0f);
    u->set_health(100.0f);
    u->set_size_xz(0.6f, 0.8f);
    u->set_size_y(0.4f);
    Unit::Drive drive;
    drive.max_accel = 50.0f;
    u->set_drive(drive);
    auto* raw = u.get();
    sim.entity_registry().register_entity(std::move(u));
    return raw;
}

constexpr f32 kSea = kGround + 4.0f;

osc::blueprints::Footprint water_footprint() {
    osc::blueprints::Footprint f;
    f.size_x = 1;
    f.size_z = 1;
    f.caps = oc::kLand | oc::kWater | oc::kSub;
    f.max_slope = 0.75f;
    f.max_water_depth = 100.0f;
    return f;
}

/// `flat`'s ground under 4 of water, with a class for `boat` to path as.
struct Sea {
    LuaGuard g;
    osc::blueprints::BlueprintStore store{g.L};
    SimState sim{g.L, &store};

    Sea() {
        osc::blueprints::NamedFootprint named;
        static_cast<osc::blueprints::Footprint&>(named) = water_footprint();
        named.name = "Boat1x1";
        store.add_footprint_class(named);
        sim.set_moho_pathing(true);
        flat(sim);
        std::vector<osc::u16> heights(129 * 129, 1000);
        osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), kSea, true));
        sim.build_pathfinding_grid();
    }
};

Unit* sea_factory(SimState& sim, f32 x, f32 z) {
    Unit* f = factory(sim, x, z);
    f->set_position({x, kSea, z});
    return f;
}

/// On the water, its script's OnLayerChange calls kept in the global `heard`.
Unit* boat(SimState& sim, f32 x, f32 z, const char* motion = "RULEUMT_AmphibiousFloating") {
    Unit* u = tank(sim, x, z, motion);
    osc::blueprints::UnitFootprints footprints;
    footprints.main = water_footprint();
    if (std::strcmp(motion, "RULEUMT_SurfacingSub") != 0) {
        footprints.main.caps = static_cast<osc::u8>(footprints.main.caps & ~oc::kSub);
    }
    footprints.main_class = 0;
    u->set_footprints(footprints);
    u->navigator().set_sim_state(&sim, u);
    Unit::Drive drive;
    drive.max_accel = 50.0f;
    drive.max_brake = 50.0f;
    drive.turn_rate = 12.0f;
    drive.turn_degrees = 720.0f;
    u->set_drive(drive);
    u->set_layer("Water");
    u->set_position({x, kSea, z});
    lua_State* L = sim.lua_state();
    const char* code = "heard = '' return {Layer = 'unset', OnLayerChange = "
                       "function(self, new, old) heard = heard .. new .. '<' .. old .. ' ' end}";
    REQUIRE(luaL_loadbuffer(L, code, std::strlen(code), "boat") == 0);
    REQUIRE(lua_pcall(L, 0, 1, 0) == 0);
    u->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));
    return u;
}

std::string heard(SimState& sim) {
    lua_State* L = sim.lua_state();
    lua_getglobal(L, "heard");
    std::string s = lua_tostring(L, -1);
    lua_pop(L, 1);
    return s;
}

void send(Unit* u, f32 x, f32 z) {
    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {x, 0.0f, z};
    u->push_command(move, true);
}

} // namespace

TEST_CASE("A land unit on a factory's deck stands on its raised platform", "[platforms]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    factory(sim, 64.0f, 64.0f);
    Unit* u = tank(sim, 64.0f, 64.5f);
    sim.tick();
    const auto* terrain = sim.terrain();
    CHECK(u->ground_y(terrain, 64.0f, 64.5f) == Approx(kGround + 0.5f));
    CHECK(u->ground_y(terrain, 65.6f, 64.5f) == Approx(kGround + 0.5f));
    CHECK(u->ground_y(terrain, 64.0f, 70.0f) == kGround);
    Unit* away = tank(sim, 64.0f, 72.0f);
    CHECK(away->ground_y(terrain, 64.0f, 64.5f) == kGround);
}

TEST_CASE("A unit driving off a deck rides it, and a dying factory's deck is gone", "[platforms]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* f = factory(sim, 64.0f, 64.0f);
    Unit* u = tank(sim, 64.0f, 64.0f);
    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {64.0f, 0.0f, 80.0f};
    u->push_command(move, true);
    sim.tick();
    sim.tick();
    REQUIRE(u->position().z > 64.0f);
    REQUIRE(u->position().z < 65.5f);
    CHECK(u->position().y == Approx(kGround + 0.5f));
    f->begin_dying();
    sim.tick();
    CHECK(u->position().y == kGround);
}

TEST_CASE("A hover unit stands on the deck its box met where it stood before its move",
          "[platforms]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    factory(sim, 64.0f, 64.0f, 1.0f);
    Unit* u = tank(sim, 65.25f, 64.0f, "RULEUMT_Hover");
    u->set_orientation(osc::sim::euler_to_quat(1.5707964f, 0.0f, 0.0f));
    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = {72.0f, 0.0f, 64.0f};
    u->push_command(move, true);
    f32 was = u->position().x;
    bool crossed = false;
    for (int i = 0; i < 40 && !crossed; ++i) {
        sim.tick();
        const f32 x = u->position().x;
        if (was - 0.4f < 65.0f && x - 0.4f > 65.0f) {
            crossed = true;
            CAPTURE(was, x);
            CHECK(u->position().y > kGround);
        }
        was = x;
    }
    CHECK(crossed);
}

namespace {

Unit* turner(SimState& sim, f32 x, f32 z, const char* motion) {
    Unit* u = tank(sim, x, z, motion);
    u->navigator().set_sim_state(&sim, u);
    Unit::Drive drive;
    drive.max_accel = 50.0f;
    drive.max_brake = 50.0f;
    drive.turn_rate = 12.0f;
    drive.turn_degrees = 720.0f;
    u->set_drive(drive);
    return u;
}

} // namespace

TEST_CASE("A unit on the land or hovering looks its deck up as it turns in place, not as it stands",
          "[platforms]") {
    const auto [motion, turns] = GENERATE(table<const char*, bool>({{"RULEUMT_Land", true},
                                                                    {"RULEUMT_Land", false},
                                                                    {"RULEUMT_Hover", true},
                                                                    {"RULEUMT_Hover", false}}));
    INFO(motion << (turns ? ", turning" : ", standing"));
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    const Unit* f = factory(sim, 64.0f, 64.0f);
    Unit* u = turner(sim, 64.0f, 64.5f, motion);
    for (int t = 0; t < 3; ++t) {
        sim.tick();
    }
    REQUIRE(u->raised_platform() == f);
    u->set_raised_platform_candidates({});
    if (turns) {
        u->set_attack_facing({1.0f, 0.0f, 0.0f});
    }
    int turning = 0;
    for (int t = 0; t < 5; ++t) {
        sim.tick();
        turning += u->turned_in_place() ? 1 : 0;
    }
    CHECK((turning > 0) == turns);
    CHECK((u->raised_platform() == nullptr) == turns);
}

TEST_CASE("Teleporting, a unit on the land keeps its deck as it turns in place; hovering, it "
          "looks it up",
          "[platforms]") {
    const auto [motion, teleporting] = GENERATE(table<const char*, bool>(
        {{"RULEUMT_Land", true}, {"RULEUMT_Land", false}, {"RULEUMT_Hover", true}}));
    INFO(motion << (teleporting ? ", teleporting" : ""));
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    const Unit* f = factory(sim, 64.0f, 64.0f);
    Unit* u = turner(sim, 64.0f, 64.5f, motion);
    for (int t = 0; t < 3; ++t) {
        sim.tick();
    }
    REQUIRE(u->raised_platform() == f);
    u->set_raised_platform_candidates({});
    u->set_unit_state(osc::sim::UnitState::Teleporting, teleporting);
    u->set_attack_facing({1.0f, 0.0f, 0.0f});
    int turning = 0;
    for (int t = 0; t < 5; ++t) {
        sim.tick();
        turning += u->turned_in_place() ? 1 : 0;
    }
    REQUIRE(turning > 0);
    CHECK((u->raised_platform() == f) == (teleporting && std::strcmp(motion, "RULEUMT_Land") == 0));
}

TEST_CASE("Teleporting, a unit coasting on the land isn't stood on the ground", "[platforms]") {
    const bool teleporting = GENERATE(true, false);
    INFO((teleporting ? "teleporting" : "not teleporting"));
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* u = turner(sim, 40.0f, 40.0f, "RULEUMT_Land");
    for (int t = 0; t < 3; ++t) {
        sim.tick();
    }
    REQUIRE(u->position().y == kGround);
    u->set_unit_state(osc::sim::UnitState::Teleporting, teleporting);
    u->set_position({40.0f, kGround + 1.0f, 40.0f});
    u->set_motion_velocity({0.3f, 0.0f, 0.0f});
    sim.tick();
    CHECK(u->position().x != 40.0f);
    CHECK((u->position().y == kGround + 1.0f) == teleporting);
}

TEST_CASE("A unit stands on no mobile unit's deck", "[platforms]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    Unit* rover = factory(sim, 64.0f, 64.0f);
    rover->set_motion_type("RULEUMT_Land");
    rover->set_max_speed(1.0f);
    Unit* u = tank(sim, 64.0f, 64.5f);
    sim.tick();
    CHECK(u->position().y == kGround);
}

TEST_CASE("Raised-platform structure index tracks creation, mobility, and destruction",
          "[platforms]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    CHECK(sim.entity_registry().raised_platform_structures().empty());

    Unit* f = factory(sim, 64.0f, 64.0f);
    Unit* u = tank(sim, 64.0f, 64.5f);
    REQUIRE(sim.entity_registry().raised_platform_structures().size() == 1);
    sim.tick();
    REQUIRE_FALSE(u->raised_platform_candidates().empty());
    CHECK(u->ground_y(sim.terrain(), 64.0f, 64.5f) == Approx(kGround + 0.5f));

    // Becoming mobile drops the structure from the platform index; returning to immobile restores
    // it.
    f->set_motion_type("RULEUMT_Land");
    CHECK(sim.entity_registry().raised_platform_structures().empty());
    f->set_motion_type("RULEUMT_None");
    CHECK(sim.entity_registry().raised_platform_structures().size() == 1);

    // Destroying the last platform structure leaves the index empty and clears stale candidates on
    // the next moving/surface-collision tick via the empty fast-path.
    sim.entity_registry().destroy(*f);
    sim.tick();
    CHECK(sim.entity_registry().raised_platform_structures().empty());
    u->set_surface_collision(true);
    sim.tick();
    CHECK(u->raised_platform_candidates().empty());
    CHECK(u->ground_y(sim.terrain(), 64.0f, 64.5f) == kGround);
}

TEST_CASE("Overlapping raised-platform structures break a tie in the collision cells' order: "
          "the last linked first",
          "[platforms][surface_collision]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    flat(sim);
    sim.build_spatial_grid();

    Unit* f1 = factory(sim, 64.0f, 64.0f);
    Unit* f2 = factory(sim, 64.0f, 64.0f);
    f2->set_raised_platforms(
        {-1.1f, -1.6f, 0.8f, 1.1f, -1.6f, 0.8f, -1.1f, 1.9f, 0.8f, 1.1f, 1.9f, 0.8f});
    sim.tick();
    REQUIRE(sim.entity_registry().raised_platform_structures().size() == 2);
    REQUIRE(sim.entity_registry().raised_platform_structures()[0] == f1);

    Unit* u = tank(sim, 64.0f, 64.5f);
    sim.tick();
    REQUIRE(u->raised_platform() == f2);
    CHECK(u->ground_y(sim.terrain(), 64.0f, 64.5f) == Approx(kGround + 0.8f));
}

TEST_CASE("Workers on vs off match bit-for-bit when a factory dies mid-tick under a rolling unit",
          "[platforms][determinism]") {
    auto run_scene = [](bool force_serial) -> std::tuple<f32, osc::u64, bool> {
        LuaGuard g;
        SimState sim(g.L, nullptr);
        sim.set_force_serial_units(force_serial);
        flat(sim);
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_alliance(0, 1, osc::sim::Alliance::Enemy);
        sim.set_alliance(1, 0, osc::sim::Alliance::Enemy);
        sim.build_spatial_grid();
        // Spawn enough active moving units first so decoy #0 triggers dispatch_unit_spec while
        // the factory is still alive, before the killer projectile steps mid-tick.
        for (int i = 0; i < 40; ++i) {
            Unit* d = tank(sim, 20.0f + static_cast<f32>(i) * 1.5f, 20.0f);
            UnitCommand m;
            m.type = CommandType::Move;
            m.target_pos = {20.0f + static_cast<f32>(i) * 1.5f, 0.0f, 35.0f};
            d->push_command(m, true);
        }
        Unit* f = factory(sim, 64.0f, 64.0f);
        f->set_army(0);
        f->set_max_health(50.0f);
        f->set_health(50.0f);
        // Bind a minimal Damage global so Projectile::deal_engine_damage triggers f->begin_dying()
        // mid-tick (leaving f alive-but-dying during u's step, the exact 1.7 race).
        lua_pushlightuserdata(g.L, f);
        lua_pushcclosure(
            g.L,
            [](lua_State* L) -> int {
                auto* fac = static_cast<Unit*>(lua_touserdata(L, lua_upvalueindex(1)));
                if (fac) fac->begin_dying();
                return 0;
            },
            1);
        lua_setglobal(g.L, "Damage");
        // Projectile registered AFTER the decoys (so parallel prepass runs while f is alive)
        // and BEFORE u (so it impacts and kills f mid-tick before u steps).
        auto proj = std::make_unique<osc::sim::Projectile>();
        proj->set_army(1);
        proj->set_position({64.0f, kGround + 0.3f, 60.0f});
        proj->velocity = {0.0f, 0.0f, 25.0f};
        proj->ballistic_accel = 0.0f;
        proj->damage_amount = 500.0f;
        proj->engine_damage = true;
        proj->collide_entity = true;
        proj->collide_surface = false;
        sim.entity_registry().register_entity(std::move(proj));

        Unit* u = tank(sim, 64.0f, 64.5f);
        u->set_army(0);
        UnitCommand roll;
        roll.type = CommandType::Move;
        roll.target_pos = {74.0f, 0.0f, 64.5f};
        u->push_command(roll, true);
        sim.tick();
        sim.tick();
        sim.tick();
        const f32 y = u->position().y;
        const osc::u64 cs = sim.compute_sync_checksum();
        const bool died = f->is_dying() || f->destroyed();
        return {y, cs, died};
    };

    const auto [y_par, cs_par, died_par] = run_scene(false);
    const auto [y_ser, cs_ser, died_ser] = run_scene(true);
    CHECK(died_par);
    CHECK(died_ser);
    CHECK(y_par == y_ser);
    CHECK(cs_par == cs_ser);
}

TEST_CASE("A floating unit tells its script as it leaves the deck it is on", "[platforms][water]") {
    Sea w;
    SimState& sim = w.sim;
    sea_factory(sim, 64.0f, 64.0f);
    Unit* u = boat(sim, 63.5f, 64.0f);
    send(u, 72.0f, 64.0f);
    int on_deck = 0;
    int off = 0;
    for (int t = 0; t < 100; ++t) {
        sim.tick();
        const f32 x = u->position().x;
        CAPTURE(t, x);
        if (x == 63.5f) {
            continue;
        }
        if (u->raised_platform()) {
            ++on_deck;
            CHECK(heard(sim).empty());
        } else {
            ++off;
        }
        CHECK(u->layer() == "Water");
    }
    CHECK(on_deck > 0);
    CHECK(off > 0);
    CHECK(u->raised_platform() == nullptr);
    CHECK(heard(sim) == "Water<Land ");
}

TEST_CASE("A floating unit beside a deck hears of no layer change", "[platforms][water]") {
    Sea w;
    SimState& sim = w.sim;
    sea_factory(sim, 64.0f, 64.0f);
    Unit* u = boat(sim, 60.0f, 70.0f);
    send(u, 68.0f, 70.0f);
    for (int t = 0; t < 100; ++t) {
        sim.tick();
        CHECK(u->raised_platform() == nullptr);
    }
    REQUIRE(u->position().x > 66.0f);
    CHECK(heard(sim).empty());
}

TEST_CASE("A floating unit that stays on a deck hears of no layer change", "[platforms][water]") {
    Sea w;
    SimState& sim = w.sim;
    sea_factory(sim, 64.0f, 64.0f);
    Unit* u = boat(sim, 63.5f, 64.0f);
    send(u, 64.5f, 64.0f);
    for (int t = 0; t < 40; ++t) {
        sim.tick();
    }
    REQUIRE(u->position().x > 63.6f);
    CHECK(u->raised_platform() != nullptr);
    CHECK(u->position().y == kSea);
    CHECK(heard(sim).empty());
}

TEST_CASE("A floating unit warped off its deck hears of leaving it as it turns in place",
          "[platforms][water]") {
    // A turn in place is a move to Moho's CalcMoveCommon.
    Sea w;
    SimState& sim = w.sim;
    sea_factory(sim, 64.0f, 64.0f);
    Unit* u = boat(sim, 63.5f, 64.0f);
    send(u, 64.5f, 64.0f);
    for (int t = 0; t < 40; ++t) {
        sim.tick();
    }
    REQUIRE(u->raised_platform() != nullptr);
    u->warp(sim.terrain(), {67.0f, kSea, 64.0f}, sim.lua_state());
    u->set_attack_facing({-1.0f, 0.0f, 0.0f});
    int turning = 0;
    for (int t = 0; t < 10; ++t) {
        sim.tick();
        turning += u->turned_in_place() ? 1 : 0;
        CHECK(heard(sim) == "Water<Land ");
    }
    CHECK(turning > 1);
    CHECK(u->raised_platform() == nullptr);
}

TEST_CASE("A floating unit warped off its deck keeps it while it stands, and hears of leaving it "
          "as it moves",
          "[platforms][water]") {
    Sea w;
    SimState& sim = w.sim;
    const Unit* f = sea_factory(sim, 64.0f, 64.0f);
    Unit* u = boat(sim, 63.5f, 64.0f);
    send(u, 64.5f, 64.0f);
    for (int t = 0; t < 40; ++t) {
        sim.tick();
    }
    REQUIRE(u->raised_platform() == f);
    u->warp(sim.terrain(), {54.0f, kSea, 64.0f}, sim.lua_state());
    for (int t = 0; t < 10; ++t) {
        sim.tick();
        CHECK(u->raised_platform() == f);
    }
    CHECK(heard(sim).empty());
    send(u, 54.0f, 90.0f);
    int moved_at = -1;
    for (int t = 0; t < 30 && moved_at < 0; ++t) {
        sim.tick();
        if (u->position().z != 64.0f) {
            moved_at = t;
        }
    }
    REQUIRE(moved_at >= 0);
    CHECK(heard(sim) == "Water<Land ");
}

TEST_CASE("A floating unit standing as a factory's box comes to meet its own hears of leaving it "
          "as it moves off",
          "[platforms][water]") {
    Sea w;
    SimState& sim = w.sim;
    Unit* u = boat(sim, 64.0f, 66.58f);
    u->add_category("NAVAL");
    for (int t = 0; t < 5; ++t) {
        sim.tick();
    }
    sea_factory(sim, 64.0f, 64.0f);
    for (int t = 0; t < 3; ++t) {
        sim.tick();
    }
    CHECK(u->raised_platform() == nullptr);
    send(u, 64.0f, 90.0f);
    for (int t = 0; t < 30; ++t) {
        sim.tick();
    }
    REQUIRE(u->position().z > 68.0f);
    CHECK(heard(sim) == "Water<Land ");
}

TEST_CASE("A deck destroyed under a floating unit is no deck it leaves", "[platforms][water]") {
    Sea w;
    SimState& sim = w.sim;
    Unit* f = sea_factory(sim, 64.0f, 64.0f);
    Unit* u = boat(sim, 63.5f, 64.0f);
    send(u, 72.0f, 64.0f);
    for (int t = 0; t < 5; ++t) {
        sim.tick();
    }
    REQUIRE(u->raised_platform() == f);
    sim.entity_registry().destroy(*f);
    for (int t = 0; t < 60; ++t) {
        sim.tick();
    }
    REQUIRE(u->position().x > 67.0f);
    CHECK(heard(sim).empty());
}

TEST_CASE("A sub on a deck names the Water layer as it leaves it", "[platforms][water]") {
    Sea w;
    SimState& sim = w.sim;
    sea_factory(sim, 64.0f, 64.0f);
    Unit* u = boat(sim, 63.5f, 64.0f, "RULEUMT_SurfacingSub");
    u->set_elevation_target(-1.5f);
    u->set_dive_surface_speed(5.0f);
    send(u, 64.5f, 64.0f);
    for (int t = 0; t < 40; ++t) {
        sim.tick();
    }
    REQUIRE(u->raised_platform() != nullptr);
    UnitCommand dive;
    dive.type = CommandType::Dive;
    u->push_command(dive, true);
    for (int t = 0; t < 60; ++t) {
        sim.tick();
    }
    REQUIRE(u->layer() == "Sub");
    CHECK(heard(sim) == "Sub<Water ");

    send(u, 72.0f, 64.0f);
    for (int t = 0; t < 60; ++t) {
        sim.tick();
    }
    REQUIRE(u->position().x > 67.0f);
    CHECK(u->layer() == "Sub");
    CHECK(u->position().y == Approx(kSea - 1.5f));
    CHECK(heard(sim) == "Sub<Water Water<Land ");
}
