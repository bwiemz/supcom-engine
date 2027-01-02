#pragma once

#include "sim/army_brain.hpp"
#include "sim/entity_registry.hpp"
#include "sim/unit.hpp"

namespace osc::test::army_economy {

inline void economy_tick(osc::sim::ArmyBrain& brain, osc::sim::EntityRegistry& registry,
                         double dt) {
    registry.for_each_unit([&](osc::sim::Entity& e) {
        auto& unit = static_cast<osc::sim::Unit&>(e);
        unit.award_reclaim(&brain, 1.0f, 1.0f);
        unit.manage_resources(&brain);
    });
    brain.update_economy(registry, dt);
    brain.update_unit_cap_stats(registry);
}

} // namespace osc::test::army_economy
