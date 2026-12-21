#pragma once

// Mobile units in a unit's way (roadmap item 4c-3), as Moho's path search
// and navigator ask: COGrid::UnitIsBlocked at a cell, SweptPathBlockedByUnit
// along a straight way, and func_IsSourceUnit, which says whom a unit
// ignores. Units are found by their collision shapes; a unit without one
// never blocks.

#include "core/types.hpp"
#include "sim/collision.hpp"
#include "sim/entity.hpp"
#include "sim/path_finder.hpp"

namespace osc::sim {

class SimState;
class Unit;

/// Whether two boxes overlap: the separating-axis test over their six axes
/// and nine cross products. Touching overlaps, as in Moho's CollideBox.
bool boxes_overlap(const OrientedBox& a, const OrientedBox& b);

/// Whether a sphere reaches a box: its centre's distance to the box at most
/// `radius` (Wm3's IntrBox3Sphere3).
bool box_sphere_overlap(const OrientedBox& box, const Vector3& centre, f32 radius);

/// Moho's Entity::Intersects(Box3f): `e`'s collision shape, where it stands,
/// against `box`. Without a shape, no.
bool shape_overlaps_box(const Entity& e, const OrientedBox& box);

/// Moho's COORDS_CanMoveAt as Unit::PrepareMove asks it (attached units
/// barred): whether no unit stands where `unit`, its footprint's larger side
/// square, would at cell (x, z).
bool can_move_at(const SimState& sim, const Unit& unit, i32 x, i32 z);
/// COORDS_CanMoveAt as a formation asks it for a unit's place: nor does a unit moving count, but a
/// transport, nor one in the formation of order `formation` (0: none).
bool can_form_at(const SimState& sim, const Unit& unit, i32 x, i32 z, u32 formation);

/// Moho's func_IsSourceUnit: whether `owner` ignores `candidate` when it
/// asks what is in its way. `mode` 1 plans: units that moved last tick
/// don't count, nor ones `owner` outranks. 2 counts every unit not ignored
/// outright (a different layer, flying, being carried...).
bool is_source_unit(i32 mode, const Unit& owner, const Unit& candidate);

/// The sim's answers to the path code's questions about mobile units.
class UnitBlockers final : public path::MobileBlockers {
public:
    explicit UnitBlockers(const SimState& sim) : sim_(sim) {}

    bool unit_blocked(EntityId unit, path::Cell cell, i32 mode) const override;
    bool unit_blocked_at(EntityId unit, f32 x, f32 z, i32 mode) const override;
    bool swept_blocked(EntityId unit, const path::WorldPoint& from, const path::WorldPoint& to,
                       i32 mode) const override;
    bool prepare_owner(EntityId unit, path::BlockerOwner& out) const override;
    bool unit_blocked_prepared(const path::BlockerOwner& owner, path::Cell cell,
                               i32 mode) const override;
    bool unit_blocked_at_prepared(const path::BlockerOwner& owner, f32 x, f32 z,
                                  i32 mode) const override;
    bool swept_blocked_prepared(const path::BlockerOwner& owner, const path::WorldPoint& from,
                                const path::WorldPoint& to, i32 mode) const override;
    u64 owner_fingerprint(EntityId unit) const override;
    bool thread_safe() const override { return true; }

private:
    const SimState& sim_;
};

} // namespace osc::sim
