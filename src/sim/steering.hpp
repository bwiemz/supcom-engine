#pragma once

#include "core/types.hpp"
#include "sim/entity_id.hpp"

#include <vector>

namespace osc::sim {

class Entity;
class SimState;
class Unit;
struct Vector3;

/// The steering pass (M203c; Moho's CAiSteeringImpl). Each tick, before the
/// units move, every ground unit on a path looks about two seconds ahead for
/// units it would run into:
/// - it checks when it gets a path, and again as the 20 ticks it looked
///   ahead run out;
/// - at the tick of a meeting it steps aside to overtake a unit ahead going
///   its way, or stops to let one crossing or coming head-on pass.
/// Units and candidates are taken in id order, so every platform decides the
/// same.
void steer_ground_units(SimState& sim);
void steer_units(SimState& sim, const std::vector<EntityId>& ids);

/// The formation a unit moves in, as a key (0: none): Moho's
/// mInfoCache.mFormationLayer (Unit::GetFormation, kept only for a form
/// command). A unit guarding, not an engineer and not off fighting for it,
/// is in its guarded unit's guard formation; one carrying out a slot of a
/// formation order, in that order's.
u64 formation_layer(const Unit& u);

/// With Moho pathing, a ground unit's collisions with the units it overlaps, as
/// Moho's motion meets them before it moves (Sim::DoCollisionsFor): each pushed
/// apart by an impulse, shared by their masses.
void collide_units(SimState& sim, Unit& u);

/// Same as `collide_units`, forcing the 32x32 `any_unit_collider` scan path (for parity tests).
void collide_units_via_grid(SimState& sim, Unit& u);

/// Moho's CUnitMotion::ProcessSurfaceCollisionFromLastMove, its candidates half.
void note_platform_candidates(SimState& sim, Unit& owner);

/// With Moho pathing, CAiSteeringImpl::Stop: the unit off its spline, and with nodes left
/// on it its meetings checked afresh, with it standing (which clears the neighbours' meetings
/// with it that no longer hold).
void steer_stop(SimState& sim, Unit& u);

/// With Moho pathing, CAiSteeringImpl::SetWaypoints with none: a unit on a spline brakes
/// along it to a stop (CAiPathSpline::Update(3)), its meetings checked afresh.
void steer_no_waypoints(SimState& sim, Unit& u);

/// Moho's Unit::IsSameFormationLayerWith: in one formation, and neither
/// attacking.
bool same_formation_layer(const Unit& a, const Unit& b);

/// COGrid::ForAllEntitiesIterator's units for a sphere (past a radius of 3, also its 0.707 box's).
std::vector<Entity*> units_meeting_sphere(SimState& sim, const Vector3& c, f32 r);

/// Moho's Unit::IsHigherPriorityThan: whether `a` keeps its way when it
/// meets `b` (the other yields). The formation lead and priority order are
/// left out, as M204 keeps neither.
bool outranks(const Unit& a, const Unit& b);

} // namespace osc::sim
