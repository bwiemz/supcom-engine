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
/// entity until a script sets another, as Moho's Entity::RevertCollisionShape
/// builds it: by its CollisionShape, a box SizeX by SizeY by SizeZ (the
/// default) or a sphere of SizeX across, whose base sits at
/// CollisionOffsetX/Y/Z; sizes default to 1.
CollisionShape blueprint_collision_shape(lua_State* L, int bp_index);

/// The footprint, in whole cells, that the blueprint at `bp_index` gives an
/// entity: its Footprint.SizeX/SizeZ, else its SizeX/SizeZ rounded up, as
/// Moho's REntityBlueprint::OnInitBlueprint fills it. 0 without either.
std::pair<f32, f32> blueprint_footprint(lua_State* L, int bp_index);

/// How far from its entity's position any point of `shape` can lie.
f32 collision_reach(const CollisionShape& shape);

/// Wild Magic's Segment3 from `from` to `to`, as Moho builds it.
struct Segment3 {
    Vector3 origin;
    Vector3 direction;
    f32 extent = 0;
};
Segment3 segment3(const Vector3& from, const Vector3& to);

struct LineContact {
    Vector3 at;
    f32 distance = 0;
};

/// Moho's CColPrimitive CollideLine: Wild Magic's segment-box (not solid) and segment-sphere
/// queries, in the world.
std::optional<LineContact> line_contact(const CollisionShape& shape, const Vector3& position,
                                        const Quaternion& orientation, const Vector3& from,
                                        const Vector3& to);

/// The centre of `e`'s collision shape in the world (its position without one).
Vector3 collision_centre(const Entity& e);

/// The world box around `e`'s collision shape (Moho's GetBoundingBox, which
/// Entity:GetCollisionExtents gives scripts): a sphere's centre plus and
/// minus its radius, a box's corners as its orientation turns them. None
/// without a shape.
std::optional<std::pair<Vector3, Vector3>> collision_bounds(const Entity& e);

/// Moho's AxisAlignedBoundsFromBox: the world bounds of a box at `centre` with half-extents
/// `half`, its axes VAxes3's of `q`, by way of its corners.
void box_bounds(const Vector3& centre, const Quaternion& q, const Vector3& half, Vector3& lo,
                Vector3& hi);

/// Plan-view (X, Z) world bounds of `e`'s collision shape, bit-identical to
/// `collision_bounds(e)`'s X and Z components.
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

/// box_bounds of a box with its own axes (Moho's AxisAlignedBoundsFromBox).
void box_bounds(const OrientedBox& box, Vector3& lo, Vector3& hi);

/// `e`'s box collision shape in the world; none for a sphere or no shape.
std::optional<OrientedBox> collision_box(const Entity& e);

/// Compute `e`'s world AABB (`out_min`, `out_max`) and, when `e`'s shape is a BOX,
/// its `OrientedBox` (`out_box`, setting `out_is_box = true`) — bit-identical to
/// `collision_bounds(e)` + `collision_box(e)`.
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

/// Moho's CColPrimitive_Box::CollideSphere.
bool box_collides_sphere(const OrientedBox& box, const Vector3& centre, f32 radius);

/// Moho's CColPrimitive_Sphere::CollideSphere.
bool sphere_collides_sphere(const Vector3& at, f32 shape_radius, const Vector3& centre, f32 radius);

/// Moho's CollideSphere of `e`'s collision primitive; false without one.
bool collides_sphere(const Entity& e, const Vector3& centre, f32 radius);

/// Moho's PointInShape of `e`'s collision primitive; false without one.
bool point_in_shape(const Entity& e, const Vector3& point);

/// Where along the segment `from` to `to` (0 to 1) it first goes below the
/// terrain, sampled about every unit (the heightmap's spacing) and refined
/// by halving. None if it stays above.
std::optional<f32> terrain_crossing(const map::Terrain& terrain, const Vector3& from,
                                    const Vector3& to);

} // namespace osc::sim
