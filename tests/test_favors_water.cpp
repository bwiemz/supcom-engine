#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "blueprints/blueprint_store.hpp"
#include "blueprints/footprint.hpp"
#include "core/worker_pool.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/game_setup.hpp"
#include "sim/manipulator.hpp"
#include "sim/occupancy.hpp"
#include "sim/sim_state.hpp"
#include "sim/state_io.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"
#include "support/tick_until.hpp"

extern "C" {
#include <lua.h>
}

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using osc::f32;
using osc::blueprints::NamedFootprint;
using osc::blueprints::UnitFootprints;
using osc::sim::CommandType;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::UnitCommand;
using osc::sim::Vector3;
using PathState = osc::sim::path::PathNavigator::State;
using osc::test::tick_until;
namespace oc = osc::blueprints::occupancy;

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

constexpr f32 kWater = 5.0f;

bool dry(f32 x, f32 z) {
    return x >= 60.0f && x <= 68.0f && z < 96.0f;
}

// A sea 2 deep, but for a low strip of land from x = 60 to 68, with gentle
// shores, that ends at z = 96.
std::unique_ptr<osc::map::Terrain> sea_terrain() {
    std::vector<osc::u16> heights(129 * 129, 384);
    for (size_t z = 0; z < 96; ++z) {
        for (size_t x = 56; x <= 72; ++x) {
            const int from_shore =
                std::min<int>(static_cast<int>(x) - 56, 72 - static_cast<int>(x));
            heights[z * 129 + x] = static_cast<osc::u16>(384 + std::min(from_shore, 4) * 80);
        }
    }
    osc::map::Heightmap hm(128, 128, 1.0f / 128.0f, std::move(heights));
    return std::make_unique<osc::map::Terrain>(std::move(hm), kWater, true);
}

void sea(SimState& sim) {
    sim.set_terrain(sea_terrain());
    sim.build_pathfinding_grid();
    sim.add_army("ARMY_1", "ARMY_1");
    sim.set_fog_of_war("none");
    sim.set_victory_condition("sandbox");
}

Unit* salem(SimState& sim, f32 x, f32 z, bool favors_water = true) {
    auto u = std::make_unique<Unit>();
    u->set_army(0);
    u->set_max_speed(20.0f);
    u->set_motion_type("RULEUMT_AmphibiousFloating");
    u->set_position({x, kWater, z});
    u->set_max_health(100.0f);
    u->set_health(100.0f);
    Unit::Drive drive;
    drive.max_accel = 50.0f;
    drive.max_brake = 50.0f;
    u->set_drive(drive);
    UnitFootprints f;
    f.main.size_x = 5;
    f.main.size_z = 5;
    f.main.caps = oc::kLand | oc::kWater;
    f.alt.size_x = 4;
    f.alt.size_z = 4;
    f.alt.caps = oc::kWater;
    u->set_footprints(f);
    if (favors_water) {
        u->add_category("FAVORSWATER");
    }
    auto* raw = u.get();
    sim.entity_registry().register_entity(std::move(u));
    return raw;
}

UnitCommand move_to(Vector3 at, osc::u32 id = 0) {
    UnitCommand c;
    c.type = CommandType::Move;
    c.target_pos = at;
    c.command_id = id;
    return c;
}

} // namespace

TEST_CASE("A FAVORSWATER unit on water paths on its alt footprint to water, not to land",
          "[favorswater]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    sea(sim);
    Unit* to_water = salem(sim, 20.0f, 20.0f);
    to_water->push_command(move_to({40.0f, 0.0f, 20.0f}), true);
    Unit* to_land = salem(sim, 20.0f, 60.0f);
    to_land->push_command(move_to({64.0f, 0.0f, 60.0f}), true);
    Unit* plain = salem(sim, 20.0f, 100.0f, false);
    plain->push_command(move_to({40.0f, 0.0f, 100.0f}), true);
    sim.tick();
    CHECK(to_water->footprint().caps == oc::kWater);
    CHECK(to_land->footprint().caps == (oc::kLand | oc::kWater));
    CHECK(plain->footprint().caps == (oc::kLand | oc::kWater));
}

