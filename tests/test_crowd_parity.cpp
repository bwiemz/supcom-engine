// A crowd must play the same whether the pool's threads look ahead for it or the main thread does
// everything itself: the passes that share their work (navigation, weapons, intel, the influence
// map, the arms' poses) start doing so only past a few hundred units, which no smaller test has.

#include <catch2/catch_test_macros.hpp>

#include "blueprints/blueprint_store.hpp"
#include "blueprints/footprint.hpp"
#include "core/worker_pool.hpp"
#include "lua/lua_state.hpp"
#include "lua/moho_bindings.hpp"
#include "lua/sim_bindings.hpp"
#include "map/heightmap.hpp"
#include "map/intel_grid.hpp"
#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/bone_data.hpp"
#include "sim/category_expr.hpp"
#include "sim/influence_map.hpp"
#include "sim/manipulator.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"

extern "C" {
#include <lua.h>
}

#include <bit>
#include <memory>
#include <string>
#include <vector>

using osc::f32;
using osc::i32;
using osc::u32;
using osc::u8;
using osc::sim::Unit;
namespace oc = osc::blueprints::occupancy;

namespace {

constexpr u32 kMap = 256;
constexpr int kSide = 18; ///< each army's block of tanks: kSide * kSide

struct PoolRestore {
    PoolRestore() = default;
    ~PoolRestore() { osc::WorkerPool::instance().set_enabled(true); }
    PoolRestore(const PoolRestore&) = delete;
    PoolRestore& operator=(const PoolRestore&) = delete;
    PoolRestore(PoolRestore&&) = delete;
    PoolRestore& operator=(PoolRestore&&) = delete;
};

osc::sim::BoneData turret_bones() {
    osc::sim::BoneData bd;
    bd.model_scale = 1.0f;
    bd.bones.resize(3);
    bd.bones[0].name = "root";
    bd.bones[0].parent_index = -1;
    bd.bones[1].name = "turret";
    bd.bones[1].parent_index = 0;
    bd.bones[1].local_position = {0.0f, 0.5f, 0.0f};
    bd.bones[1].world_position = {0.0f, 0.5f, 0.0f};
    bd.bones[2].name = "barrel";
    bd.bones[2].parent_index = 1;
    bd.bones[2].local_position = {0.0f, 0.1f, 0.3f};
    bd.bones[2].world_position = {0.0f, 0.6f, 0.3f};
    return bd;
}

struct Drive {
    const char* speed = "4";
    const char* accel = "4";
    const char* size = "0.7";
    const char* length = "0.9";
    bool collision_cells = false;
};

/// Two armies of tanks on a gentle slope, ordered through one another.
struct Crowd {
    osc::sim::BoneData bones = turret_bones();
    osc::lua::LuaState state;
    osc::blueprints::BlueprintStore store{state.raw()};
    osc::sim::SimState sim{state.raw(), &store};
    std::vector<Unit*> tanks;

    explicit Crowd(const Drive& drive = {}) {
        osc::sim::GameSetup game;
        game.scenario = "/maps/test/test_scenario.lua";
        game.seed = 11;
        osc::blueprints::NamedFootprint f;
        f.name = "Vehicle1x1";
        f.size_x = f.size_z = 1;
        f.caps = oc::kLand;
        f.max_water_depth = 0.05f;
        f.max_slope = 0.75f;
        store.add_footprint_class(f);
        osc::lua::register_moho_bindings(state, sim);
        osc::lua::register_sim_bindings(state, sim);
        std::vector<osc::u16> heights(static_cast<size_t>(kMap + 1) * (kMap + 1));
        for (size_t z = 0; z <= kMap; ++z) {
            for (size_t x = 0; x <= kMap; ++x) {
                heights[z * (kMap + 1) + x] = static_cast<osc::u16>(1280 + x * 2 + z);
            }
        }
        osc::map::Heightmap hm(kMap, kMap, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("explored");
        sim.set_victory_condition("sandbox");
        sim.set_game_setup(game);
        sim.build_intel_grids();
        if (drive.collision_cells) {
            sim.build_spatial_grid();
        }

        lua_State* L = state.raw();
        const std::string blueprint =
            std::string("return {BlueprintId = 'tank', Categories = {'LAND', 'MOBILE',"
                        " 'VISIBLETORECON'}, Defense = {MaxHealth = 60}, SizeX = ") +
            drive.size + ", SizeY = 0.5, SizeZ = " + drive.length +
            ", Footprint = {SizeX = 1, SizeZ = 1}, Physics = {MotionType = 'RULEUMT_Land',"
            " MaxSpeed = " +
            drive.speed + ", MaxAcceleration = " + drive.accel + ", MaxBrake = " + drive.accel +
            ", TurnRate = 180, TurnRadius = 0}}";
        REQUIRE(state.do_string(blueprint).ok());
        store.register_blueprint(L, osc::blueprints::BlueprintType::Unit, lua_gettop(L));
        lua_pop(L, 1);
        store.expose_to_lua(L);
        REQUIRE(state
                    .do_string("Plain = setmetatable({}, {__index = moho.unit_methods})"
                               " Plain.__index = Plain")
                    .ok());
        lua_pushstring(L, "__osc_unit_script_classes");
        lua_newtable(L);
        lua_pushstring(L, "tank");
        lua_getglobal(L, "Plain");
        lua_rawset(L, -3);
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0);

        REQUIRE(state
                    .do_string("for army = 1, 2 do for i = 0, " + std::to_string(kSide - 1) +
                               " do for j = 0, " + std::to_string(kSide - 1) +
                               " do CreateUnit('tank', army, 60.5 + i * 3 + (army - 1) * 80, 12,"
                               " 60.5 + j * 3) end end end")
                    .ok());
        sim.entity_registry().for_each_unit(
            [&](osc::sim::Entity& e) { tanks.push_back(static_cast<Unit*>(&e)); });
        REQUIRE(tanks.size() == static_cast<size_t>(2 * kSide * kSide));
        for (size_t i = 0; i < tanks.size(); ++i) arm(*tanks[i], i);
    }

