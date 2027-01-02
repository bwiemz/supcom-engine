#pragma once

#include "core/types.hpp"
#include "sim/unit_command.hpp"

namespace osc::test {

inline sim::UnitCommand move_to(f32 x, f32 z) {
    sim::UnitCommand c;
    c.type = sim::CommandType::Move;
    c.target_pos = {x, 0.0f, z};
    return c;
}

} // namespace osc::test