TEST_CASE("A FAVORSWATER group keeps to water only if all its destinations are on water",
          "[favorswater]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    sea(sim);
    Unit* a = salem(sim, 20.0f, 20.0f);
    Unit* b = salem(sim, 20.0f, 30.0f);
    a->push_command(move_to({40.0f, 0.0f, 20.0f}, 7), true);
    b->push_command(move_to({64.0f, 0.0f, 30.0f}, 7), true);
    Unit* c = salem(sim, 20.0f, 100.0f);
    Unit* d = salem(sim, 20.0f, 110.0f);
    c->push_command(move_to({40.0f, 0.0f, 100.0f}, 8), true);
    d->push_command(move_to({40.0f, 0.0f, 110.0f}, 8), true);
    sim.tick();
    CHECK(a->footprint().caps == (oc::kLand | oc::kWater));
    CHECK(b->footprint().caps == (oc::kLand | oc::kWater));
    CHECK(c->footprint().caps == oc::kWater);
    CHECK(d->footprint().caps == oc::kWater);
}

TEST_CASE("A FAVORSWATER unit sails round a strip of land it could cross", "[favorswater]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    sea(sim);
    Unit* u = salem(sim, 40.0f, 40.0f);
    u->push_command(move_to({90.0f, 0.0f, 40.0f}), true);
    bool landed = false;
    for (int t = 0; t < 400; ++t) {
        sim.tick();
        landed = landed || dry(u->position().x, u->position().z);
    }
    CHECK(u->position().x > 85.0f);
    CHECK_FALSE(landed);
}

TEST_CASE("FAF's ForceAltFootprint holds a unit to its alt footprint", "[favorswater]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    sea(sim);
    Unit* u = salem(sim, 20.0f, 60.0f, false);
    u->set_force_alt_footprint(true);
    u->push_command(move_to({64.0f, 0.0f, 60.0f}), true);
    sim.tick();
    CHECK(u->footprint().caps == oc::kWater);
    u->set_force_alt_footprint(false);
    CHECK(u->footprint().caps == (oc::kLand | oc::kWater));
}

namespace {

NamedFootprint footprint_class(const char* name, int size, osc::u8 caps, f32 min_depth,
                               f32 max_depth) {
    NamedFootprint f;
    f.name = name;
    f.size_x = static_cast<osc::u8>(size);
    f.size_z = static_cast<osc::u8>(size);
    f.caps = caps;
    f.min_water_depth = min_depth;
    f.max_water_depth = max_depth;
    f.max_slope = 0.75f;
    return f;
}

// Retail's URS0201 as Moho paths it: WaterLand5x5, and Water4x4 for its
// AltMotionType.
struct MohoSea {
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    SimState sim{state.raw(), &store};

    explicit MohoSea(const std::string& physics = "") {
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 3;
        store.add_footprint_class(footprint_class("WaterLand5x5", 5, oc::kLand | oc::kWater, 0, 5));
        store.add_footprint_class(footprint_class("Water4x4", 4, oc::kWater, 1.5f, 0));
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        sim.set_terrain(sea_terrain());
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.set_game_setup(game);
        sim.set_moho_pathing(true);
        lua_State* L = state.raw();
        REQUIRE(state
                    .do_string("return {BlueprintId = 'salem', Categories = {'NAVAL', 'MOBILE',"
                               " 'FAVORSWATER'}, Defense = {MaxHealth = 100},"
                               " Footprint = {SizeX = 2, SizeZ = 8}, SizeX = 1.5, SizeZ = 5.4,"
                               " Physics = {MotionType = 'RULEUMT_AmphibiousFloating',"
                               " AltMotionType = 'RULEUMT_Water', MaxSpeed = 20,"
                               " MaxAcceleration = 50, MaxBrake = 50, TurnRate = 720" +
                               physics + "}}")
                    .ok());
        store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
        lua_pop(L, 1);
        store.expose_to_lua(L);
        REQUIRE(state
                    .do_string("Plain = setmetatable({}, {__index = moho.unit_methods})"
                               " Plain.__index = Plain")
                    .ok());
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        lua_pushstring(L, "salem");
        lua_getglobal(L, "Plain");
        lua_rawset(L, -3);
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0);
    }

    Unit* make(f32 x, f32 z) {
        REQUIRE(state
                    .do_string("made = CreateUnit('salem', 1, " + std::to_string(x) + ", 5, " +
                               std::to_string(z) + ")")
                    .ok());
        Unit* found = nullptr;
        sim.entity_registry().for_each_unit([&](osc::sim::Entity& e) {
            if (e.position().x == x && e.position().z == z) {
                found = static_cast<Unit*>(&e);
            }
        });
        REQUIRE(found);
        return found;
    }
};

} // namespace

