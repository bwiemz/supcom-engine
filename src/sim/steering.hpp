#pragma once

#include "core/types.hpp"
#include "sim/entity.hpp"
#include "sim/entity_id.hpp"

#include <array>
#include <span>
#include <vector>

struct lua_State;

namespace osc::sim {

class EntityRegistry;
class SimRandom;
class SimState;
class Unit;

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
void steer_units(SimState& sim, std::span<Unit* const> units);

/// The formation a unit moves in, as a key (0: none): Moho's
/// mInfoCache.mFormationLayer (Unit::GetFormation, kept only for a form
/// command). A unit guarding, not an engineer and not off fighting for it,
/// is in its guarded unit's guard formation; one carrying out a slot of a
/// formation order, in that order's.
u64 formation_layer(const Unit& u);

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

/// What a moving unit's box meets, a unit or a prop (Moho's CollisionResult).
struct SurfaceCollisionHit {
    Entity* entity = nullptr;
    Vector3 normal{};
    f32 depth = 0.0f;
};
struct SurfaceCollisionHits {
    std::array<SurfaceCollisionHit, 4> small{};
    size_t small_count = 0;
    std::vector<SurfaceCollisionHit> extra;
    void clear() {
        small_count = 0;
        extra.clear();
    }
    void add(const SurfaceCollisionHit& h) {
        if (small_count < small.size()) {
            small[small_count++] = h;
        } else {
            extra.push_back(h);
        }
    }
    size_t size() const { return small_count + extra.size(); }
    const SurfaceCollisionHit& operator[](size_t i) const {
        return i < small_count ? small[i] : extra[i - small_count];
    }
};
/// CUnitMotion::ProcessSurfaceCollisionFromLastMove's gate: true when the unit meets nothing.
bool surface_collision_off(const Unit& u);
/// Read-only half, safe on WorkerPool threads: what `owner`'s box meets this tick, in the
/// collision cells' order; false when it meets nothing.
bool compute_surface_collision_hits(const EntityRegistry& registry, const Unit& owner, u32 tick,
                                    bool moho_pathing, bool props, SurfaceCollisionHits& out);
/// Sim::DoCollisionsFor over `hits`.
void apply_surface_collision_hits(lua_State* L, SimRandom& random, Unit& owner,
                                  const SurfaceCollisionHits& hits);
/// Both halves.
void collide_surface(EntityRegistry& registry, lua_State* L, SimRandom& random, Unit& owner,
                     u32 tick, bool moho_pathing);

} // namespace osc::sim