    void arm(Unit& u, size_t i) {
        u.set_bone_data(&bones);
        auto gun = std::make_unique<osc::sim::Weapon>();
        gun->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
        gun->max_range = 14.0f;
        gun->fire_target_layer_caps = 0x01 | 0x02 | 0x04;
        gun->damage = 5.0f;
        gun->rate_of_fire = 1.0f;
        u.add_weapon(std::move(gun));
        auto aim = std::make_unique<osc::sim::AimManipulator>();
        aim->set_weapon(0, "turret");
        aim->set_yaw_bone(1);
        aim->set_pitch_bone(2);
        aim->set_muzzle_bone(2);
        aim->set_firing_arc(-180.0f, 180.0f, 90.0f, -30.0f, 30.0f, 60.0f);
        u.add_manipulator(std::move(aim));
        u.set_intel_radius("Vision", 18.0f);
        u.enable_intel("Vision");
        if (i % 7 == 0) {
            auto& economy = u.economy();
            economy.production_mass = 1.0;
            economy.production_active = true;
        }
        if (i % 3 == 0) return; // these stay, for the passes that skip what stood still
        osc::sim::UnitCommand cmd;
        cmd.type = osc::sim::CommandType::Move;
        const f32 across = u.army() == 0 ? 80.0f : -80.0f;
        cmd.target_pos = {u.position().x + across, 12.0f, u.position().z + 5.0f};
        u.push_command(cmd, true);
    }
};

/// All that a tick leaves behind which a difference could hide in.
struct Trace {
    std::vector<u32> checksums;
    std::vector<u32> bits; ///< places, turrets, health, influence, resources
    std::vector<std::vector<osc::i8>> seen;
    int aimed = 0;
    int moved = 0;
    osc::sim::SimState::SteerPrepassCounts prepass;
};

Trace play(bool pool, int ticks, const Drive& drive = {}) {
    osc::WorkerPool::instance().set_enabled(pool);
    Crowd crowd(drive);
    std::vector<osc::sim::EntityId> ids;
    std::vector<f32> start;
    for (const Unit* u : crowd.tanks) {
        ids.push_back(u->entity_id());
        start.push_back(u->position().x);
    }
    Trace out;
    const auto note = [&](f32 v) { out.bits.push_back(std::bit_cast<u32>(v)); };
    for (int t = 0; t < ticks; ++t) {
        crowd.sim.tick();
        out.checksums.push_back(crowd.sim.beat_checksum().total());
        if (t % 5 != 4) continue;
        for (size_t i = 0; i < ids.size(); ++i) {
            const auto* u = static_cast<const Unit*>(crowd.sim.entity_registry().find(ids[i]));
            if (!u) {
                note(-1.0f);
                continue;
            }
            const auto muzzle = u->bone_world_position(2);
            for (const f32 v : {u->position().x, u->position().y, u->position().z, u->health(),
                                muzzle.x, muzzle.y, muzzle.z}) {
                note(v);
            }
            if (u->get_weapon(0)->target_entity_id) ++out.aimed;
            if (u->position().x != start[i]) ++out.moved;
            for (i32 army = 0; army < 2; ++army) {
                note(crowd.sim.influence_map(army)->strength(ids[i]));
            }
        }
        for (i32 army = 0; army < 2; ++army) {
            note(crowd.sim.get_army(army)->economy().mass.stored);
            out.seen.push_back(crowd.sim.intel_grids()
                                   ->grid(static_cast<u32>(army), osc::map::IntelLayer::Vision)
                                   .cells());
        }
    }
    out.prepass = crowd.sim.steer_prepass_counts();
    return out;
}

} // namespace

TEST_CASE("A crowd that marches and takes aim plays the same on the pool and without it",
          "[sim][parallel][crowd]") {
    const PoolRestore restore;
    osc::WorkerPool::instance().set_enabled(true);
    if (osc::WorkerPool::instance().workers() == 0) SKIP("one core: no pool to compare with");
    const Trace alone = play(false, 120);
    const Trace shared = play(true, 120);
    REQUIRE(alone.moved > 0); // it did march,
    REQUIRE(alone.aimed > 0); // and find one another
    CHECK(shared.checksums == alone.checksums);
    CHECK(shared.bits == alone.bits);
    CHECK(shared.seen == alone.seen);
}

TEST_CASE("A crowd's neighbours gathered on the pool are taken whatever its speed and size",
          "[sim][parallel][crowd]") {
    const PoolRestore restore;
    osc::WorkerPool::instance().set_enabled(true);
    if (osc::WorkerPool::instance().workers() == 0) {
        SKIP("one core: no pool to compare with");
    }
    const Drive slow{"2.5", "3", "1.3", "1.3", true};
    const Trace alone = play(false, 120, slow);
    const Trace shared = play(true, 120, slow);
    REQUIRE(alone.moved > 0);
    CHECK(alone.prepass.hits + alone.prepass.misses == 0);
    // The rest are paths that changed length between the gathering and the check.
    CHECK(shared.prepass.hits > 10 * shared.prepass.misses);
    CHECK(shared.checksums == alone.checksums);
    CHECK(shared.bits == alone.bits);
}