TEST_CASE("With Moho pathing a FAVORSWATER unit sails round a strip of land it could cross",
          "[favorswater]") {
    MohoSea w;
    Unit* u = w.make(40.0f, 40.0f);
    u->push_command(move_to({90.0f, 0.0f, 40.0f}), true);
    bool landed = false;
    bool moho = false;
    tick_until(
        [&] {
            w.sim.tick();
            landed = landed || dry(u->position().x, u->position().z);
            moho = moho || u->navigator().moho_active();
        },
        "the unit finishes its move", 600, [&] { return u->command_queue().empty(); });
    CHECK(moho);
    CHECK(u->position().x > 85.0f);
    CHECK_FALSE(landed);
}

TEST_CASE("With Moho pathing a FAVORSWATER unit takes its alt footprint as it asks its way to "
          "water, and its own once its move ends or is aborted",
          "[favorswater]") {
    const bool to_water = GENERATE(true, false);
    const bool aborted = GENERATE(false, true);
    INFO("to water " << to_water << ", aborted " << aborted);
    MohoSea w;
    Unit* u = w.make(40.0f, 40.0f);
    u->push_command(move_to({to_water ? 50.0f : 64.0f, 0.0f, 40.0f}), true);
    tick_until([&] { w.sim.tick(); }, "it asks its way", 5,
               [&] { return u->navigator().moho_path().state() != PathState::Idle; });
    CHECK(u->uses_alt_footprint() == to_water);
    CHECK(u->navigator().moho_path().finder().footprint_class() == u->footprint_class());
    if (aborted) {
        u->clear_commands();
        u->navigator().abort_move();
    } else {
        tick_until([&] { w.sim.tick(); }, "the move ends", 600,
                   [&] { return u->command_queue().empty(); });
    }
    CHECK_FALSE(u->uses_alt_footprint());
    CHECK(u->footprint().caps == (oc::kLand | oc::kWater));
}

TEST_CASE("With Moho pathing a FAVORSWATER unit's goal is the cell the footprint it has takes "
          "there, its alt one only if it had it before it asks its way",
          "[favorswater]") {
    const bool moving = GENERATE(false, true);
    INFO("moving " << moving);
    MohoSea w;
    Unit* u = w.make(40.0f, 40.0f);
    const osc::blueprints::Footprint own = u->footprint();
    if (moving) {
        u->push_command(move_to({30.0f, 0.0f, 20.0f}), true);
        tick_until([&] { w.sim.tick(); }, "it asks its way", 5,
                   [&] { return u->uses_alt_footprint(); });
    }
    const osc::blueprints::Footprint& had = moving ? u->alt_footprint() : own;
    const osc::blueprints::Footprint& other = moving ? own : u->alt_footprint();
    u->set_path_goal({50.6f, 5.0f, 40.6f}, w.sim.sim_context(), false, nullptr, true);
    u->navigator().navigate(*u);
    const osc::sim::OccupancyRect at = osc::sim::footprint_rect(had, 50.6f, 40.6f);
    REQUIRE(osc::sim::footprint_rect(other, 50.6f, 40.6f).x0 != at.x0);
    CHECK(u->navigator().moho_path().goal().outer.x0 == at.x0);
    CHECK(u->navigator().moho_path().goal().outer.z0 == at.z0);
    CHECK(u->uses_alt_footprint());
}

TEST_CASE("With Moho pathing a FAVORSWATER unit tests the water at the centre of the cell its "
          "footprint takes at its goal, not at the goal's point, with an order and without",
          "[favorswater]") {
    const bool shore = GENERATE(true, false);
    const bool by_order = GENERATE(true, false);
    INFO("at the shore " << shore << ", by an order " << by_order);
    MohoSea w;
    Unit* u = w.make(40.0f, 40.0f);
    const Vector3 to{shore ? 59.1f : 50.0f, 5.0f, 40.5f};
    const osc::map::Terrain& terrain = *w.sim.terrain();
    REQUIRE(terrain.get_terrain_height(to.x, to.z) < kWater);
    const osc::blueprints::Footprint own = u->footprint();
    const osc::sim::OccupancyRect at = osc::sim::footprint_rect(own, to.x, to.z);
    const f32 centre = static_cast<f32>(at.x0) + static_cast<f32>(own.size_x) * 0.5f;
    REQUIRE((terrain.get_terrain_height(centre, to.z) > kWater) == shore);
    if (by_order) {
        u->push_command(move_to(to), true);
        tick_until([&] { w.sim.tick(); }, "it asks its way", 5,
                   [&] { return u->navigator().moho_path().state() != PathState::Idle; });
    } else {
        u->set_path_goal(to, w.sim.sim_context(), false, nullptr, true);
        u->navigator().navigate(*u);
        REQUIRE(u->navigator().moho_path().goal().outer.x0 == at.x0);
    }
    CHECK(u->uses_alt_footprint() == !shore);
}

