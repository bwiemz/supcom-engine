#pragma once

#include "blueprints/footprint.hpp"
#include "sim/entity.hpp"

#include <array>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

struct lua_State;

namespace osc::sim {

struct FormationMember {
    EntityId id{};
    i32 army = -1;
    Vector3 position;
    Quaternion orientation;
    i32 size = 0; ///< see formation_size
    bool air = false;
    std::string blueprint_id;
};
using PushFormationMember = std::function<void(lua_State*, const FormationMember&)>;

/// A unit's place, from the formation's centre
struct FormationSlot {
    EntityId unit_id{};
    f32 x = 0, z = 0;
    f32 weight = 0;
};

/// Moho's SOffsetInfo
struct FormationGroup {
    bool air = false;
    std::vector<EntityId> units; ///< by leader priority
    f32 x = 0, z = 0;
    f32 extent_x = 0, extent_z = 0;
};

struct FormationPlan {
    std::vector<FormationSlot> slots; ///< by unit
    std::vector<EntityId> left_over;  ///< units the script gave no slot
    std::vector<FormationGroup> groups;
};

/// /lua/formations.lua's AirFormations, else its SurfaceFormations (FORMATION_GetScriptName)
std::vector<std::string> formation_scripts(lua_State* L, bool air);
/// Whether /lua/formations.lua has the function `script`
bool has_formation_script(lua_State* L, const std::string& script);

/// A footprint's side in a formation: a flier's the mean of its two, any other's the larger.
i32 formation_size(const blueprints::Footprint& footprint, bool air);

/// CFormationInstance::UpdateFormation: the fliers and the rest each laid out by `script`
/// ({x, z, category, weight, rotate} a slot), unturned without a `facing`. `max_size`, the largest
/// unit's side, is the formation's: its plans only raise it.
FormationPlan plan_formation(lua_State* L, const std::vector<FormationMember>& units,
                             const PushFormationMember& push, const std::string& script,
                             std::optional<f32> facing, i32& max_size);

struct UnitCommand;
/// Whether an order's units take their places in its formation (Moho's command dispatch): a plain
/// Patrol's keep to its target
bool takes_formation(const UnitCommand& cmd);
/// CUnitCommand::GetPosition: a unit's place in its order's formation, else the order's target
const Vector3& order_position(const UnitCommand& cmd);

/// Moho's CFormationInstance: the plan the units of one order share, made as the first starts it.
struct Formation {
    struct Taken {
        f32 x = 0, z = 0;
        i32 size = 0;
    };
    std::string script;
    std::optional<f32> facing;
    f32 x = 0, z = 0;
    std::vector<EntityId> units;
    i32 max_size = 0;
    std::map<EntityId, std::array<f32, 2>> offsets; ///< from x, z
    std::map<EntityId, f32> weights;                ///< its slot's
    std::map<EntityId, std::array<f32, 2>> places;
    std::vector<Taken> taken;
    f32 pace = 0; ///< its slowest surface unit's speed, 0 with none
    std::vector<FormationGroup> groups;
};

} // namespace osc::sim
