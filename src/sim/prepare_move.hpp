#pragma once

// Moho's Unit::PrepareMove (faf-re Unit.cpp 0x0062B780): a destination moved
// to the nearest place the unit fits. A ground unit's move goal goes through
// it (roadmap item 4c-2c), and so does an idle aircraft's landing place
// (item 6).

#include "blueprints/footprint.hpp"
#include "core/types.hpp"
#include "sim/entity.hpp" // Vector3
#include "sim/occupancy.hpp"

#include <vector>

namespace osc::map {
class Terrain;
}

namespace osc::sim {

class SimState;
class Unit;

/// The footprint PrepareMove tests for `unit` at `dest`: its own, or a
/// flier's landing one (its caps on the ground, LAND for AIR; square on its
/// larger side; WATER too where the water stands over the ground there, if
/// it is TRANSPORTATION or CANLANDONWATER).
blueprints::Footprint move_footprint(const Unit& unit, const map::Terrain& map,
                                     const Vector3& dest);

/// A rectangle of the world (Moho's gpg::Rect2f) a destination keeps out of.
struct MoveExclusion {
    f32 x0 = 0;
    f32 z0 = 0;
    f32 x1 = 0;
    f32 z1 = 0;
};

/// What a place must be besides one the unit fits. Moho's PrepareMove asks
/// both; only the engine's own goals leave them out.
struct MoveTests {
    /// No other unit has reserved it (Unit::CanReserveOgridRect).
    bool reservations = true;
    /// With the sim: no unit stands on it (COORDS_CanMoveAt).
    const SimState* units = nullptr;
};

/// What prepare_move found for one destination, kept to answer the same question again (the
/// navigator asks it each time an order re-asserts its goal, Moho's move task once). The places a
/// search tries, and which of them pass, depend on the destination, the footprint, the layer, the
/// bounds and the step, and on the map and the occupancy grid; not on where the unit stands,
/// which only picks the nearest of them. It stands while the cells it read are unchanged: the
/// stamps say when the map or the grid last changed, and their change logs where (and in which of
/// the grid's layers), so a structure placed or lost elsewhere leaves it be. Kept only for a search
/// with no exclusion and neither test (the navigator's).
struct PrepareMoveMemo {
    bool set = false;
    f32 dest_x = 0;
    f32 dest_z = 0;
    blueprints::Footprint fp{};
    bool on_water = false;
    OccupancyRect bounds{};
    i32 step = 0;
    u64 terrain_stamp = 0;
    u64 grid_stamp = 0;
    /// The cells (and grid points) the search read: changes elsewhere leave it standing.
    OccupancyRect read{};
    /// The destination passed as it was.
    bool fits = false;
    /// Else the first ring's places that passed, in the order tried (none: no place).
    std::vector<Vector3> found;
};

/// A destination the unit's footprint won't fit, or that fails `tests`,
/// moves to the nearest place that passes (nearest the unit), looked for in
/// rings `step` cells apart (twice its larger side for 0), 900 places at
/// most, each inside `bounds` by that side. With `exclude`, a place whose
/// cell touches it is no place (Moho's skirt rect). False, `dest` untouched,
/// if none.
/// With `memo`, the search is kept there, and one asked again answers from it.
bool prepare_move(const Unit& unit, const map::Terrain& map, const OccupancyGrid& grid,
                  const OccupancyRect& bounds, Vector3& dest, i32 step = 0,
                  const MoveExclusion* exclude = nullptr, const MoveTests& tests = {},
                  PrepareMoveMemo* memo = nullptr);

} // namespace osc::sim