TEST_CASE("A unit without BackUpDistance backs up within three times its length",
          "[blueprint-defaults]") {
    MohoSea w;
    // RUnitBlueprintPhysics: a negative (unset) BackUpDistance becomes
    // SizeZ x 3, which retail's /synclog beat 0 holds for all 495 such units.
    CHECK(std::abs(w.make(40.0f, 40.0f)->drive().backup_distance - 16.2f) < 1e-4f);
}

TEST_CASE("A unit without LifeBarSize has Moho's 1", "[blueprint-defaults]") {
    MohoSea w;
    // retail's /synclog beat 0: the 12 units that leave it out hold 1.
    CHECK(w.make(40.0f, 40.0f)->life_bar().size == 1.0f);
}

TEST_CASE("A floating unit's hull rocks by its blueprint's RollDamping and RollStability",
          "[blueprint-defaults]") {
    struct Case {
        const char* physics;
        f32 damping;
        f32 stability;
    };
    const Case c = GENERATE(Case{"", 0.5f, 0.2f}, Case{", RollDamping = 0.25", 0.25f, 0.2f},
                            Case{", RollStability = 0.4", 0.5f, 0.4f},
                            Case{", RollDamping = 0.25, RollStability = 0.4", 0.25f, 0.4f});
    CAPTURE(c.physics);
    MohoSea w(c.physics);
    Unit* u = w.make(40.0f, 40.0f);
    REQUIRE(u->layer() == "Water");
    REQUIRE_FALSE(u->is_naval());
    u->add_recoil_impulse({4.0f, 0.0f, 0.0f});
    const f32 pushed = u->recoil_impulse().x;
    REQUIRE(pushed > 0.3f);
    u->push_command(move_to({40.0f, 0.0f, 60.0f}), true);
    tick_until([&] { w.sim.tick(); }, "the hull first rocks", 20,
               [&] { return u->body_tilt().x != 0.0f; });
    const f32 tilt = pushed * (1.0f - c.damping);
    CHECK(std::abs(u->body_tilt().x - tilt) < 1e-5f);
    CHECK(std::abs(u->recoil_impulse().x - (tilt - tilt * c.stability)) < 1e-5f);
}

TEST_CASE("Moho replaces a mobile unit's footprint and skirt with its class's", "[footprints]") {
    MohoSea w;
    Unit* u = w.make(40.0f, 40.0f);
    // The .bp's 2 x 8 resolves to WaterLand5x5, and ranges, formations and
    // steering read that: retail's /synclog beat 0 holds the class's size for
    // all 134 ground-mobile units, and a skirt the .bp leaves out as it.
    CHECK(u->footprint_size_x() == 5.0f);
    CHECK(u->footprint_size_z() == 5.0f);
    CHECK(u->skirt_size_x() == 5.0f);
    CHECK(u->skirt_size_z() == 5.0f);
}

TEST_CASE("FAF's Unit:ForceAltFootprint sets and clears the forced alt footprint",
          "[favorswater]") {
    MohoSea w;
    Unit* u = w.make(40.0f, 40.0f);
    REQUIRE(u->footprint().caps == (oc::kLand | oc::kWater));
    REQUIRE(w.state.do_string("made:ForceAltFootprint(true)").ok());
    CHECK(u->footprint().caps == oc::kWater);
    CHECK(u->footprint().min_water_depth == 1.5f);
    REQUIRE(w.state.do_string("made:ForceAltFootprint(false)").ok());
    CHECK(u->footprint().caps == (oc::kLand | oc::kWater));
}

