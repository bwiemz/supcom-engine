#pragma once

// Moho's Unit::PrepareMove (faf-re Unit.cpp 0x0062B780): a destination moved
// to the nearest place the unit fits. A ground unit's move goal goes through
// it (roadmap item 4c-2c), and so does an idle aircraft's landing place
// (item 6).

#include "blueprints/footprint.hpp"
#include "core/types.hpp"
#include "sim/entity.hpp" // Vector3
#include "sim/occupancy.hpp"

#include <cstddef>
#include <optional>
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

/// Shared, bounded cache of prepare_move searches across units (e.g. an army given a
/// group move order to the same destination, or repeated re-assertions across ticks).
/// Purely transient and deterministic: every hit validates the exact region read via
/// Terrain/OccupancyGrid RectChangeLog stamps, and the caller still picks the nearest
/// candidate to the querying unit. Must be cleared when terrain or occupancy is replaced
/// or a snapshot is loaded.
class PrepareMoveCache {
public:
    static constexpr size_t kWays = 8;
    static constexpr size_t kDefaultSets = 2048; ///< 16,384 entries, allocated lazily

    explicit PrepareMoveCache(size_t num_sets = kDefaultSets);

    void clear();

    size_t capacity() const { return num_sets_ * kWays; }
    size_t size() const { return occupied_; }
    u64 hits() const { return hits_; }
    u64 misses() const { return misses_; }

    struct Key {
        f32 dest_x = 0;
        f32 dest_z = 0;
        blueprints::Footprint fp{};
        bool on_water = false;
        OccupancyRect bounds{};
        i32 step = 0;

        bool operator==(const Key& o) const {
            return dest_x == o.dest_x && dest_z == o.dest_z && fp == o.fp &&
                   on_water == o.on_water && bounds == o.bounds && step == o.step;
        }
    };

    struct Entry {
        Key key{};
        u64 terrain_stamp = 0;
        u64 grid_stamp = 0;
        OccupancyRect read{};
        u64 last_use = 0;
        bool fits = false;
        std::vector<Vector3> found;
    };

    /// As prepare_move() with this cache and the default step and tests, where it holds the answer;
    /// else nullopt, `dest` untouched. Several threads may ask at once while nothing else uses it.
    std::optional<bool> answer(const Unit& unit, const map::Terrain& map, const OccupancyGrid& grid,
                               const OccupancyRect& bounds, Vector3& dest);

private:
    friend bool prepare_move(const Unit& unit, const map::Terrain& map, const OccupancyGrid& grid,
                             const OccupancyRect& bounds, Vector3& dest, i32 step,
                             const MoveExclusion* exclude, const MoveTests& tests,
                             PrepareMoveCache& cache);

    void ensure_allocated();

    size_t num_sets_ = kDefaultSets;
    std::vector<u64> hashes_;
    std::vector<Entry> entries_;
    u64 clock_ = 0;
    size_t occupied_ = 0;
    u64 hits_ = 0;
    u64 misses_ = 0;
};

/// A destination the unit's footprint won't fit, or that fails `tests`,
/// moves to the nearest place that passes (nearest the unit, the place at
/// height 0), looked for in rings `step` cells apart (twice its larger side
/// for 0), 900 places at most, each inside `bounds` by that side. With
/// `exclude`, a place whose cell touches it is no place (Moho's skirt rect).
/// False, `dest` untouched, if none.
/// With `memo`, the search is kept there, and one asked again answers from it.
bool prepare_move(const Unit& unit, const map::Terrain& map, const OccupancyGrid& grid,
                  const OccupancyRect& bounds, Vector3& dest, i32 step = 0,
                  const MoveExclusion* exclude = nullptr, const MoveTests& tests = {},
                  PrepareMoveMemo* memo = nullptr);

/// Same as above, sharing search results across units via `cache` (a transient
/// set-associative cache validated against Terrain and OccupancyGrid RectChangeLogs).
bool prepare_move(const Unit& unit, const map::Terrain& map, const OccupancyGrid& grid,
                  const OccupancyRect& bounds, Vector3& dest, i32 step,
                  const MoveExclusion* exclude, const MoveTests& tests, PrepareMoveCache& cache);

} // namespace osc::sim
