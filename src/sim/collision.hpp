#pragma once

#include "sim/entity.hpp"

#include <optional>
#include <utility>

struct lua_State;

namespace osc::map {
class Terrain;
}

namespace osc::sim {

/// The shape a unit or prop blueprint (the table at `bp_index`) gives an
/// entity until a script sets another: a box SizeX by SizeY by SizeZ whose
/// base sits at CollisionOffsetX/Y/Z, as retail's wrecks and GetRandomOffset
/// read those fields. None for a blueprint without sizes.
CollisionShape blueprint_collision_shape(lua_State* L, int bp_index);

/// The footprint, in whole cells, that the blueprint at `bp_index` gives an
/// entity: its Footprint.SizeX/SizeZ, else its SizeX/SizeZ rounded up, as
/// Moho's REntityBlueprint::OnInitBlueprint fills it. 0 without either.
std::pair<f32, f32> blueprint_footprint(lua_State* L, int bp_index);

/// How far from its entity's position any point of `shape` can lie.
f32 collision_reach(const CollisionShape& shape);

/// Where along the segment `from` to `to` (0 at `from`, 1 at `to`) it meets
/// `shape`, worn by an entity at `position` facing `orientation`, as Moho's
/// CColPrimitive CollideLine (Wild Magic's segment queries) meets it: where it
/// comes in from outside. Starting inside, it meets a box where it starts and
/// a sphere (a shield's bubble) where it goes out, if it leaves before its
/// end; one wholly inside meets nothing.
std::optional<f32> segment_enters(const CollisionShape& shape, const Vector3& position,
                                  const Quaternion& orientation, const Vector3& from,
                                  const Vector3& to);

/// The centre of `e`'s collision shape in the world (its position without one).
Vector3 collision_centre(const Entity& e);

/// The world box around `e`'s collision shape (Moho's GetBoundingBox, which
/// Entity:GetCollisionExtents gives scripts): a sphere's centre plus and
/// minus its radius, a box's corners as its orientation turns them. None
/// without a shape.
std::optional<std::pair<Vector3, Vector3>> collision_bounds(const Entity& e);

/// Plan-view (X, Z) world bounds of `e`'s collision shape, bit-identical to
/// `collision_bounds(e)`'s X and Z components while skipping Y rotation work.
/// Returns false when `e` has no collision shape.
bool collision_bounds_xz(const Entity& e, f32& min_x, f32& min_z, f32& max_x, f32& max_z);

/// How far `point` lies outside `shape` (worn at `position`, facing
/// `orientation`): negative inside, by the depth to its nearest face. None
/// is infinitely far.
f32 shape_distance(const CollisionShape& shape, const Vector3& position,
                   const Quaternion& orientation, const Vector3& point);

/// A box in the world: its centre, three unit axes and the half-extents
/// along them (Wm3's Box3f).
struct OrientedBox {
    Vector3 centre;
    Vector3 axis[3];
    f32 extent[3] = {0, 0, 0};
};

OrientedBox oriented_box(const Vector3& centre, const Quaternion& orientation, const Vector3& half);

/// `e`'s box collision shape in the world; none for a sphere or no shape.
std::optional<OrientedBox> collision_box(const Entity& e);

/// Compute `e`'s world AABB (`out_min`, `out_max`) and, when `e`'s shape is a BOX,
/// its `OrientedBox` (`out_box`, setting `out_is_box = true`) in a single quaternion
/// basis pass — bit-identical to `collision_bounds(e)` + `collision_box(e)`.
/// Returns false when `e` has no collision shape.
bool collision_bounds_and_box(const Entity& e, Vector3& out_min, Vector3& out_max,
                              OrientedBox& out_box, bool& out_is_box);

struct BoxContact {
    Vector3 normal;
    f32 depth;
};

/// Moho's CColPrimitive_Box::CollideBox: the separating-axis test of `shape`
/// against `box`, the axis of least overlap pointing from `box` toward
/// `shape`, and that overlap. None when they are apart.
std::optional<BoxContact> box_contact(const OrientedBox& shape, const OrientedBox& box);

/// Whether `e`'s collision shape meets `box` (Moho's CollideBox of its box or sphere primitive).
bool shape_meets_box(const Entity& e, const OrientedBox& box);

/// Where along the segment `from` to `to` (0 to 1) it first goes below the
/// terrain, sampled about every unit (the heightmap's spacing) and refined
/// by halving. None if it stays above.
std::optional<f32> terrain_crossing(const map::Terrain& terrain, const Vector3& from,
                                    const Vector3& to);

} // namespace osc::sim