TEST_CASE("FAVORSWATER group cache invalidates on dying, front-order change, terrain flatten, and "
          "StateIO load",
          "[favorswater][save]") {
    LuaGuard g;
    SimState sim(g.L, nullptr);
    sea(sim);

    // >8 units sharing command_id 77: all on water, bound for water -> alt footprint.
    std::vector<Unit*> group;
    for (int i = 0; i < 10; ++i) {
        Unit* u = salem(sim, 20.0f, 15.0f + static_cast<f32>(i * 6));
        u->push_command(move_to({40.0f, 0.0f, 15.0f + static_cast<f32>(i * 6)}, 77), true);
        group.push_back(u);
    }
    // Add one unit on land with the same order: whole group falls back to main footprint.
    Unit* straggler = salem(sim, 64.0f, 20.0f);
    straggler->push_command(move_to({40.0f, 0.0f, 20.0f}, 77), true);
    sim.tick();
    CHECK(group.front()->footprint().caps == (oc::kLand | oc::kWater));

    // Once straggler starts dying, cache invalidates and the remaining water group switches to alt.
    straggler->begin_dying();
    for (Unit* u : group) {
        u->push_command(move_to({40.0f, 0.0f, u->position().z}, 77), true);
    }
    sim.tick();
    for (const Unit* u : group) {
        CHECK(u->footprint().caps == oc::kWater);
    }

    // Front-order change on a single holder: unit 0 has [land(99), water(88)], others have
    // water(88).
    Unit* a = salem(sim, 20.0f, 100.0f);
    Unit* b = salem(sim, 20.0f, 110.0f);
    a->push_command(move_to({64.0f, 0.0f, 20.0f}, 99), true);
    a->push_command(move_to({40.0f, 0.0f, 100.0f}, 88), false);
    b->push_command(move_to({40.0f, 0.0f, 110.0f}, 88), true);
    sim.tick();
    CHECK(b->footprint().caps == (oc::kLand | oc::kWater));

    // Popping a's land front order leaves 88 at the front -> cache invalidates and b takes water.
    auto ctx = sim.sim_context();
    a->remove_command(99, ctx);
    b->push_command(move_to({42.0f, 0.0f, 110.0f}, 88), true);
    sim.tick();
    CHECK(b->footprint().caps == oc::kWater);

    // Raising the destination terrain above water invalidates the cached result.
    REQUIRE(sim.flatten_map_rect(38, 106, 8, 8, kWater + 3.0f));
    b->push_command(move_to({43.0f, 0.0f, 110.0f}, 88), true);
    sim.tick();
    CHECK(b->footprint().caps == (oc::kLand | oc::kWater));

    // StateIO save/load round-trip rebuilds command_holders_ cleanly.
    const auto bytes = osc::sim::save_sim_state(sim);
    LuaGuard g2;
    SimState loaded(g2.L, nullptr);
    sea(loaded);
    REQUIRE(osc::sim::load_sim_state(loaded, bytes).empty());
    loaded.tick();
    auto* loaded_first =
        static_cast<Unit*>(loaded.entity_registry().find(group.front()->entity_id()));
    REQUIRE(loaded_first != nullptr);
    CHECK(loaded_first->footprint().caps == oc::kWater);
}

TEST_CASE("An amphibious floater crosses shallow water slower, on workers as without them",
          "[spline][determinism]") {
    struct Case {
        const char* physics;
        f32 share;
    };
    const Case c = GENERATE(Case{", LayerChangeOffsetHeight = -1", 2.0f / 3.0f},
                            Case{", LayerChangeOffsetHeight = -0.5", 1.0f}, Case{"", 1.0f});
    CAPTURE(c.physics);
    struct PoolRestore {
        ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    } restore;
    const auto cross = [&](bool pool) {
        osc::WorkerPool::instance().set_enabled(pool);
        MohoSea w(c.physics);
        w.sim.set_force_serial_units(!pool);
        w.sim.set_force_serial_orders(!pool);
        w.sim.build_spatial_grid();
        // The steering makes splines on workers from 128 units on.
        std::vector<Unit*> units;
        for (int i = 0; i < 160; ++i) {
            const int column = i % 16;
            const int row = i / 16;
            const f32 x = (column < 8 ? 6.0f : 30.0f) + static_cast<f32>(column) * 6.0f;
            const f32 z = 6.0f + static_cast<f32>(row) * 6.0f;
            units.push_back(w.make(x, z));
            units.back()->push_command(move_to({x, 0.0f, z + 36.0f}), true);
        }
        std::vector<osc::u32> sums;
        f32 fastest = 0.0f;
        for (int t = 0; t < 40; ++t) {
            const Vector3 was = units[0]->position();
            w.sim.tick();
            sums.push_back(w.sim.beat_checksum().total());
            const Vector3& now = units[0]->position();
            fastest = std::max(fastest, std::hypot(now.x - was.x, now.z - was.z));
        }
        CHECK(std::abs(fastest - 2.0f * c.share) < 1e-3f);
        return sums;
    };
    CHECK(cross(true) == cross(false));
}
