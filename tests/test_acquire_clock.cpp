#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "map/heightmap.hpp"
#include "map/terrain.hpp"
#include "sim/entity_registry.hpp"
#include "sim/manipulator.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"

extern "C" {
#include <lua.h>
}

#include <memory>
#include <utility>
#include <vector>

using osc::f32;
using osc::sim::CommandType;
using osc::sim::EntityId;
using osc::sim::SimState;
using osc::sim::Unit;
using osc::sim::Weapon;

namespace {

struct LuaGuard {
    lua_State* L = lua_open();
    ~LuaGuard() { lua_close(L); }
};

Unit* unit(SimState& sim, int army, f32 x, f32 z) {
    auto u = std::make_unique<Unit>();
    u->set_army(army);
    u->set_motion_type("RULEUMT_None");
    u->set_position({x, 7.8f, z});
    u->set_max_health(100.0f);
    u->set_health(100.0f);
    auto* raw = u.get();
    sim.entity_registry().register_entity(std::move(u));
    return raw;
}

Weapon& arm(Unit& u, f32 range, osc::u32 period) {
    auto w = std::make_unique<Weapon>();
    w->target_priorities = {osc::sim::parse_category_list("ALLUNITS")};
    w->max_range = range;
    w->damage = 10.0f;
    w->target_check_period = period;
    w->always_recheck_target = false;
    w->weapon_index = static_cast<osc::i32>(u.weapons().size());
    u.add_weapon(std::move(w));
    return *u.weapons().back();
}

enum class Wait { Built, Disabled, Aboard, Unpacking, PrimaryBusy, PrimaryTaken };

struct Scene {
    LuaGuard g;
    SimState sim{g.L, nullptr};
    Unit* free_tank = nullptr;
    Unit* held_tank = nullptr;
    Weapon* free_gun = nullptr;
    Weapon* held_gun = nullptr;
    Unit* held_enemy = nullptr;
    Unit* carrier = nullptr;
    Unit* beacon = nullptr;
    Unit* blocker = nullptr;
    int tick = 0;

    explicit Scene(Wait wait) {
        std::vector<osc::u16> heights(257 * 257, 1000);
        osc::map::Heightmap hm(256, 256, 1.0f / 128.0f, std::move(heights));
        sim.set_terrain(std::make_unique<osc::map::Terrain>(std::move(hm), 0.0f, false));
        sim.build_pathfinding_grid();
        sim.add_army("ARMY_1", "ARMY_1");
        sim.add_army("ARMY_2", "ARMY_2");
        sim.set_fog_of_war("none");
        sim.set_victory_condition("sandbox");
        free_tank = unit(sim, 0, 40.0f, 40.0f);
        unit(sim, 1, 60.0f, 40.0f);
        held_tank = unit(sim, 0, 40.0f, 200.0f);
        held_enemy = unit(sim, 1, 60.0f, 200.0f);
        free_gun = &arm(*free_tank, 30.0f, 5);
        if (wait == Wait::PrimaryBusy || wait == Wait::PrimaryTaken) {
            arm(*held_tank, 15.0f, 1000);
            blocker = unit(sim, 1, 50.0f, 200.0f);
        }
        held_gun = &arm(*held_tank, 30.0f, 5);
        switch (wait) {
        case Wait::Built: held_tank->set_is_being_built(true); break;
        case Wait::Disabled: held_gun->enabled = false; break;
        case Wait::Aboard:
            carrier = unit(sim, 0, 40.0f, 200.0f);
            held_tank->set_transport_id(carrier->entity_id());
            break;
        case Wait::Unpacking: {
            beacon = unit(sim, 0, 42.0f, 200.0f);
            held_tank->set_need_unpack(true);
            osc::sim::UnitCommand wait_for_ferry;
            wait_for_ferry.type = CommandType::WaitForFerry;
            wait_for_ferry.target_id = beacon->entity_id();
            wait_for_ferry.target_pos = beacon->position();
            wait_for_ferry.command_id = 1;
            held_tank->push_command(wait_for_ferry, true);
            break;
        }
        case Wait::PrimaryBusy: held_gun->stop_on_primary_weapon_busy = true; break;
        case Wait::PrimaryTaken: held_gun->prefers_primary_weapon_target = true; break;
        }
    }

    int let_go(Wait wait) {
        switch (wait) {
        case Wait::Built: held_tank->set_is_being_built(false); break;
        case Wait::Disabled: held_gun->enabled = true; break;
        case Wait::Aboard: held_tank->set_transport_id(EntityId()); break;
        case Wait::Unpacking: sim.entity_registry().destroy(*beacon); return tick + 2;
        case Wait::PrimaryBusy:
        case Wait::PrimaryTaken: sim.entity_registry().destroy(*blocker); break;
        }
        return tick + 1;
    }

    void step() {
        for (Unit* u : {free_tank, held_tank}) {
            for (const auto& w : u->weapons()) {
                w->fire_clock = 1000000;
            }
        }
        sim.tick();
        ++tick;
    }
};

} // namespace

TEST_CASE("A weapon held from looking keeps the TargetCheckInterval it has looked on since its "
          "unit was made",
          "[weapons][acquire-clock]") {
    const Wait wait = GENERATE(Wait::Built, Wait::Disabled, Wait::Aboard, Wait::Unpacking,
                               Wait::PrimaryBusy, Wait::PrimaryTaken);
    const int held_for = GENERATE(6, 7, 8);
    CAPTURE(static_cast<int>(wait), held_for);
    Scene s(wait);
    int first_look = 0;
    while (s.tick < held_for) {
        s.step();
        if (!first_look && s.free_gun->has_target()) {
            first_look = s.tick;
        }
    }
    REQUIRE(first_look > 0);
    REQUIRE(s.held_gun->target_entity_id != s.held_enemy->entity_id());
    const int free_from = s.let_go(wait);
    while (s.held_gun->target_entity_id != s.held_enemy->entity_id() && s.tick < held_for + 20) {
        s.step();
    }
    const int took = s.tick;
    CHECK(took >= free_from);
    CHECK(took < free_from + 5);
    CHECK((took - first_look) % 5 == 0);
}
