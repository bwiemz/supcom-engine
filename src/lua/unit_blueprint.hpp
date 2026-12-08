#pragma once

#include "core/types.hpp"

#include <vector>

struct lua_State;

namespace osc::blueprints {
class BlueprintStore;
struct BlueprintEntry;
} // namespace osc::blueprints

namespace osc::sim {
class SimState;
class Unit;
} // namespace osc::sim

namespace osc::lua {

/// One Physics.OccupyRects entry (centre offset cx/cz and half-extents hx/hz).
struct UnitOccupyRect {
    f32 cx = 0.0f;
    f32 cz = 0.0f;
    f32 hx = 0.0f;
    f32 hz = 0.0f;
};

/// Lightweight spawn-time blueprint metadata (General.CapCost,
/// AI.InitialAutoMode, Display.SpawnRandomRotation, Physics.OccupyRects).
/// Cached per frozen BlueprintEntry after beat 1 alongside read_unit_blueprint.
struct UnitSpawnMeta {
    f32 cap_cost = 1.0f;
    bool initial_auto_mode = false;
    bool spawn_random_rotation = false;
    std::vector<UnitOccupyRect> occupy_rects;
};

/// Read lightweight spawn metadata for a unit blueprint (cached when frozen).
UnitSpawnMeta read_unit_spawn_meta(lua_State* L, const sim::SimState& sim,
                                   const blueprints::BlueprintStore& store,
                                   const blueprints::BlueprintEntry& entry);

/// Give a unit being made its blueprint's rules, as Moho's RUnitBlueprint
/// gives them: health, drive, weapons, economy, categories, shape, transport,
/// intel, lifebar, layer and footprints, an aircraft's flight and fuel, and
/// the orders and toggles it starts with. A unit `being_built` starts at 1
/// health. (x, z) is where it is made: a structure's or surfacing sub's
/// starting layer depends on the ground there.
void read_unit_blueprint(lua_State* L, const sim::SimState& sim,
                         const blueprints::BlueprintStore& store,
                         const blueprints::BlueprintEntry& entry, sim::Unit& unit, bool being_built,
                         f32 x, f32 z);

} // namespace osc::lua
