#include "sim/collision.hpp"
#include "map/terrain.hpp"
#include "sim/pose.hpp"

extern "C" {
#include <lua.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

namespace osc::sim {

namespace {

f32 number_field(lua_State* L, int table, const char* key, f32 fallback) {
    lua_pushstring(L, key);
    lua_rawget(L, table);
    const f32 v = lua_type(L, -1) == LUA_TNUMBER ? static_cast<f32>(lua_tonumber(L, -1)) : fallback;
    lua_pop(L, 1);
    return v;
}

Vector3 to_local(const Vector3& p, const Vector3& position, const Quaternion& orientation) {
    const Quaternion inverse{-orientation.x, -orientation.y, -orientation.z, orientation.w};
    return quat_rotate(inverse, {p.x - position.x, p.y - position.y, p.z - position.z});
}

} // namespace

CollisionShape blueprint_collision_shape(lua_State* L, int bp_index) {
    CollisionShape shape;
    if (!L || !lua_istable(L, bp_index)) return shape;
    lua_pushstring(L, "CollisionShape");
    lua_rawget(L, bp_index);
    const char* kind = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "";
    const bool none = std::strcmp(kind, "None") == 0;
    const bool sphere = std::strcmp(kind, "Sphere") == 0;
    lua_pop(L, 1);
    if (none) {
        return shape;
    }
    const f32 sx = number_field(L, bp_index, "SizeX", 1);
    const f32 sy = number_field(L, bp_index, "SizeY", 1);
    const f32 sz = number_field(L, bp_index, "SizeZ", 1);
    if (sphere) {
        shape.type = CollisionShapeType::SPHERE;
        shape.sx = sx * 0.5f;
        shape.cx = number_field(L, bp_index, "CollisionOffsetX", 0);
        shape.cy = number_field(L, bp_index, "CollisionOffsetY", 0) + shape.sx;
        shape.cz = number_field(L, bp_index, "CollisionOffsetZ", 0);
        return shape;
    }
    shape.type = CollisionShapeType::BOX;
    shape.cx = number_field(L, bp_index, "CollisionOffsetX", 0);
    shape.cy = number_field(L, bp_index, "CollisionOffsetY", 0) + sy * 0.5f;
    shape.cz = number_field(L, bp_index, "CollisionOffsetZ", 0);
    shape.sx = sx * 0.5f;
    shape.sy = sy * 0.5f;
    shape.sz = sz * 0.5f;
    return shape;
}

std::pair<f32, f32> blueprint_footprint(lua_State* L, int bp_index) {
    if (!L || !lua_istable(L, bp_index)) return {0.0f, 0.0f};
    f32 sx = 0, sz = 0;
    lua_pushstring(L, "Footprint");
    lua_rawget(L, bp_index);
    if (lua_istable(L, -1)) {
        const int footprint = lua_gettop(L);
        sx = number_field(L, footprint, "SizeX", 0);
        sz = number_field(L, footprint, "SizeZ", 0);
    }
    lua_pop(L, 1);
    if (sx <= 0) sx = std::ceil(number_field(L, bp_index, "SizeX", 0));
    if (sz <= 0) sz = std::ceil(number_field(L, bp_index, "SizeZ", 0));
    return {sx, sz};
}

f32 collision_reach(const CollisionShape& shape) {
    const f32 centre = std::sqrt(shape.cx * shape.cx + shape.cy * shape.cy + shape.cz * shape.cz);
    switch (shape.type) {
    case CollisionShapeType::SPHERE: return centre + shape.sx;
    case CollisionShapeType::BOX:
        return centre + std::sqrt(shape.sx * shape.sx + shape.sy * shape.sy + shape.sz * shape.sz);
    case CollisionShapeType::NONE: break;
    }
    return 0;
}

Segment3 segment3(const Vector3& from, const Vector3& to) {
    const map::Segment s = map::segment(from.x, from.y, from.z, to.x, to.y, to.z);
    return {{s.ox, s.oy, s.oz}, {s.dx, s.dy, s.dz}, s.extent};
}

std::optional<LineContact> line_contact(const CollisionShape& shape, const Vector3& position,
                                        const Quaternion& orientation, const Vector3& from,
                                        const Vector3& to) {
    if (shape.type == CollisionShapeType::NONE) {
        return std::nullopt;
    }
    const Segment3 line = segment3(from, to);
    const Vector3 offset = mult_quad_vec(orientation, {shape.cx, shape.cy, shape.cz});
    const Vector3 centre{position.x + offset.x, position.y + offset.y, position.z + offset.z};
    const Vector3 diff{line.origin.x - centre.x, line.origin.y - centre.y,
                       line.origin.z - centre.z};
    const Vector3& dir = line.direction;
    f32 t = 0.0f;

    if (shape.type == CollisionShapeType::SPHERE) {
        const f32 r2 = shape.sx * shape.sx;
        const f32 a0 = ((diff.x * diff.x + diff.y * diff.y) + diff.z * diff.z) - r2;
        const f32 a1 = (dir.x * diff.x + dir.y * diff.y) + dir.z * diff.z;
        const f32 discr = a1 * a1 - a0;
        if (discr < 0.0f) {
            return std::nullopt;
        }
        const f32 tmp0 = line.extent * line.extent + a0;
        const f32 tmp1 = (2.0f * a1) * line.extent;
        const f32 qm = tmp0 - tmp1;
        const f32 qp = tmp0 + tmp1;
        if (static_cast<f64>(qm) * static_cast<f64>(qp) <= 0.0) {
            const f32 root = std::sqrt(discr);
            t = qm > 0.0f ? -a1 - root : -a1 + root;
        } else if (qm > 0.0f && std::fabs(a1) < line.extent) {
            t = discr >= 1e-6f ? -a1 - std::sqrt(discr) : -a1;
        } else {
            return std::nullopt;
        }
    } else {
        const QuatBasis basis(orientation);
        const Vector3 axes[3] = {basis.axis_x(), basis.axis_y(), basis.axis_z()};
        const f32 extents[3] = {shape.sx, shape.sy, shape.sz};
        f32 origin[3];
        f32 along[3];
        for (int i = 0; i < 3; ++i) {
            origin[i] = (diff.x * axes[i].x + diff.y * axes[i].y) + diff.z * axes[i].z;
            along[i] = (dir.x * axes[i].x + dir.y * axes[i].y) + dir.z * axes[i].z;
        }
        f32 t0 = -line.extent;
        f32 t1 = line.extent;
        const auto clip = [&](f32 denom, f32 numer) {
            if (denom > 0.0f) {
                if (numer > denom * t1) {
                    return false;
                }
                if (numer > denom * t0) {
                    t0 = numer / denom;
                }
                return true;
            }
            if (denom < 0.0f) {
                if (numer > denom * t0) {
                    return false;
                }
                if (numer > denom * t1) {
                    t1 = numer / denom;
                }
                return true;
            }
            return !(numer > 0.0f);
        };
        bool kept = true;
        for (int i = 0; i < 3 && kept; ++i) {
            kept =
                clip(along[i], -origin[i] - extents[i]) && clip(-along[i], origin[i] - extents[i]);
        }
        if (!kept || (t0 == -line.extent && t1 == line.extent)) {
            return std::nullopt;
        }
        t = t0;
    }

    const Vector3 at{line.origin.x + t * dir.x, line.origin.y + t * dir.y,
                     line.origin.z + t * dir.z};
    const Vector3 d{at.x - from.x, at.y - from.y, at.z - from.z};
    return LineContact{at, std::sqrt((d.x * d.x + d.y * d.y) + d.z * d.z)};
}

Vector3 collision_centre(const Entity& e) {
    const CollisionShape& s = e.collision_shape();
    const Vector3& p = e.position();
    if (s.type == CollisionShapeType::NONE) return p;
    const Vector3 c = mult_quad_vec(e.orientation(), {s.cx, s.cy, s.cz});
    return {p.x + c.x, p.y + c.y, p.z + c.z};
}

std::optional<std::pair<Vector3, Vector3>> collision_bounds(const Entity& e) {
    const CollisionShape& s = e.collision_shape();
    if (s.type == CollisionShapeType::NONE) {
        return std::nullopt;
    }
    const Vector3 c = collision_centre(e);
    if (s.type == CollisionShapeType::BOX) {
        Vector3 lo;
        Vector3 hi;
        box_bounds(c, e.orientation(), {s.sx, s.sy, s.sz}, lo, hi);
        return std::pair{lo, hi};
    }
    const f32 r = s.sx;
    return std::pair{Vector3{c.x - r, c.y - r, c.z - r}, Vector3{c.x + r, c.y + r, c.z + r}};
}

void box_bounds(const Vector3& centre, const Quaternion& q, const Vector3& half, Vector3& lo,
                Vector3& hi) {
    const f32 two_w = q.w * 2.0f;
    const f32 two_x = q.x * 2.0f;
    const f32 two_y = q.y * 2.0f;
    const f32 two_z = q.z * 2.0f;
    const f32 xx = two_x * q.x;
    const f32 yy = two_y * q.y;
    const f32 zz = two_z * q.z;
    const f32 xw = two_w * q.x;
    const f32 wy = two_w * q.y;
    const f32 wz = two_w * q.z;
    const f32 xy = two_y * q.x;
    const f32 xz = two_z * q.x;
    const f32 yz = two_z * q.y;
    OrientedBox box;
    box.centre = centre;
    box.axis[0] = {1.0f - (zz + yy), wz + xy, xz - wy};
    box.axis[1] = {xy - wz, 1.0f - (zz + xx), yz + xw};
    box.axis[2] = {wy + xz, yz - xw, 1.0f - (yy + xx)};
    box.extent[0] = half.x;
    box.extent[1] = half.y;
    box.extent[2] = half.z;
    box_bounds(box, lo, hi);
}

void box_bounds(const OrientedBox& box, Vector3& lo, Vector3& hi) {
    const f32 c[3] = {box.centre.x, box.centre.y, box.centre.z};
    const auto lane_of = [](const Vector3& v, int lane) {
        return lane == 0 ? v.x : (lane == 1 ? v.y : v.z);
    };
    f32 out_lo[3];
    f32 out_hi[3];
    for (int lane = 0; lane < 3; ++lane) {
        const f32 a = std::abs(box.extent[0] * lane_of(box.axis[0], lane));
        const f32 b = std::abs(box.extent[1] * lane_of(box.axis[1], lane));
        const f32 d = std::abs(box.extent[2] * lane_of(box.axis[2], lane));
        const f32 least = ((c[lane] - a) - b) - d;
        const f32 most = ((c[lane] + a) + b) + d;
        const f32 middle = 0.5f * (least + most);
        const f32 reach = 0.5f * (most - least);
        out_lo[lane] = middle - reach;
        out_hi[lane] = middle + reach;
    }
    lo = {out_lo[0], out_lo[1], out_lo[2]};
    hi = {out_hi[0], out_hi[1], out_hi[2]};
}

bool collision_bounds_xz(const Entity& e, f32& min_x, f32& min_z, f32& max_x, f32& max_z) {
    const auto bounds = collision_bounds(e);
    if (!bounds) {
        return false;
    }
    min_x = bounds->first.x;
    min_z = bounds->first.z;
    max_x = bounds->second.x;
    max_z = bounds->second.z;
    return true;
}

f32 shape_distance(const CollisionShape& shape, const Vector3& position,
                   const Quaternion& orientation, const Vector3& point) {
    if (shape.type == CollisionShapeType::NONE) return std::numeric_limits<f32>::infinity();
    Vector3 p = to_local(point, position, orientation);
    p = {p.x - shape.cx, p.y - shape.cy, p.z - shape.cz};
    if (shape.type == CollisionShapeType::SPHERE)
        return std::sqrt(p.x * p.x + p.y * p.y + p.z * p.z) - shape.sx;
    // Box: outside, the distance to it; inside, minus the depth.
    const f32 qx = std::abs(p.x) - shape.sx;
    const f32 qy = std::abs(p.y) - shape.sy;
    const f32 qz = std::abs(p.z) - shape.sz;
    const f32 ox = std::max(qx, 0.0f);
    const f32 oy = std::max(qy, 0.0f);
    const f32 oz = std::max(qz, 0.0f);
    return std::sqrt(ox * ox + oy * oy + oz * oz) + std::min(std::max({qx, qy, qz}), 0.0f);
}

OrientedBox oriented_box(const Vector3& centre, const Quaternion& orientation,
                         const Vector3& half) {
    const QuatBasis qb(orientation);
    OrientedBox b;
    b.centre = centre;
    b.axis[0] = qb.axis_x();
    b.axis[1] = qb.axis_y();
    b.axis[2] = qb.axis_z();
    b.extent[0] = half.x;
    b.extent[1] = half.y;
    b.extent[2] = half.z;
    return b;
}

std::optional<OrientedBox> collision_box(const Entity& e) {
    const CollisionShape& s = e.collision_shape();
    if (s.type != CollisionShapeType::BOX) {
        return std::nullopt;
    }
    const Vector3& p = e.position();
    const QuatBasis qb(e.orientation());
    const Vector3 rc = mult_quad_vec(e.orientation(), {s.cx, s.cy, s.cz});
    OrientedBox b;
    b.centre = {p.x + rc.x, p.y + rc.y, p.z + rc.z};
    b.axis[0] = qb.axis_x();
    b.axis[1] = qb.axis_y();
    b.axis[2] = qb.axis_z();
    b.extent[0] = s.sx;
    b.extent[1] = s.sy;
    b.extent[2] = s.sz;
    return b;
}

bool collision_bounds_and_box(const Entity& e, Vector3& out_min, Vector3& out_max,
                              OrientedBox& out_box, bool& out_is_box) {
    const CollisionShape& s = e.collision_shape();
    if (s.type == CollisionShapeType::NONE) {
        out_is_box = false;
        return false;
    }
    const Vector3 c = collision_centre(e);
    if (s.type == CollisionShapeType::BOX) {
        const QuatBasis qb(e.orientation());
        box_bounds(c, e.orientation(), {s.sx, s.sy, s.sz}, out_min, out_max);
        out_box.centre = c;
        out_box.axis[0] = qb.axis_x();
        out_box.axis[1] = qb.axis_y();
        out_box.axis[2] = qb.axis_z();
        out_box.extent[0] = s.sx;
        out_box.extent[1] = s.sy;
        out_box.extent[2] = s.sz;
        out_is_box = true;
        return true;
    }
    const f32 r = s.sx;
    out_min = {c.x - r, c.y - r, c.z - r};
    out_max = {c.x + r, c.y + r, c.z + r};
    out_box.centre = c;
    out_box.extent[0] = r;
    out_is_box = false;
    return true;
}

namespace {

f32 dot(const Vector3& a, const Vector3& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

Vector3 cross(const Vector3& a, const Vector3& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

/// A dot product summed (y, z) then x, as Moho's box projection forms each.
f32 dot_yzx(const Vector3& a, const Vector3& b) {
    return (a.y * b.y + a.z * b.z) + a.x * b.x;
}

// shortcut: Moho keeps the radius on the x87 stack (BoxRadiusOnAxisX87), which differs from
// these float steps only when a product is a float denormal; ported with the x87 helpers.
std::pair<f32, f32> project(const OrientedBox& b, const Vector3& axis) {
    const f32 centre = dot_yzx(axis, b.centre);
    const f32 radius = (std::abs(dot_yzx(axis, b.axis[2])) * b.extent[2] +
                        std::abs(dot_yzx(axis, b.axis[1])) * b.extent[1]) +
                       std::abs(dot_yzx(axis, b.axis[0])) * b.extent[0];
    return {centre - radius, centre + radius};
}

} // namespace

std::optional<BoxContact> box_contact(const OrientedBox& shape, const OrientedBox& box) {
    const std::array<Vector3, 3> a{shape.axis[0], shape.axis[2], shape.axis[1]};
    const std::array<Vector3, 3> b{box.axis[0], box.axis[2], box.axis[1]};
    std::array<Vector3, 15> axes;
    std::array<f32, 15> overlap{};
    // Test the 6 face axes first; ~85-95% of non-colliding pairs separate here without
    // computing any of the 9 edge-edge cross products (bit-identical to all-15 eager build).
    for (int i = 0; i < 3; ++i) {
        axes[i] = a[i];
        const auto [a_min, a_max] = project(shape, axes[i]);
        const auto [b_min, b_max] = project(box, axes[i]);
        if (a_min > b_max || b_min > a_max) {
            return std::nullopt;
        }
        overlap[i] = std::fmin(a_max, b_max) - std::fmax(a_min, b_min);
    }
    for (size_t i = 0; i < 3; ++i) {
        axes[3 + i] = b[i];
        const auto [a_min, a_max] = project(shape, axes[3 + i]);
        const auto [b_min, b_max] = project(box, axes[3 + i]);
        if (a_min > b_max || b_min > a_max) {
            return std::nullopt;
        }
        overlap[3 + i] = std::fmin(a_max, b_max) - std::fmax(a_min, b_min);
    }
    for (size_t i = 0; i < 3; ++i) {
        for (size_t j = 0; j < 3; ++j) {
            const size_t k = 6 + i * 3 + j;
            axes[k] = cross(a[i], b[j]);
            const auto [a_min, a_max] = project(shape, axes[k]);
            const auto [b_min, b_max] = project(box, axes[k]);
            if (a_min > b_max || b_min > a_max) {
                return std::nullopt;
            }
            overlap[k] = std::fmin(a_max, b_max) - std::fmax(a_min, b_min);
        }
    }
    std::optional<BoxContact> best;
    size_t best_axis = 0;
    for (size_t i = 0; i < axes.size(); ++i) {
        const f32 length_sq = dot(axes[i], axes[i]);
        if (length_sq < 1e-6f) {
            continue;
        }
        const f32 inverse = 1.0f / std::sqrt(length_sq);
        const f32 depth = overlap[i] * inverse;
        if (!best || depth < best->depth) {
            best =
                BoxContact{{axes[i].x * inverse, axes[i].y * inverse, axes[i].z * inverse}, depth};
            best_axis = i;
        }
    }
    if (!best) {
        return std::nullopt;
    }
    // Met edge to edge, Moho's manifold leaves the normal and the depth zero
    // (ComputeBoxBoxContactManifold, 0x00474830): a contact that pushes nothing.
    if (best_axis >= 6) {
        return BoxContact{{0, 0, 0}, 0.0f};
    }
    const Vector3 apart{box.centre.x - shape.centre.x, box.centre.y - shape.centre.y,
                        box.centre.z - shape.centre.z};
    if (dot(apart, best->normal) > 0.0f) {
        best->normal = {-best->normal.x, -best->normal.y, -best->normal.z};
    }
    return best;
}

bool shape_meets_box(const Entity& e, const OrientedBox& box) {
    const CollisionShape& s = e.collision_shape();
    if (s.type == CollisionShapeType::BOX) {
        return box_contact(*collision_box(e), box).has_value();
    }
    if (s.type != CollisionShapeType::SPHERE) {
        return false;
    }
    // Wm3's IntrBox3Sphere3::Test.
    const Vector3 c = collision_centre(e);
    const Vector3 d{c.x - box.centre.x, c.y - box.centre.y, c.z - box.centre.z};
    f32 outside = 0.0f;
    for (int i = 0; i < 3; ++i) {
        const f32 beyond = std::abs(dot(d, box.axis[i])) - box.extent[i];
        if (beyond > 0.0f) {
            outside += beyond * beyond;
        }
    }
    return outside <= s.sx * s.sx;
}

bool box_collides_sphere(const OrientedBox& box, const Vector3& centre, f32 radius) {
    const Vector3 d{centre.x - box.centre.x, centre.y - box.centre.y, centre.z - box.centre.z};
    f32 squared = 0.0f;
    for (int i = 0; i < 3; ++i) {
        const f32 along = dot(d, box.axis[i]);
        if (along < -box.extent[i]) {
            const f32 delta = along + box.extent[i];
            squared = delta * delta + squared;
        } else if (along > box.extent[i]) {
            const f32 delta = along - box.extent[i];
            squared = delta * delta + squared;
        }
    }
    return radius * radius > squared;
}

bool sphere_collides_sphere(const Vector3& at, f32 shape_radius, const Vector3& centre,
                            f32 radius) {
    const Vector3 d{centre.x - at.x, centre.y - at.y, centre.z - at.z};
    const f32 reach = radius + shape_radius;
    return reach * reach > (d.z * d.z + d.x * d.x) + d.y * d.y;
}

bool collides_sphere(const Entity& e, const Vector3& centre, f32 radius) {
    const CollisionShape& s = e.collision_shape();
    if (s.type == CollisionShapeType::BOX) {
        return box_collides_sphere(*collision_box(e), centre, radius);
    }
    if (s.type == CollisionShapeType::SPHERE) {
        return sphere_collides_sphere(collision_centre(e), s.sx, centre, radius);
    }
    return false;
}

bool point_in_shape(const Entity& e, const Vector3& point) {
    const CollisionShape& s = e.collision_shape();
    if (s.type == CollisionShapeType::BOX) {
        const OrientedBox box = *collision_box(e);
        const Vector3 d{point.x - box.centre.x, point.y - box.centre.y, point.z - box.centre.z};
        for (int i = 0; i < 3; ++i) {
            if (std::abs(dot(d, box.axis[i])) > box.extent[i]) {
                return false;
            }
        }
        return true;
    }
    if (s.type == CollisionShapeType::SPHERE) {
        const Vector3 c = collision_centre(e);
        const Vector3 d{point.x - c.x, point.y - c.y, point.z - c.z};
        return s.sx * s.sx > (d.x * d.x + d.z * d.z) + d.y * d.y;
    }
    return false;
}

std::optional<f32> terrain_crossing(const map::Terrain& terrain, const Vector3& from,
                                    const Vector3& to) {
    const auto at = [&](f32 t) {
        return Vector3{from.x + (to.x - from.x) * t, from.y + (to.y - from.y) * t,
                       from.z + (to.z - from.z) * t};
    };
    const auto below = [&terrain](const Vector3& p) {
        return p.y < terrain.get_terrain_height(p.x, p.z);
    };
    const f32 dx = to.x - from.x;
    const f32 dz = to.z - from.z;
    const auto samples = std::max(1, static_cast<int>(std::ceil(std::sqrt(dx * dx + dz * dz))));
    for (int i = 1; i <= samples; ++i) {
        const f32 t = static_cast<f32>(i) / static_cast<f32>(samples);
        if (!below(at(t))) continue;
        f32 lo = static_cast<f32>(i - 1) / static_cast<f32>(samples);
        f32 hi = t;
        for (int pass = 0; pass < 8; ++pass) {
            const f32 mid = 0.5f * (lo + hi);
            (below(at(mid)) ? hi : lo) = mid;
        }
        return hi;
    }
    return std::nullopt;
}

} // namespace osc::sim
