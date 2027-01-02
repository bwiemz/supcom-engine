#pragma once

#include "core/types.hpp"
#include "sim/entity_id.hpp"

namespace osc::test {

constexpr sim::EntityId eid(u32 moho) {
    return sim::EntityId::of(moho, 1);
}

} // namespace osc::test
