#pragma once

#include "core/interned_string.hpp"
#include "core/types.hpp"
#include "sim/entity.hpp"

#include <string>
#include <string_view>

namespace osc::sim {

/// Interned string field for DecalSpec: 1-pointer copy/destruct with zero heap
/// allocations per splat, source-compatible with std::string / string_view /
/// const char* reads and writes across renderer and tests.
struct DecalString {
    InternedString value;

    DecalString() = default;
    DecalString(InternedString s) noexcept : value(s) {} // NOLINT(google-explicit-constructor)
    DecalString(std::string_view sv) : value(sv) {}      // NOLINT(google-explicit-constructor)
    DecalString(const std::string& s) : value(s) {}      // NOLINT(google-explicit-constructor)
    DecalString(const char* s)                           // NOLINT(google-explicit-constructor)
        : value(s ? std::string_view(s) : std::string_view{}) {}

    DecalString& operator=(InternedString s) noexcept {
        value = s;
        return *this;
    }
    DecalString& operator=(std::string_view sv) {
        value = InternedString(sv);
        return *this;
    }
    DecalString& operator=(const std::string& s) {
        value = InternedString(s);
        return *this;
    }
    DecalString& operator=(const char* s) {
        value = InternedString(s ? std::string_view(s) : std::string_view{});
        return *this;
    }

    const std::string& str() const noexcept { return value.str(); }
    operator const std::string&() const noexcept { // NOLINT(google-explicit-constructor)
        return value.str();
    }
    operator std::string_view() const noexcept { // NOLINT(google-explicit-constructor)
        return value.str();
    }
    operator InternedString() const noexcept { // NOLINT(google-explicit-constructor)
        return value;
    }
    const char* c_str() const noexcept { return value.c_str(); }
    size_t size() const noexcept { return value.size(); }
    bool empty() const noexcept { return value.empty(); }

    friend bool operator==(const DecalString& a, const DecalString& b) noexcept {
        return a.value == b.value;
    }
    friend bool operator==(const DecalString& a, std::string_view b) noexcept {
        return a.value == b;
    }
    friend bool operator==(const DecalString& a, const std::string& b) noexcept {
        return a.value == b;
    }
    friend bool operator==(const DecalString& a, const char* b) noexcept { return a.value == b; }
};

/// A decal's bounds on the ground (ProjectDecalToBoundsXZ): the extent of
/// its footprint.
struct DecalBounds {
    f32 min_x = 0, min_z = 0, max_x = 0, max_z = 0;
};

/// A decal or splat a script made (Moho's SDecalInfo; M212c): CreateDecal,
/// CreateSplat and CreateSplatOnBone. Placed by its corner, as the map's
/// decals are: its footprint runs from `position` along its turned x and z
/// axes, `size_x` by `size_z`.
struct DecalSpec {
    bool splat = false;
    bool has_bounds = false;
    DecalString type;     ///< CreateDecal's type name ("Albedo", ...); empty for a splat
    DecalString texture1; ///< as the script named them (the renderer resolves them)
    DecalString texture2;
    Vector3 position; ///< the footprint's corner
    f32 rotation_y = 0;
    f32 size_x = 1, size_z = 1;
    f32 lod = 0;         ///< its LOD cutoff; 0 or less: from its size
    u32 remove_tick = 0; ///< the tick it goes at; 0: never
    i32 army = -1;       ///< 0-based; none out of range
    u32 fidelity = 1;
    DecalBounds cached_bounds{}; ///< cached `decal_bounds`, valid when `has_bounds`
};

/// A heading as Moho turns one into a transform (BuildHeadingTransform):
/// about +y, w = cos h/2, y = sin h/2.
Quaternion heading_quaternion(f32 heading);

/// CreateDecalFromTransform's placement: `orientation`'s x and z axes,
/// flattened onto the ground, give the footprint's sides, and its middle
/// is `centre`. The corner is the centre less half of each side, and the
/// turn is -atan2(2(xz + wy), 1 - 2(z^2 + y^2)): -h for a heading h.
/// `duration` (seconds) ends it at `tick` + floor(duration * 10), or
/// never if it isn't over 0.
DecalSpec make_decal_spec(const Vector3& centre, const Quaternion& orientation, f32 size_x,
                          f32 size_z, f32 duration, u32 tick);

DecalBounds decal_bounds(const DecalSpec& spec);

/// The armies as the decals' sight rules see them (CDecalBuffer).
class DecalArmies {
public:
    virtual ~DecalArmies() = default;
    virtual size_t count() const = 0;
    /// Army `index` has a brain.
    virtual bool exists(size_t index) const = 0;
    virtual bool civilian(size_t index) const = 0;
    /// `army` counts `other` among its allies (itself included).
    virtual bool allied(size_t army, size_t other) const = 0;
    /// `observer`'s recon can detect the rectangle (ReconCanDetect with
    /// LOSNow): some cell of it is in its line of sight now.
    virtual bool detects(size_t observer, const DecalBounds& rect, f32 y) const = 0;
};

/// Which armies see a decal as it is made (CDecalBuffer::CreateHandle), a
/// bit per army (the first 32).
/// - A splat from a non-civilian army: every army; from a civilian one,
///   its allies.
/// - A decal, or a splat with no army: each non-civilian army allied to its
///   source or able to detect it, and that army's allies (those from its
///   own index up, as Moho's PropagateVisibilityToObserverAllies loops).
u32 decal_sight_at_creation(const DecalSpec& spec, const DecalArmies& armies);

/// One tick's look (CDecalBuffer::CleanupTick): army `tick % count`, if it
/// isn't a civilian and doesn't see it yet, looks at a decal, or a splat
/// with a lifetime made within 10 ticks. If it is allied to the source or
/// can detect it, it and its allies see it. Flags are never cleared.
u32 decal_sight_on_tick(const DecalSpec& spec, u32 seen_by, u32 created_tick, u32 tick,
                        const DecalArmies& armies);

/// The armies a decal can come to be seen by on a tick's look: the bits of
/// those that exist and aren't civilians.
u32 decal_sight_lookers(const DecalArmies& armies);

/// Whether decal_sight_on_tick can change it from `tick` on: not once every
/// one of `lookers` sees it, nor a splat but in its first 10 ticks (one
/// with a lifetime; one without never changes).
bool decal_sight_settled(const DecalSpec& spec, u32 seen_by, u32 created_tick, u32 tick,
                         u32 lookers);

} // namespace osc::sim
