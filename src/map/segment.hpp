#pragma once

#include "core/types.hpp"

#include <cmath>

namespace osc::map {

/// Wild Magic's Segment3 between two points, as Moho builds it: its middle, its unit direction
/// (none for no length) and half its length.
struct Segment {
    f32 ox = 0, oy = 0, oz = 0;
    f32 dx = 0, dy = 0, dz = 0;
    f32 extent = 0;
};

inline Segment segment(f32 ax, f32 ay, f32 az, f32 bx, f32 by, f32 bz) {
    const f32 hx = (bx - ax) * 0.5f;
    const f32 hy = (by - ay) * 0.5f;
    const f32 hz = (bz - az) * 0.5f;
    Segment s{ax + hx, ay + hy, az + hz, 0, 0, 0, std::sqrt((hy * hy + hz * hz) + hx * hx)};
    if (s.extent > 0.0f) {
        const f32 inverse = 1.0f / s.extent;
        s.dx = hx * inverse;
        s.dy = hy * inverse;
        s.dz = hz * inverse;
    }
    return s;
}

/// Where a segment meets a surface, and how far that is along it.
struct SurfaceHit {
    f32 distance = 0;
    f32 x = 0, y = 0, z = 0;
};

/// The line Moho casts along a segment: from its first end, worked out again from its middle.
struct CastLine {
    f32 px, py, pz;
    f32 dx, dy, dz;
    f32 length;

    explicit CastLine(const Segment& s)
        : px(s.ox - s.dx * s.extent), py(s.oy - s.dy * s.extent), pz(s.oz - s.dz * s.extent),
          dx(s.dx), dy(s.dy), dz(s.dz), length(s.extent * 2.0f) {}

    SurfaceHit at(f32 t) const { return {t, px + dx * t, py + dy * t, pz + dz * t}; }
};

} // namespace osc::map
