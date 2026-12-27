#include <catch2/catch_test_macros.hpp>

#include "sim/shield.hpp"
#include "sim/sim_state.hpp"

#include <memory>
#include <utility>
#include <vector>

using osc::f32;
using osc::sim::Entity;
using osc::sim::EntityId;

namespace {

EntityId add_shield(osc::sim::SimState& sim, int army, f32 x, f32 z, f32 radius) {
    auto shield = std::make_unique<osc::sim::Shield>();
    shield->set_army(army);
    shield->set_position({x, 0, z});
    const EntityId id = sim.entity_registry().register_entity(std::move(shield));
    osc::sim::CollisionShape shape;
    shape.type = osc::sim::CollisionShapeType::SPHERE;
    shape.sx = radius;
    sim.entity_registry().find(id)->set_collision_shape(shape);
    return id;
}

std::vector<EntityId> near(const osc::sim::SimState& sim, f32 x, f32 z, f32 radius) {
    std::vector<std::pair<EntityId, Entity*>> found;
    sim.shields().near(x, z, radius, found);
    std::vector<EntityId> ids;
    for (const auto& [id, e] : found) {
        CHECK(e->entity_id() == id);
        ids.push_back(id);
    }
    return ids;
}

std::vector<EntityId> listed(const osc::sim::SimState& sim) {
    std::vector<EntityId> ids;
    for (const Entity* e : sim.shield_entities()) {
        ids.push_back(e->entity_id());
    }
    return ids;
}

} // namespace

TEST_CASE("The shield index finds the shields near a point as they come, move and go",
          "[damage][shield]") {
    using Ids = std::vector<EntityId>;
    osc::sim::SimState sim(nullptr, nullptr);
    CHECK(near(sim, 100, 100, 3).empty());
    const EntityId high = add_shield(sim, 1, 100, 100, 5);
    const EntityId low = add_shield(sim, 0, 102, 100, 5);
    const EntityId wide = add_shield(sim, 0, 150, 100, 60);
    const EntityId away = add_shield(sim, 0, 900, 900, 5);
    REQUIRE(low < high);
    CHECK(listed(sim) == Ids{low, wide, away, high});
    CHECK(near(sim, 100, 100, 3) == Ids{low, wide, high});
    CHECK(near(sim, 900, 900, 3) == Ids{away});
    CHECK(near(sim, 500, 900, 3).empty());

    Entity& mover = *sim.entity_registry().find(high);
    mover.set_position({500, 0, 512});
    mover.place_now();
    CHECK(near(sim, 100, 100, 3) == Ids{low, wide});
    CHECK(near(sim, 500, 505, 3) == Ids{high});
    CHECK(near(sim, 500, 519, 40) == Ids{high});

    sim.entity_registry().destroy(*sim.entity_registry().find(low));
    CHECK(listed(sim) == Ids{wide, away, high});
    CHECK(near(sim, 100, 100, 3) == Ids{wide});
    sim.entity_registry().unregister_entity(wide);
    CHECK(listed(sim) == Ids{away, high});
    CHECK(near(sim, 100, 100, 3).empty());

    const EntityId huge = add_shield(sim, 0, 600, 600, 500);
    CHECK(near(sim, 100, 100, 3) == Ids{huge});
}
