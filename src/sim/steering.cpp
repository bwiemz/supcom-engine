#include "core/profiler.hpp"
#include "core/worker_pool.hpp"
#include "map/terrain.hpp"
#include "sim/steering.hpp"

#include "blueprints/footprint.hpp"
#include "core/dmath.hpp"
#include "map/pathfinding_grid.hpp"
#include "sim/collision.hpp"
#include "sim/collision_cells.hpp"
#include "sim/entity_registry.hpp"
#include "sim/flight_math.hpp"
#include "sim/navigator.hpp"
#include "sim/path_tables.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <ostream>
#include <unordered_map>
#include <vector>

namespace osc::sim {

namespace {

// Moho's CAiPathSpline and CAiSteeringImpl (faf-re).
constexpr int kNodes = 20;    ///< a path ahead: one node a tick (kDefaultPathNodeLimit)
constexpr int kStep = 3;      ///< predictions every third node
constexpr int kHoldTicks = 5; ///< a mode 4 path ends five still nodes on
/// Checks every half path ahead. Moho also checks at each of its
/// navigator's waypoints, which lie close together; the engine's A*
/// waypoints are few, and a 20-tick check can miss a meeting just past its
/// reach until the units touch.
constexpr int kCheckEvery = kNodes / 2;
constexpr f32 kCone = 0.707f; ///< ahead and going its way: within 45 degrees
constexpr f32 kTick = 0.1f;
constexpr f32 kPi = 3.14159265358979f;

struct V2 {
    f32 x = 0, z = 0;
};

f32 dot(V2 a, V2 b) {
    return a.x * b.x + a.z * b.z;
}
V2 normalized(V2 v) {
    const f32 l = std::sqrt(v.x * v.x + v.z * v.z);
    return l > 1e-6f ? V2{v.x / l, v.z / l} : V2{};
}
bool zero(V2 v) {
    return v.x * v.x + v.z * v.z <= 1e-6f;
}

Vector3 minus(const Vector3& a, const Vector3& b) {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}
f32 dot(const Vector3& a, const Vector3& b) {
    return a.y * b.y + a.z * b.z + a.x * b.x;
}
f32 distance_sq(const Vector3& a, const Vector3& b) {
    const Vector3 d = minus(a, b);
    return d.z * d.z + d.y * d.y + d.x * d.x;
}
/// moho::NormalizeVectorInto.
Vector3 normalized_or_zero(const Vector3& v) {
    const f32 length = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (!(length > 0.0f)) {
        return {};
    }
    const f32 inverse = 1.0f / length;
    return {v.x * inverse, inverse * v.y, inverse * v.z};
}

/// Its facing, flattened (heading 0 is +z, pi/2 is +x).
V2 forward(const Unit& u) {
    const f32 yaw = quat_yaw(u.orientation());
    return {osc::dmath::sin(yaw), osc::dmath::cos(yaw)};
}

/// A unit the pass steers: on the ground (or the water), able to move, not
/// carried, not dying or unfinished.
bool steers(const Unit& u) {
    return !u.destroyed() && !u.is_dying() && !u.is_being_built() && !u.is_air_unit() &&
           u.max_speed() > 0 && !u.transport_id() && !u.parent_entity_id();
}

/// CAiSteeringImpl::Execute runs for a carried unit too; its attached motion doesn't move it.
bool steers_moho(const Unit& u) {
    return !u.destroyed() && !u.is_dying() && !u.is_being_built() && !u.is_air_unit() &&
           u.max_speed() > 0;
}

bool can_fly(const Unit& u) {
    return u.motion_type_enum() == MotionType::Air;
}
bool moving(const Unit& u) {
    return u.navigator().busy();
}
f32 larger_size(const Unit& u) {
    return std::max(u.size_x(), u.size_z());
}
f32 footprint(const Unit& u) {
    return std::max(u.footprint_size_x(), u.footprint_size_z());
}
f32 accel(const Unit& u) {
    const f32 a = u.drive().max_accel * u.accel_mult();
    return a > 0 ? a : u.max_speed();
}

/// The unit its head order guards (or fights for, guarding), or 0.
EntityId guarded(const Unit& u) {
    return u.guarded_unit_id();
}

/// The transport its head order waits for, or 0.
EntityId awaited_transport(const Unit& u) {
    return u.awaited_transport();
}

/// Both in one formation (attacking or not), of one army: a formation is an
/// army's, and the guard key names only the guarded unit, which allies may
/// both guard.
bool same_formation(const Unit& a, const Unit& b) {
    const u64 f = formation_layer(a);
    return f != 0 && f == formation_layer(b) && a.army() == b.army();
}

bool attacking(const Unit& u) {
    return u.has_unit_state(UnitState::Attacking);
}

/// Hoisted owner fields for ignored() inside candidate loops.
struct OwnerIgnoreCtx {
    const Unit* owner = nullptr;
    EntityId owner_id{};
    UnitLayer layer_enum = UnitLayer::Land;
    const std::string* layer = nullptr;
    bool naval = false;
    bool ignores_structures = false;
    bool upgrading = false;
    EntityId awaited{};
    i32 army = -1;

    static OwnerIgnoreCtx make(const Unit& u) {
        return {
            &u,
            u.entity_id(),
            u.layer_enum(),
            &u.layer(),
            u.is_naval(),
            (u.footprint().flags & blueprints::kFootprintIgnoreStructures) != 0,
            u.has_unit_state(UnitState::Upgrading),
            awaited_transport(u),
            u.army(),
        };
    }
};

/// Moho's func_IsSourceUnit, as steering asks it (mode 2): whether the
/// owner ignores `c` altogether.
bool ignored_fast(const OwnerIgnoreCtx& o, const Unit& c) {
    if (&c == o.owner || !steers(c) || !c.is_mobile()) return true;
    if (c.has_unit_state(UnitState::Attached)) return true;
    if (c.layer_enum() != o.layer_enum ||
        (o.layer_enum == UnitLayer::Custom && c.layer() != *o.layer) || (o.naval && !c.is_naval()))
        return true;
    if (can_fly(c) && (c.is_air_unit() || c.transport_capacity() > 0)) return true;
    // One that ignores structures passes over a unit with no footprint flags at all
    // (func_IsSourceUnit, 0x0062EEA0).
    if (o.ignores_structures && c.footprint().flags == 0) return true;
    if (o.upgrading && c.creator_id() == o.owner_id) return true;
    return o.awaited && o.awaited == awaited_transport(c);
}

/// Moho's func_UnitMoreInLineToOther(a1, a2): the one that faces the other
/// less, or null when neither faces the other.
const Unit* more_in_line(const Unit& a1, const Unit& a2) {
    const V2 a1_to_a2 =
        normalized({a2.position().x - a1.position().x, a2.position().z - a1.position().z});
    const V2 a2_to_a1{-a1_to_a2.x, -a1_to_a2.z};
    const f32 a2_align = dot(a2_to_a1, forward(a2));
    const f32 a1_align = dot(a1_to_a2, forward(a1));
    if (a2_align <= 0 && a1_align <= 0) return nullptr;
    return a2_align <= a1_align ? &a2 : &a1;
}

/// Hoisted per-unit 2D OBB axes and constants invariant across predict() steps and candidates.
struct UnitObb2D {
    V2 forward;
    V2 right;
    f32 extent0 = 0;
    f32 size_z = 0;
    f32 max_accel = 0;
    f32 two_accel = 0; ///< exact power-of-2 multiply for braking_lead division parity
    f32 per = 0;

    static UnitObb2D make(const Unit& u) {
        const Quaternion& q = u.orientation();
        const f32 a = u.drive().max_accel;
        return {
            {((q.w * q.y) + (q.z * q.x)) * 2.0f, 1.0f - ((q.y * q.y) + (q.x * q.x)) * 2.0f},
            {1.0f - ((q.z * q.z) + (q.y * q.y)) * 2.0f, ((q.z * q.x) - (q.w * q.y)) * 2.0f},
            (u.size_x() + u.size_z()) * 0.25f,
            u.size_z(),
            a,
            a * 2.0f,
            u.navigator().has_spline() ? kTick : kStep * kTick,
        };
    }
};

/// Moho's braking lead (sub_596930's helper): how far ahead of it a unit
/// going `v` a second would stop.
f32 braking_lead(const Vector3& v, const UnitObb2D& o, bool ignore_braking) {
    if (ignore_braking || !(o.max_accel > 0.0f)) return 0.0f;
    const f32 speed_sq = v.x * v.x + v.y * v.y + v.z * v.z;
    return speed_sq / o.two_accel;
}

/// A unit's box in plan view, led by its braking distance: Moho's
/// BuildCollisionObb2D, centred the whole lead ahead of the unit and
/// (SizeZ + lead) long. So a unit braking further than its own length has
/// a box that no longer covers its rear; that is Moho's placement, kept.
struct Box {
    V2 center;
    V2 axis[2];
    f32 extent[2] = {};
};

Box box_of(const UnitObb2D& o, const Vector3& at, f32 lead, f32 length) {
    Box b;
    b.center = {at.x + o.forward.x * lead, o.forward.z * lead + at.z};
    b.axis[0] = o.right;
    b.axis[1] = o.forward;
    b.extent[0] = o.extent0;
    b.extent[1] = length * 0.5f;
    return b;
}

/// Wm3's TestBox2Box2, each bound summed in x87 precision.
bool boxes_meet(const Box& a, const Box& b) {
    const V2 d{b.center.x - a.center.x, b.center.z - a.center.z};
    const auto bound = [](f32 e, f32 e0, f32 c0, f32 e1, f32 c1) {
        return static_cast<f32>(static_cast<f64>(e) + static_cast<f64>(e0) * c0 +
                                static_cast<f64>(e1) * c1);
    };
    const f32 c00 = std::abs(dot(a.axis[0], b.axis[0]));
    const f32 c01 = std::abs(dot(a.axis[0], b.axis[1]));
    if (std::abs(dot(a.axis[0], d)) > bound(a.extent[0], b.extent[0], c00, b.extent[1], c01)) {
        return false;
    }
    const f32 c10 = std::abs(dot(a.axis[1], b.axis[0]));
    const f32 c11 = std::abs(dot(a.axis[1], b.axis[1]));
    if (std::abs(dot(a.axis[1], d)) > bound(a.extent[1], b.extent[0], c10, b.extent[1], c11)) {
        return false;
    }
    if (std::abs(dot(b.axis[0], d)) > bound(b.extent[0], a.extent[0], c00, a.extent[1], c10)) {
        return false;
    }
    return !(std::abs(dot(b.axis[1], d)) > bound(b.extent[1], a.extent[0], c01, a.extent[1], c11));
}

/// Moho's func_UnitsWillCollide: the two units' boxes, each led by its
/// braking distance at the given velocity, overlap.
bool will_collide_obb(const UnitObb2D& a, const Vector3& a_at, const Vector3& a_vel,
                      const UnitObb2D& b, const Vector3& b_at, const Vector3& b_vel,
                      bool ignore_braking) {
    const f32 a_lead = braking_lead(a_vel, a, ignore_braking);
    const f32 b_lead = braking_lead(b_vel, b, ignore_braking);
    const f32 a_length = a.size_z + a_lead;
    const f32 b_length = b.size_z + b_lead;
    const f32 reach = a_length + b_length;
    if (distance_sq(a_at, b_at) > reach * reach) {
        return false;
    }
    return boxes_meet(box_of(a, a_at, a_lead, a_length), box_of(b, b_at, b_lead, b_length));
}

bool will_collide(const Unit& a, const Vector3& a_at, const Vector3& a_vel, const Unit& b,
                  const Vector3& b_at, const Vector3& b_vel, bool ignore_braking) {
    return will_collide_obb(UnitObb2D::make(a), a_at, a_vel, UnitObb2D::make(b), b_at, b_vel,
                            ignore_braking);
}

/// Non-owning view over a unit's remaining spline nodes (zero copy, zero alloc).
struct SplineView {
    const path::Node* data = nullptr;
    size_t count = 0;

    bool empty() const { return count == 0; }
    size_t size() const { return count; }
    const Vector3& at(size_t i) const { return data[i].position; }
};

struct VecPathView {
    const std::vector<Vector3>* vec = nullptr;

    bool empty() const { return !vec || vec->empty(); }
    size_t size() const { return vec ? vec->size() : 0; }
    const Vector3& at(size_t i) const { return (*vec)[i]; }
};

/// Where the unit expects to be each of the next ticks.
void path_ahead(const Unit& u, std::vector<Vector3>& out) {
    u.navigator().path_ahead(u.position(), u.ground_speed(), u.max_speed(), accel(u), kNodes, out);
}

/// Each unit's path ahead, made once a tick: the pass runs before anything
/// moves, and a unit meets many others. A resolution that changes a unit's
/// path drops its entry. (Looked up by id only; nothing walks it.)
using PathCache = std::unordered_map<EntityId, std::vector<Vector3>>;

const std::vector<Vector3>& cached_path(PathCache& cache, const Unit& u) {
    auto [it, fresh] = cache.try_emplace(u.entity_id());
    if (fresh) path_ahead(u, it->second);
    return it->second;
}

/// Pure read-only first OBB meeting between `rec` and `other`, independent of `rec`'s held
/// collision so `preferred` candidates can be evaluated in parallel and combined per-candidate
/// in canonical order with bit-exact Moho tie-breaking.
struct FirstCollisionHit {
    bool has_hit = false;
    i32 tick = 0;
    Vector3 at{};
    Vector3 owner_at{};
    f32 dist_sq = 0.0f;
};

template <typename RecView, typename OtherView>
FirstCollisionHit first_collision_readonly(const Unit& rec, const UnitObb2D& rec_obb,
                                           const RecView& rec_path, const Unit& other,
                                           const UnitObb2D& other_obb, const OtherView& other_path,
                                           i32 now) {
    if (rec_path.empty() && other_path.empty()) return {};
    const bool ignore_braking = same_formation_layer(rec, other);
    Vector3 rec_at = rec.position();
    Vector3 other_at = other.position();
    Vector3 rec_vel = rec.velocity();
    Vector3 other_vel = other.velocity();
    const f32 rec_per = rec_obb.per;
    const f32 other_per = other_obb.per;
    const int rec_size = static_cast<int>(rec_path.size());
    const int other_size = static_cast<int>(other_path.size());
    for (int step = 0;; step += kStep) {
        if (rec_size > 0) {
            if (step >= rec_size) return {};
            const Vector3& p = rec_path.at(static_cast<size_t>(step));
            rec_vel = step > 0 ? Vector3{(p.x - rec_at.x) / rec_per, (p.y - rec_at.y) / rec_per,
                                         (p.z - rec_at.z) / rec_per}
                               : rec.velocity();
            rec_at = p;
        }
        if (other_size > 0) {
            if (step >= other_size) return {};
            const Vector3& p = other_path.at(static_cast<size_t>(step));
            other_vel =
                step > 0 ? Vector3{(p.x - other_at.x) / other_per, (p.y - other_at.y) / other_per,
                                   (p.z - other_at.z) / other_per}
                         : other.velocity();
            other_at = p;
        }
        if (will_collide_obb(rec_obb, rec_at, rec_vel, other_obb, other_at, other_vel,
                             ignore_braking)) {
            return {true, now + step, other_at, rec_at, distance_sq(rec_at, other_at)};
        }
        if (rec_size == 0 && other_size == 0) return {};
    }
}

/// Pure read-only PredictCollisionForSteerings into `rec_col`; returns true if `rec_col` changed.
template <typename RecView, typename OtherView>
bool predict_collision_readonly(const Unit& rec, const UnitObb2D& rec_obb, const RecView& rec_path,
                                const Unit& other, const UnitObb2D& other_obb,
                                const OtherView& other_path, i32 now,
                                Navigator::Collision& rec_col) {
    if (rec_path.empty() && other_path.empty()) return false;
    bool mutated = false;
    if (rec_col.other == other.entity_id()) {
        rec_col = {};
        mutated = true;
    }
    const bool ignore_braking = same_formation_layer(rec, other);
    Vector3 rec_at = rec.position();
    Vector3 other_at = other.position();
    // A unit with no path keeps a velocity of zero throughout (retail 0x00597800 reads one only
    // from a path: the unit's own at its first node, then its steps).
    Vector3 rec_vel{};
    Vector3 other_vel{};
    // Past the first node, a unit on Moho's spline has for velocity its step since the node
    // three back, read as one tick's (retail 0x0059E2D0 subtracts the nodes and
    // UnitsWillCollide scales by 10): three times its speed, so its braking lead is nine
    // times its own. The grid drive's sampled path keeps its true speed.
    const f32 rec_per = rec_obb.per;
    const f32 other_per = other_obb.per;
    const int rec_size = static_cast<int>(rec_path.size());
    const int other_size = static_cast<int>(other_path.size());
    for (int step = 0;; step += kStep) {
        if (rec_col.other && rec_col.tick < now + step) return mutated;
        if (rec_size > 0) {
            if (step >= rec_size) return mutated;
            const Vector3& p = rec_path.at(static_cast<size_t>(step));
            rec_vel = step > 0 ? Vector3{(p.x - rec_at.x) / rec_per, (p.y - rec_at.y) / rec_per,
                                         (p.z - rec_at.z) / rec_per}
                               : rec.velocity();
            rec_at = p;
        }
        if (other_size > 0) {
            if (step >= other_size) return mutated;
            const Vector3& p = other_path.at(static_cast<size_t>(step));
            other_vel =
                step > 0 ? Vector3{(p.x - other_at.x) / other_per, (p.y - other_at.y) / other_per,
                                   (p.z - other_at.z) / other_per}
                         : other.velocity();
            other_at = p;
        }
        const bool has_col = static_cast<bool>(rec_col.other);
        if (has_col && rec_col.tick == now + step) {
            if (!(distance_sq(rec_at, rec_col.at) > distance_sq(rec_at, other_at))) {
                return mutated;
            }
        }
        if (will_collide_obb(rec_obb, rec_at, rec_vel, other_obb, other_at, other_vel,
                             ignore_braking)) {
            const f32 held = has_col ? distance_sq(rec_at, rec_col.at) : 9999.0f;
            if (held > distance_sq(rec_at, other_at)) {
                rec_col = {other.entity_id(), now + step, other_at, 1};
                mutated = true;
            }
            return mutated;
        }
        if (rec_size == 0 && other_size == 0) return mutated;
    }
}

/// Moho's PredictCollisionForSteerings: walk `rec`'s path and `other`'s
/// together, every third node, and record in `rec`'s navigator the first
/// meeting nearer than the one it holds.
template <typename RecView, typename OtherView>
void predict_view(Unit& rec, const UnitObb2D& rec_obb, const RecView& rec_path, const Unit& other,
                  const UnitObb2D& other_obb, const OtherView& other_path, i32 now) {
    Navigator& nav = rec.navigator();
    Navigator::Collision col = nav.collision();
    if (predict_collision_readonly(rec, rec_obb, rec_path, other, other_obb, other_path, now,
                                   col)) {
        if (!col.other) nav.clear_collision();
        else nav.set_collision(col);
    }
}

/// Moho's CheckCollisions: the units near `owner` it would meet, each
/// predicted for whichever of the two yields.
void check(SimState& sim, Unit& owner, i32 now, PathCache& cache) {
    Navigator& nav = owner.navigator();
    nav.clear_collision();
    const std::vector<Vector3>& owner_path = cached_path(cache, owner);
    nav.set_next_check(now + kCheckEvery);
    if (owner.layer() == "Sub") return; // Moho checks no submerged owner
    const f32 a = accel(owner);
    const f32 radius = static_cast<f32>(owner_path.size()) * owner.max_speed() * kTick +
                       owner.max_speed() * owner.max_speed() / (a * 2.0f) + larger_size(owner);
    const OwnerIgnoreCtx owner_ctx = OwnerIgnoreCtx::make(owner);
    const UnitObb2D owner_obb = UnitObb2D::make(owner);
    const VecPathView owner_view{&owner_path};
    thread_local std::vector<Entity*> radius_scratch;
    sim.entity_registry().units_in_radius_into(owner.position().x, owner.position().z, radius,
                                               radius_scratch);
    for (Entity* e : radius_scratch) {
        auto& c = static_cast<Unit&>(*e);
        if (ignored_fast(owner_ctx, c)) continue;
        if (c.navigator().sidestepping()) continue; // a PT_2 path under way
        const std::vector<Vector3>& cand_path = cached_path(cache, c);
        const UnitObb2D cand_obb = UnitObb2D::make(c);
        const VecPathView cand_view{&cand_path};
        if (c.army() == owner_ctx.army && !outranks(c, owner)) {
            predict_view(c, cand_obb, cand_view, owner, owner_obb, owner_view, now); // it yields
        } else if (!cand_path.empty() || can_fly(c)) {
            predict_view(owner, owner_obb, owner_view, c, cand_obb, cand_view, now); // owner yields
        }
    }
}

/// Which of two units that yield to each other goes first: the one that
/// outranks the other without being outranked back, else the lower id.
bool wins(const Unit& a, const Unit& b) {
    const bool ab = outranks(a, b), ba = outranks(b, a);
    if (ab != ba) return ab;
    return a.entity_id() < b.entity_id();
}

/// Where a sidestep to `p` ends, as Moho's func_TryBuildStructureAt(border 1)
/// finds it: `p` if the unit's footprint fits there, else the first place
/// that fits a cell at a time in square rings round it (900 tries), snapped
/// to its footprint's cells; none when `p` is within a cell of the playable
/// area's edge (the binary tests the first place's bounds throughout).
bool place(SimState& sim, const Unit& u, Vector3& p) {
    const OccupancyRect b = sim.move_bounds(u.army(), false);
    if (p.x - 1 < static_cast<f32>(b.x0) || p.z - 1 < static_cast<f32>(b.z0) ||
        p.x + 1 > static_cast<f32>(b.x1) || p.z + 1 > static_cast<f32>(b.z1))
        return false;
    const blueprints::Footprint& fp = u.footprint();
    const PathTables* tables = sim.path_tables();
    const map::Terrain* terrain = sim.terrain();
    const auto fits = [&](f32 x, f32 z) {
        const u8 caps =
            (tables && terrain)
                ? tables->caps_cache().footprint_fits_at(fp, *terrain, sim.occupancy(), x, z)
                : sim.footprint_fits_at(fp, x, z);
        if (caps == 0) return false;
        const OccupancyRect r = footprint_rect(fp, x, z);
        p.x = static_cast<f32>(r.x0) + static_cast<f32>(fp.size_x) * 0.5f;
        p.z = static_cast<f32>(r.z0) + static_cast<f32>(fp.size_z) * 0.5f;
        return true;
    };
    const f32 x = p.x, z = p.z;
    if (fits(x, z)) return true;
    int tries = 0;
    for (int ring = 1; tries < 900; ++ring) {
        for (int i = -ring; i <= ring; ++i) {
            const int step = i == -ring || i == ring ? 1 : 2 * ring;
            for (int j = -ring; j <= ring; j += step) {
                ++tries;
                if (fits(x + static_cast<f32>(i), z + static_cast<f32>(j))) return true;
            }
        }
    }
    return false;
}

/// A line of the steering log (SimState::set_steer_log).
void steer_log(const SimState& sim, const Unit& u, const char* what) {
    if (std::ostream* out = sim.steer_log())
        *out << "STEER t=" << sim.tick_count() << ' ' << u.blueprint_id() << ' ' << what << " #"
             << EntityRegistry::moho_id(u.entity_id()) << '\n';
}

// ---- Moho pathing: CAiSteeringImpl on the unit's spline ----

/// Non-owning view over a unit's remaining spline nodes (none without a spline).
SplineView spline_view(const Unit& u) {
    const Navigator& nav = u.navigator();
    if (!nav.has_spline()) return {};
    const auto& nodes = nav.spline().nodes();
    const size_t cur = nav.spline().current();
    if (cur >= nodes.size()) return {};
    return {nodes.data() + cur, nodes.size() - cur};
}

/// Where Moho judges a unit in a meeting: its spline's next node, else where it is
/// (ResolvePathProbePosition).
Vector3 probe_at(const Unit& u) {
    const Navigator& nav = u.navigator();
    if (nav.has_spline() && !nav.spline().empty()) {
        return nav.spline().nodes()[nav.spline().current()].position;
    }
    return u.position();
}

bool ignores_structures(const Unit& u) {
    return (u.footprint().flags & blueprints::kFootprintIgnoreStructures) != 0;
}

/// Zero-alloc sphere gather visiting every unit meeting `(c, r)` (past radius 3, also its
/// 0.707 inner box) in exact Moho CollisionCells LIFO order. `pre_filter` runs BEFORE
/// expensive collision_box/box_sphere_overlap; a conservative unit-quaternion reach check
/// (matching EntityRegistry::any_unit_collider's `shape_reach * 1.01 + 0.01` + NaN bypass)
/// rejects far BOX candidates before building their OrientedBox.
template <typename PreFilter, typename Visit>
void for_each_unit_meeting_sphere(SimState& sim, const Vector3& c, f32 r, PreFilter&& pre_filter,
                                  Visit&& visit) {
    constexpr f32 kReach = 32.0f; // past any unit's shape from its centre
    const f32 inner = r * 0.70700002f;
    const auto test_entity = [&](Entity& e) {
        if (!pre_filter(e)) return;
        const CollisionShape& shape = e.collision_shape();
        Vector3 lo, hi;
        bool meets = false;
        if (shape.type == CollisionShapeType::BOX) {
            Vector3 c_lo, c_hi;
            if (e.has_reliable_world_aabb_y() && e.cached_world_aabb(c_lo, c_hi)) {
                const f32 lim_x = std::max(0.0f, std::max(c_lo.x - c.x, c.x - c_hi.x));
                const f32 lim_y = std::max(0.0f, std::max(c_lo.y - c.y, c.y - c_hi.y));
                const f32 lim_z = std::max(0.0f, std::max(c_lo.z - c.z, c.z - c_hi.z));
                const f32 r_slack = r + 1e-3f;
                const f32 in_slack = inner + 1e-3f;
                if (lim_x * lim_x + lim_y * lim_y + lim_z * lim_z > r_slack * r_slack &&
                    (r <= 3.0f || lim_x > in_slack || lim_y > in_slack || lim_z > in_slack)) {
                    return;
                }
                if (r > 3.0f) {
                    const f32 in_safe = inner - 1e-3f;
                    if (c.x - in_safe < c_hi.x && c_lo.x < c.x + in_safe &&
                        c.y - in_safe < c_hi.y && c_lo.y < c.y + in_safe &&
                        c.z - in_safe < c_hi.z && c_lo.z < c.z + in_safe) {
                        visit(e);
                        return;
                    }
                }
            }
            const Quaternion& q = e.orientation();
            const f32 norm = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
            const f32 reach = e.shape_reach() * 1.01f + 0.01f;
            if (std::abs(norm - 1.0f) <= 1e-3f && reach >= 0.0f) {
                const Vector3& pos = e.position();
                const f32 dx = pos.x - c.x;
                const f32 dy = pos.y - c.y;
                const f32 dz = pos.z - c.z;
                const f32 lim = r + reach;
                if (std::abs(dx) > lim || std::abs(dy) > lim || std::abs(dz) > lim) return;
                const f32 d2_xz = dx * dx + dz * dz;
                if (d2_xz > lim * lim) {
                    const f32 in_lim = inner + reach;
                    if (r <= 3.0f || std::abs(dx) > in_lim || std::abs(dz) > in_lim ||
                        std::abs(dy) > in_lim) {
                        return;
                    }
                } else if (r <= 3.0f && d2_xz + dy * dy > lim * lim) {
                    return;
                }
                const f32 accept_r = r - reach;
                if (accept_r > 0.0f && d2_xz + dy * dy <= accept_r * accept_r) {
                    visit(e);
                    return;
                }
            }
            const OrientedBox box = *collision_box(e);
            Vector3 half{};
            for (int i = 0; i < 3; ++i) {
                half.x += std::abs(box.axis[i].x) * box.extent[i];
                half.y += std::abs(box.axis[i].y) * box.extent[i];
                half.z += std::abs(box.axis[i].z) * box.extent[i];
            }
            lo = {box.centre.x - half.x, box.centre.y - half.y, box.centre.z - half.z};
            hi = {box.centre.x + half.x, box.centre.y + half.y, box.centre.z + half.z};
            meets = box_sphere_overlap(box, c, r);
        } else if (shape.type == CollisionShapeType::SPHERE) {
            const Vector3 at = collision_centre(e);
            lo = {at.x - shape.sx, at.y - shape.sx, at.z - shape.sx};
            hi = {at.x + shape.sx, at.y + shape.sx, at.z + shape.sx};
            const f32 dx = at.x - c.x, dy = at.y - c.y, dz = at.z - c.z;
            meets = dx * dx + dy * dy + dz * dz <= (r + shape.sx) * (r + shape.sx);
        } else {
            return;
        }
        const bool in_inner = r > 3.0f && !(c.x - inner > hi.x) && !(lo.x > c.x + inner) &&
                              !(c.y - inner > hi.y) && !(lo.y > c.y + inner) &&
                              !(c.z - inner > hi.z) && !(lo.z > c.z + inner);
        if (in_inner || meets) visit(e);
    };

    const CollisionCells& cells = sim.entity_registry().collision_cells();
    if (cells.initialized()) {
        cells.for_each_in_rect(CollisionCells::box_rect(c.x - r, c.z - r, c.x + r, c.z + r), true,
                               false, false, test_entity);
    } else {
        thread_local std::vector<Entity*> fallback_buf;
        sim.entity_registry().units_in_radius_into(c.x, c.z, r + kReach, fallback_buf);
        for (Entity* e : fallback_buf) test_entity(*e);
    }
}

struct SteerEntry {
    static constexpr u32 kSingleCell = 1u << 0;
    static constexpr u32 kBox = 1u << 1;
    static constexpr u32 kSphere = 1u << 2;
    static constexpr u32 kReliableAabb = 1u << 3;
    static constexpr u32 kNaval = 1u << 5u;
    static constexpr u32 kIgnoresStructures = 1u << 6u;
    static constexpr u32 kFootprintFlagsZero = 1u << 8u;
    static constexpr u32 kCanFly = 1u << 9u;

    Unit* unit = nullptr;
    f32 px = 0, py = 0, pz = 0;
    f32 aabb_lo_x = 0, aabb_lo_y = 0, aabb_lo_z = 0;
    f32 aabb_hi_x = 0, aabb_hi_y = 0, aabb_hi_z = 0;
    f32 reach = -1.0f;
    f32 fwd_x = 0, fwd_z = 0;
    UnitObb2D obb{};
    f32 footprint = 0;
    i32 army = -1;
    UnitLayer layer_enum = UnitLayer::Land;
    u32 flags = 0;
    EntityId entity_id{};
    EntityId creator_id{};
};

struct OwnerRankCtx {
    bool immobile_or_upgrading = false;
    bool naval = false;
    bool ignores_structures = false;
    bool grounded_flier = false;
    bool has_awaited = false;
    bool is_moving = false;
    f32 fp_size = 0;
    f32 px = 0, pz = 0;
    f32 fwd_x = 0, fwd_z = 0;
    EntityId entity_id{};
    EntityId guarded_id{};

    static OwnerRankCtx make(const Unit& u) {
        const V2 f = forward(u);
        return {
            u.immobile() || u.has_unit_state(UnitState::Upgrading),
            u.is_naval(),
            (u.footprint().flags & blueprints::kFootprintIgnoreStructures) != 0,
            can_fly(u) && !u.is_air_unit(),
            static_cast<bool>(awaited_transport(u)),
            moving(u),
            footprint(u),
            u.position().x,
            u.position().z,
            f.x,
            f.z,
            u.entity_id(),
            guarded(u),
        };
    }
};

inline bool ignored_entry(const OwnerIgnoreCtx& o, const SteerEntry& e) {
    if (e.unit == o.owner) return true;
    if (e.layer_enum != o.layer_enum ||
        (o.layer_enum == UnitLayer::Custom && e.unit->layer() != *o.layer) ||
        (o.naval && (e.flags & SteerEntry::kNaval) == 0))
        return true;
    if (o.ignores_structures && (e.flags & SteerEntry::kFootprintFlagsZero) != 0) return true;
    if (o.upgrading && e.creator_id == o.owner_id) return true;
    return o.awaited && o.awaited == awaited_transport(*e.unit);
}

inline bool outranks_entry(const SteerEntry& a, const OwnerRankCtx& b) {
    const Unit& au = *a.unit;
    if (au.immobile() || au.has_unit_state(UnitState::Upgrading)) return true;
    if (b.immobile_or_upgrading) return false;
    const bool a_naval = (a.flags & SteerEntry::kNaval) != 0;
    if (a_naval != b.naval) return a_naval;
    const bool a_ignores = (a.flags & SteerEntry::kIgnoresStructures) != 0;
    if (a_ignores != b.ignores_structures) return a_ignores;
    if ((a.flags & SteerEntry::kCanFly) != 0 && !au.is_air_unit()) return true;
    if (b.grounded_flier) return false;
    if (awaited_transport(au) && !b.has_awaited) return true;
    if (guarded(au) == b.entity_id) return false;
    if (b.guarded_id == a.entity_id) return true;
    const bool a_moving = moving(au);
    if (a_moving != b.is_moving) return !a_moving;
    if (a.footprint != b.fp_size) return a.footprint > b.fp_size;
    // more_in_line(b, a): a1 = b (owner), a2 = a (candidate) — exact sqrt-free fast path
    // with bit-identical normalized() fallback only near zero/tie boundaries.
    const f32 dx = a.px - b.px;
    const f32 dz = a.pz - b.pz;
    const f32 len2 = dx * dx + dz * dz;
    if (len2 > 1e-12f) {
        const f32 raw_a = -dx * a.fwd_x - dz * a.fwd_z;
        const f32 raw_b = dx * b.fwd_x + dz * b.fwd_z;
        if (raw_a > 0.0f || raw_b > 0.0f) {
            const f32 diff = raw_a - raw_b;
            const f32 tol = 1e-5f * (std::abs(raw_a) + std::abs(raw_b));
            if (diff < -tol) return true;
            if (diff > tol) return false;
            const V2 b_to_a = normalized({dx, dz});
            const V2 a_to_b{-b_to_a.x, -b_to_a.z};
            const f32 a_align = dot(a_to_b, {a.fwd_x, a.fwd_z});
            const f32 b_align = dot(b_to_a, {b.fwd_x, b.fwd_z});
            if (!(a_align <= 0 && b_align <= 0)) return a_align <= b_align;
        } else if (!(raw_a < 0.0f && raw_b < 0.0f)) {
            const V2 b_to_a = normalized({dx, dz});
            const V2 a_to_b{-b_to_a.x, -b_to_a.z};
            const f32 a_align = dot(a_to_b, {a.fwd_x, a.fwd_z});
            const f32 b_align = dot(b_to_a, {b.fwd_x, b.fwd_z});
            if (!(a_align <= 0 && b_align <= 0)) return a_align <= b_align;
        }
    }
    return a.entity_id < b.entity_id;
}

struct MultiCellDedup {
    struct Slot {
        const Unit* key = nullptr;
        u32 gen = 0;
    };
    std::vector<Slot> slots;
    u32 mask = 0;
    u32 gen = 1;
    u32 used = 0;

    static size_t hash_unit(const Unit* p) {
        auto v = static_cast<u64>(reinterpret_cast<uintptr_t>(p));
        v >>= 4;
        v ^= v >> 30;
        v *= 0xbf58476d1ce4e5b9ULL;
        v ^= v >> 27;
        v *= 0x94d049bb133111ebULL;
        return static_cast<size_t>(v ^ (v >> 31));
    }
    void ensure_cap(u32 cap) {
        if (slots.size() >= cap) return;
        std::vector<Slot> next(cap);
        const u32 nmask = cap - 1;
        for (const Slot& s : slots) {
            if (s.gen != gen) continue;
            size_t idx = hash_unit(s.key) & nmask;
            while (next[idx].gen == gen) idx = (idx + 1) & nmask;
            next[idx] = s;
        }
        slots.swap(next);
        mask = nmask;
    }
    void reset() {
        used = 0;
        if (slots.empty()) {
            slots.resize(64);
            mask = 63;
            gen = 1;
            return;
        }
        if (++gen == 0) {
            for (Slot& s : slots) s.gen = 0;
            gen = 1;
        }
    }
    bool insert(const Unit* key) {
        if ((used + 1) * 2 > slots.size()) ensure_cap(static_cast<u32>(slots.size() * 2));
        size_t idx = hash_unit(key) & mask;
        while (slots[idx].gen == gen) {
            if (slots[idx].key == key) return false;
            idx = (idx + 1) & mask;
        }
        slots[idx] = {key, gen};
        ++used;
        return true;
    }
};

/// Per-tick read-only flat grid of steerable mobile units in exact Moho CollisionCells LIFO order,
/// shared across all armies on the same tick whenever CollisionCells and destroy counts are
/// unchanged. Uses CollisionCells' occupancy bitmap to skip empty cells and writes directly into
/// `entries` with no temporary staging copy.
struct SteerGrid {
    const SimState* built_sim = nullptr;
    u64 built_sim_gen = 0;
    u32 built_tick = ~0u;
    u64 built_units_epoch = 0;
    u64 built_destroy_epoch = 0;
    size_t built_destroyed_count = 0;
    i32 width = 0;
    i32 height = 0;
    i32 shift = 0;
    u32 last_index = 0;
    bool no_wrap = false;
    struct CellSpan {
        u32 begin = 0;
        u32 count = 0;
    };
    struct RawRef {
        Unit* unit = nullptr;
        u8 flags = 0; ///< bit0: single_cell, bit1: can_fly, bit2: is_box
    };
    std::vector<CellSpan> cells;
    std::vector<u32> non_empty_cells;
    std::vector<RawRef> raw_refs;
    std::vector<SteerEntry> entries;

    bool matches(const SimState* sim, u64 sim_gen, u32 tick, u64 units_epoch, u64 destroy_epoch,
                 size_t destroyed_count) const noexcept {
        return built_sim == sim && built_sim_gen == sim_gen && built_tick == tick &&
               built_units_epoch == units_epoch && built_destroy_epoch == destroy_epoch &&
               built_destroyed_count == destroyed_count && width > 0 && height > 0;
    }

    void build(const CollisionCells& cc, const SimState* sim, u64 sim_gen, u32 tick,
               u64 units_epoch, u64 destroy_epoch, size_t destroyed_count) {
        PROFILE_ZONE("Steer::build_grid");
        built_sim = sim;
        built_sim_gen = sim_gen;
        built_tick = tick;
        built_units_epoch = units_epoch;
        built_destroy_epoch = destroy_epoch;
        built_destroyed_count = destroyed_count;

        const auto v = cc.unit_cell_view();
        width = v.width;
        height = v.height;
        shift = v.shift;
        last_index = v.last_index;
        no_wrap = v.no_wrap;
        if (cells.size() != v.cell_count) {
            cells.assign(v.cell_count, {0, 0});
        } else {
            for (const u32 c : non_empty_cells) cells[c] = {0, 0};
        }
        non_empty_cells.clear();
        raw_refs.clear();
        for (size_t w = 0; w < v.non_empty_word_count; ++w) {
            u64 bits = v.non_empty_bits[w];
            while (bits != 0) {
                const u32 bit = static_cast<u32>(std::countr_zero(bits));
                bits &= bits - 1;
                const u32 c = static_cast<u32>(w << 6u) + bit;
                u32 idx = v.head[c];
                if (idx == CollisionCells::kNil) continue;
                const u32 start = static_cast<u32>(raw_refs.size());
                while (idx != CollisionCells::kNil) {
                    const auto& n = v.nodes[idx];
                    idx = n.next;
                    auto* u = static_cast<Unit*>(n.entity);
                    if (!steers(*u) || !u->is_mobile() || u->has_unit_state(UnitState::Attached)) {
                        continue;
                    }
                    const bool cf = can_fly(*u);
                    if (cf && (u->is_air_unit() || u->transport_capacity() > 0)) continue;
                    const CollisionShapeType st = u->collision_shape().type;
                    if (st != CollisionShapeType::BOX && st != CollisionShapeType::SPHERE) continue;
                    const u8 rfl =
                        static_cast<u8>(((n.cell & CollisionCells::kSingleCellBit) != 0 ? 1u : 0u) |
                                        (cf ? 2u : 0u) | (st == CollisionShapeType::BOX ? 4u : 0u));
                    raw_refs.push_back({u, rfl});
                }
                const u32 cnt = static_cast<u32>(raw_refs.size()) - start;
                if (cnt > 0) {
                    cells[c] = {start, cnt};
                    non_empty_cells.push_back(c);
                }
            }
        }

        const size_t raw_n = raw_refs.size();
        entries.resize(raw_n);
        const RawRef* const raw_ptr = raw_refs.data();
        SteerEntry* const out_ptr = entries.data();
        auto fill_range = [raw_ptr, out_ptr](size_t lo, size_t hi) {
            for (size_t k = lo; k < hi; ++k) {
                const RawRef& ref = raw_ptr[k];
                Unit& u = *ref.unit;
                SteerEntry& e = out_ptr[k];
                e.unit = &u;
                const Vector3& pos = u.position();
                e.px = pos.x;
                e.py = pos.y;
                e.pz = pos.z;
                u32 fl = (ref.flags & 1u) != 0 ? SteerEntry::kSingleCell : 0u;
                if ((ref.flags & 4u) != 0) {
                    fl |= SteerEntry::kBox;
                    Vector3 lo_b, hi_b;
                    if (u.has_reliable_world_aabb_y() && u.cached_world_aabb(lo_b, hi_b)) {
                        fl |= SteerEntry::kReliableAabb;
                        e.aabb_lo_x = lo_b.x;
                        e.aabb_lo_y = lo_b.y;
                        e.aabb_lo_z = lo_b.z;
                        e.aabb_hi_x = hi_b.x;
                        e.aabb_hi_y = hi_b.y;
                        e.aabb_hi_z = hi_b.z;
                    }
                    const Quaternion& q = u.orientation();
                    const f32 norm = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
                    const f32 r_val = u.shape_reach() * 1.01f + 0.01f;
                    e.reach = (std::abs(norm - 1.0f) <= 1e-3f && r_val >= 0.0f) ? r_val : -1.0f;
                } else {
                    fl |= SteerEntry::kSphere;
                    e.reach = -1.0f;
                }
                if (u.is_naval()) fl |= SteerEntry::kNaval;
                const u8 fp_flags = u.footprint().flags;
                if ((fp_flags & blueprints::kFootprintIgnoreStructures) != 0)
                    fl |= SteerEntry::kIgnoresStructures;
                if (fp_flags == 0) fl |= SteerEntry::kFootprintFlagsZero;
                if ((ref.flags & 2u) != 0) fl |= SteerEntry::kCanFly;
                e.flags = fl;
                const V2 fwd = forward(u);
                e.fwd_x = fwd.x;
                e.fwd_z = fwd.z;
                e.obb = UnitObb2D::make(u);
                e.footprint = footprint(u);
                e.army = u.army();
                e.layer_enum = u.layer_enum();
                e.entity_id = u.entity_id();
                e.creator_id = u.creator_id();
            }
        };
        if (raw_n >= 256 && WorkerPool::instance().workers() > 0) {
            WorkerPool::instance().parallel_for(raw_n, 64, fill_range);
        } else {
            fill_range(0, raw_n);
        }
    }

    /// True if the 7x7 cell neighborhood (+-12..16 world units) around `pos` contains at least
    /// 2 steerable entries (i.e. another steerable unit could trigger a tick==now collision).
    bool cell_crowded(const Vector3& pos) const {
        if (width <= 0 || height <= 0) return false;
        const i32 cx = std::clamp(static_cast<i32>(std::floor(pos.x)) >> 2, 0, width - 1);
        const i32 cz = std::clamp(static_cast<i32>(std::floor(pos.z)) >> 2, 0, height - 1);
        const i32 x0 = std::max(0, cx - 3);
        const i32 x1 = std::min(width - 1, cx + 3);
        const i32 z0 = std::max(0, cz - 3);
        const i32 z1 = std::min(height - 1, cz + 3);
        u32 total = 0;
        const CellSpan* const cell_ptr = cells.data();
        for (i32 z = z0; z <= z1; ++z) {
            const u32 row = static_cast<u32>(z) << shift;
            for (i32 x = x0; x <= x1; ++x) {
                total += cell_ptr[(row + static_cast<u32>(x)) & last_index].count;
                if (total >= 2) return true;
            }
        }
        return false;
    }

    template <typename Visit>
    void for_each_meeting_sphere(const Vector3& c, f32 r, const OwnerIgnoreCtx& owner_ctx,
                                 Visit&& visit) const {
        const CollisionCells::Rect rect =
            CollisionCells::box_rect(c.x - r, c.z - r, c.x + r, c.z + r);
        const i32 x_count = std::min(static_cast<i32>(rect.w), width - static_cast<i32>(rect.x));
        const i32 z_count = std::min(height - static_cast<i32>(rect.z), static_cast<i32>(rect.h));
        if (x_count <= 0 || z_count <= 0) return;

        const f32 inner = r * 0.70700002f;
        const f32 r_slack = r + 1e-3f;
        const f32 r_slack_sq = r_slack * r_slack;
        const f32 in_slack = inner + 1e-3f;
        const f32 in_safe = inner - 1e-3f;
        const bool has_inner = r > 3.0f;

        constexpr u32 kSmallCap = 16;
        std::array<const Unit*, kSmallCap> small_seen{};
        u32 small_count = 0;
        MultiCellDedup* table = nullptr;
        const auto mark_new = [&](const Unit* u) -> bool {
            if (!table) {
                for (u32 k = 0; k < small_count; ++k) {
                    if (small_seen[k] == u) return false;
                }
                if (small_count < kSmallCap) {
                    small_seen[small_count++] = u;
                    return true;
                }
                thread_local MultiCellDedup tls_dedup;
                table = &tls_dedup;
                table->reset();
                for (u32 k = 0; k < small_count; ++k) table->insert(small_seen[k]);
            }
            return table->insert(u);
        };

        const auto emit = [&](const SteerEntry& e, u32 entry_idx) {
            // Live-check flags that an earlier army's weapon scripts on this tick could have
            // flipped without moving the unit in CollisionCells.
            const Unit& u = *e.unit;
            if (u.destroyed() || u.is_dying() || u.has_unit_state(UnitState::Attached) ||
                u.transport_id() || u.parent_entity_id()) {
                return;
            }
            visit(e, entry_idx);
        };

        const CellSpan* const cell_ptr = cells.data();
        const SteerEntry* const ent_ptr = entries.data();
        u32 row = static_cast<u32>(rect.x) + (static_cast<u32>(rect.z) << shift);
        for (i32 j = 0; j < z_count; ++j, row += static_cast<u32>(width)) {
            for (i32 i = 0; i < x_count; ++i) {
                const u32 index = (row + static_cast<u32>(i)) & last_index;
                const CellSpan sp = cell_ptr[index];
                if (sp.count == 0) continue;
                const SteerEntry* const end = ent_ptr + sp.begin + sp.count;
                for (const SteerEntry* ep = ent_ptr + sp.begin; ep < end; ++ep) {
                    const SteerEntry& e = *ep;
                    if ((!no_wrap || (e.flags & SteerEntry::kSingleCell) == 0) &&
                        !mark_new(e.unit)) {
                        continue;
                    }
                    if (ignored_entry(owner_ctx, e)) continue;
                    const u32 entry_idx = static_cast<u32>(ep - ent_ptr);
                    if ((e.flags & SteerEntry::kBox) != 0) {
                        if ((e.flags & SteerEntry::kReliableAabb) != 0) {
                            const f32 lim_x =
                                std::max(0.0f, std::max(e.aabb_lo_x - c.x, c.x - e.aabb_hi_x));
                            const f32 lim_y =
                                std::max(0.0f, std::max(e.aabb_lo_y - c.y, c.y - e.aabb_hi_y));
                            const f32 lim_z =
                                std::max(0.0f, std::max(e.aabb_lo_z - c.z, c.z - e.aabb_hi_z));
                            if (lim_x * lim_x + lim_y * lim_y + lim_z * lim_z > r_slack_sq &&
                                (!has_inner || lim_x > in_slack || lim_y > in_slack ||
                                 lim_z > in_slack)) {
                                continue;
                            }
                            if (has_inner && c.x - in_safe < e.aabb_hi_x &&
                                e.aabb_lo_x < c.x + in_safe && c.y - in_safe < e.aabb_hi_y &&
                                e.aabb_lo_y < c.y + in_safe && c.z - in_safe < e.aabb_hi_z &&
                                e.aabb_lo_z < c.z + in_safe) {
                                emit(e, entry_idx);
                                continue;
                            }
                        }
                        if (e.reach >= 0.0f) {
                            const f32 dx = e.px - c.x;
                            const f32 dy = e.py - c.y;
                            const f32 dz = e.pz - c.z;
                            const f32 lim = r + e.reach;
                            if (std::abs(dx) > lim || std::abs(dy) > lim || std::abs(dz) > lim)
                                continue;
                            const f32 d2_xz = dx * dx + dz * dz;
                            if (d2_xz > lim * lim) {
                                const f32 in_lim = inner + e.reach;
                                if (!has_inner || std::abs(dx) > in_lim || std::abs(dz) > in_lim ||
                                    std::abs(dy) > in_lim) {
                                    continue;
                                }
                            } else if (!has_inner && d2_xz + dy * dy > lim * lim) {
                                continue;
                            }
                            const f32 accept_r = r - e.reach;
                            if (accept_r > 0.0f && d2_xz + dy * dy <= accept_r * accept_r) {
                                emit(e, entry_idx);
                                continue;
                            }
                        }
                        const OrientedBox box = *collision_box(*e.unit);
                        Vector3 half{};
                        for (int ax = 0; ax < 3; ++ax) {
                            half.x += std::abs(box.axis[ax].x) * box.extent[ax];
                            half.y += std::abs(box.axis[ax].y) * box.extent[ax];
                            half.z += std::abs(box.axis[ax].z) * box.extent[ax];
                        }
                        const Vector3 lo{box.centre.x - half.x, box.centre.y - half.y,
                                         box.centre.z - half.z};
                        const Vector3 hi{box.centre.x + half.x, box.centre.y + half.y,
                                         box.centre.z + half.z};
                        const bool meets = box_sphere_overlap(box, c, r);
                        const bool in_inner = has_inner && !(c.x - inner > hi.x) &&
                                              !(lo.x > c.x + inner) && !(c.y - inner > hi.y) &&
                                              !(lo.y > c.y + inner) && !(c.z - inner > hi.z) &&
                                              !(lo.z > c.z + inner);
                        if (in_inner || meets) emit(e, entry_idx);
                    } else if ((e.flags & SteerEntry::kSphere) != 0) {
                        const CollisionShape& shape = e.unit->collision_shape();
                        const Vector3 at = collision_centre(*e.unit);
                        const Vector3 lo{at.x - shape.sx, at.y - shape.sx, at.z - shape.sx};
                        const Vector3 hi{at.x + shape.sx, at.y + shape.sx, at.z + shape.sx};
                        const f32 dx = at.x - c.x, dy = at.y - c.y, dz = at.z - c.z;
                        const bool meets =
                            dx * dx + dy * dy + dz * dz <= (r + shape.sx) * (r + shape.sx);
                        const bool in_inner = has_inner && !(c.x - inner > hi.x) &&
                                              !(lo.x > c.x + inner) && !(c.y - inner > hi.y) &&
                                              !(lo.y > c.y + inner) && !(c.z - inner > hi.z) &&
                                              !(lo.z > c.z + inner);
                        if (in_inner || meets) emit(e, entry_idx);
                    }
                }
            }
        }
    }
};

struct SteeringScratch {
    struct Entry {
        Unit* unit;
        UnitObb2D obb;
    };
    std::vector<Entry> preferred;
    std::vector<Entry> deferred;
};

struct PreSteerSlot {
    static constexpr u32 kDeferredBit = 0x80000000u;
    struct PrefPre {
        u32 entry_idx = 0;
        u32 spline_epoch = 0;
        FirstCollisionHit hit{};
    };
    struct DefPre {
        u32 entry_idx = 0;
        u32 steer_epoch = 0;
        bool mutated = false;
        Navigator::Collision col{};
    };
    Unit* owner = nullptr;
    u32 owner_unit_idx = 0;
    bool has_spline_plan = false;
    bool run_narrow = false;
    bool has_spline = false;
    bool carry_on = false;
    bool want_stop_cands = false;
    bool has_stop_cands = false;
    path::PathType type = path::PathType::Normal;
    Vector3 dest{};
    path::Spline spline{};
    bool has_cands = false;
    f32 radius = 0.0f;
    f32 stop_radius = 0.0f;
    size_t existing_nodes = 0;
    std::vector<u32> cands; ///< packed `entry_idx | (is_deferred ? kDeferredBit : 0)`
    std::vector<u32>
        stop_cands; ///< secondary nodes==0 gather when pushed unit stops & also replans
    // Parallel check_moho narrowphase results (validated per-candidate by
    // spline_epoch/steer_epoch, including +1 after-advance prediction for earlier same-army units).
    bool has_narrow = false;
    bool narrow_ready = false;
    bool narrow_owner_has_spline = false;
    u32 narrow_owner_spline_epoch = 0;
    u32 expected_owner_spline_epoch = 0;
    size_t narrow_owner_nodes = 0;
    std::vector<PrefPre> pref_pre;
    std::vector<DefPre> def_pre;
};

SteerGrid& tls_steer_grid() {
    thread_local SteerGrid grid;
    return grid;
}

const SteerGrid* ensure_steer_grid(SimState& sim, bool allow_build) {
    if (!sim.moho_pathing() || !sim.entity_registry().collision_cells().initialized()) {
        return nullptr;
    }
    SteerGrid& grid = tls_steer_grid();
    const auto& cc = sim.entity_registry().collision_cells();
    const u64 cur_sim_gen = SimState::sim_generation();
    const u64 cur_units_epoch = cc.units_epoch();
    const u64 cur_destroy_epoch = sim.entity_registry().destroy_epoch();
    const size_t cur_destroyed_count = sim.entity_registry().destroyed_this_tick().size();
    if (grid.matches(&sim, cur_sim_gen, sim.tick_count(), cur_units_epoch, cur_destroy_epoch,
                     cur_destroyed_count)) {
        return &grid;
    }
    if (!allow_build) return nullptr;
    grid.build(cc, &sim, cur_sim_gen, sim.tick_count(), cur_units_epoch, cur_destroy_epoch,
               cur_destroyed_count);
    return &grid;
}

} // namespace

std::vector<Entity*> units_meeting_sphere(SimState& sim, const Vector3& c, f32 r) {
    std::vector<Entity*> out;
    for_each_unit_meeting_sphere(
        sim, c, r, [](const Entity&) { return true; }, [&](Entity& e) { out.push_back(&e); });
    return out;
}

namespace {

/// Moho's CheckCollisions on the units' splines: the units near `owner` it would
/// meet, predicted for whichever of the two yields (CollectCollisionCandidates: the
/// ones it steers round first, then those of its army that yield to it).
void check_moho(SimState& sim, Unit& owner, PreSteerSlot* pre = nullptr,
                const SteerGrid* grid = nullptr) {
    Navigator& nav = owner.navigator();
    nav.clear_collision();
    if (owner.layer() == "Sub") return;
    const i32 now = static_cast<i32>(sim.tick_count());
    const SplineView owner_path = spline_view(owner);
    const f32 top = owner.max_speed();
    const f32 a = owner.drive().max_accel;
    const f32 nodes = nav.has_spline() ? static_cast<f32>(nav.spline().nodes().size()) : 0.0f;
    const f32 radius =
        nodes * top * kTick + (a > 0 ? top * top / (a * 2.0f) : 0.0f) + larger_size(owner);
    const OwnerIgnoreCtx owner_ctx = OwnerIgnoreCtx::make(owner);
    const Vector3 owner_at0 = owner_path.empty() ? owner.position() : owner_path.at(0);
    const auto first_pos_of = [](const Unit& u) -> Vector3 {
        const SplineView sv = spline_view(u);
        return sv.empty() ? u.position() : sv.at(0);
    };
    thread_local SteeringScratch scratch;
    scratch.preferred.clear();
    scratch.deferred.clear();

    const std::vector<u32>* pre_cands = nullptr;
    bool use_primary_pre = false;
    if (grid && pre) {
        if (pre->has_cands && pre->radius == radius) {
            pre_cands = &pre->cands;
            use_primary_pre = true;
        } else if (pre->has_stop_cands && pre->stop_radius == radius) {
            pre_cands = &pre->stop_cands;
        }
    }
    if (use_primary_pre && pre->has_narrow && pre->narrow_ready &&
        pre->narrow_owner_has_spline == nav.has_spline() &&
        pre->narrow_owner_nodes == owner_path.size() &&
        pre->narrow_owner_spline_epoch == nav.spline_epoch()) {
        const SteerEntry* const ent_ptr = grid->entries.data();
        const UnitObb2D owner_obb = UnitObb2D::make(owner);
        Navigator::Collision best_col{};
        bool owner_has_col0 = false;
        f32 owner_held0 = 9999.0f;
        EntityId owner_col_other{};
        for (const auto& pp : pre->pref_pre) {
            const SteerEntry& e = ent_ptr[pp.entry_idx];
            Unit& c = *e.unit;
            const Navigator& cn = c.navigator();
            if (cn.spline_epoch() == pp.spline_epoch) {
                if (pp.hit.has_hit && (!best_col.other || pp.hit.tick <= best_col.tick)) {
                    const f32 held =
                        best_col.other ? distance_sq(pp.hit.owner_at, best_col.at) : 9999.0f;
                    if (held > pp.hit.dist_sq) {
                        best_col = {c.entity_id(), pp.hit.tick, pp.hit.at, 1};
                        if (best_col.tick == now) {
                            owner_has_col0 = true;
                            owner_col_other = best_col.other;
                            owner_held0 = distance_sq(owner_at0, best_col.at);
                        }
                    }
                }
                continue;
            }
            const bool has_sp = cn.has_spline();
            if (has_sp && cn.spline().type() == path::PathType::Sidestep) continue;
            if (!has_sp && (e.flags & SteerEntry::kCanFly) == 0) continue;
            if (owner_has_col0 && owner_col_other != c.entity_id()) {
                const Vector3 c_at0 = first_pos_of(c);
                if (!(owner_held0 > distance_sq(owner_at0, c_at0))) continue;
            }
            UnitObb2D obb = e.obb;
            obb.per = has_sp ? kTick : kStep * kTick;
            predict_collision_readonly(owner, owner_obb, owner_path, c, obb, spline_view(c), now,
                                       best_col);
            if (best_col.other && best_col.tick == now) {
                owner_has_col0 = true;
                owner_col_other = best_col.other;
                owner_held0 = distance_sq(owner_at0, best_col.at);
            }
        }
        if (best_col.other) nav.set_collision(best_col);
        for (const auto& dp : pre->def_pre) {
            const SteerEntry& e = ent_ptr[dp.entry_idx];
            Unit& c = *e.unit;
            Navigator& cn = c.navigator();
            if (cn.steer_epoch() == dp.steer_epoch) {
                if (dp.mutated) {
                    if (!dp.col.other) cn.clear_collision();
                    else cn.set_collision(dp.col);
                }
                continue;
            }
            const bool has_sp = cn.has_spline();
            if (has_sp && cn.spline().type() == path::PathType::Sidestep) continue;
            if (cn.has_collision() && cn.collision().tick == now &&
                cn.collision().other != owner_ctx.owner_id) {
                const Vector3 c_at0 = first_pos_of(c);
                if (!(distance_sq(c_at0, cn.collision().at) > distance_sq(c_at0, owner_at0))) {
                    continue;
                }
            }
            UnitObb2D obb = e.obb;
            obb.per = has_sp ? kTick : kStep * kTick;
            predict_view(c, obb, spline_view(c), owner, owner_obb, owner_path, now);
        }
        return;
    }
    if (pre_cands) {
        const SteerEntry* const ent_ptr = grid->entries.data();
        for (const u32 packed : *pre_cands) {
            const SteerEntry& e = ent_ptr[packed & ~PreSteerSlot::kDeferredBit];
            const bool is_def = (packed & PreSteerSlot::kDeferredBit) != 0;
            Unit& c = *e.unit;
            const Navigator& cn = c.navigator();
            const bool has_sp = cn.has_spline();
            if (has_sp && cn.spline().type() == path::PathType::Sidestep) continue;
            if (is_def) {
                if (cn.has_collision() && cn.collision().tick == now &&
                    cn.collision().other != owner_ctx.owner_id) {
                    const Vector3 c_at0 = first_pos_of(c);
                    if (!(distance_sq(c_at0, cn.collision().at) > distance_sq(c_at0, owner_at0))) {
                        continue;
                    }
                }
                UnitObb2D obb = e.obb;
                obb.per = has_sp ? kTick : kStep * kTick;
                scratch.deferred.push_back({&c, obb});
            } else {
                if (!has_sp && (e.flags & SteerEntry::kCanFly) == 0) continue;
                UnitObb2D obb = e.obb;
                obb.per = has_sp ? kTick : kStep * kTick;
                scratch.preferred.push_back({&c, obb});
            }
        }
    } else if (grid) {
        const OwnerRankCtx owner_rank = OwnerRankCtx::make(owner);
        grid->for_each_meeting_sphere(
            owner.position(), radius, owner_ctx, [&](const SteerEntry& e, u32) {
                Unit& c = *e.unit;
                const Navigator& cn = c.navigator();
                const bool has_sp = cn.has_spline();
                if (has_sp && cn.spline().type() == path::PathType::Sidestep) return;
                if (e.army == owner_ctx.army && !outranks_entry(e, owner_rank)) {
                    if (cn.has_collision() && cn.collision().tick == now &&
                        cn.collision().other != owner_ctx.owner_id) {
                        const Vector3 c_at0 = first_pos_of(c);
                        if (!(distance_sq(c_at0, cn.collision().at) >
                              distance_sq(c_at0, owner_at0))) {
                            return;
                        }
                    }
                    UnitObb2D obb = e.obb;
                    obb.per = has_sp ? kTick : kStep * kTick;
                    scratch.deferred.push_back({&c, obb});
                    return;
                }
                if (!has_sp && (e.flags & SteerEntry::kCanFly) == 0) return;
                UnitObb2D obb = e.obb;
                obb.per = has_sp ? kTick : kStep * kTick;
                scratch.preferred.push_back({&c, obb});
            });
    } else {
        for_each_unit_meeting_sphere(
            sim, owner.position(), radius,
            [&](const Entity& e) {
                const auto& c = static_cast<const Unit&>(e);
                if (ignored_fast(owner_ctx, c)) return false;
                const Navigator& cn = c.navigator();
                return !(cn.has_spline() && cn.spline().type() == path::PathType::Sidestep);
            },
            [&](Entity& e) {
                auto& c = static_cast<Unit&>(e);
                if (c.army() == owner_ctx.army && !outranks(c, owner)) {
                    const Navigator& cn = c.navigator();
                    if (cn.has_collision() && cn.collision().tick == now &&
                        cn.collision().other != owner_ctx.owner_id) {
                        const Vector3 c_at0 = first_pos_of(c);
                        if (!(distance_sq(c_at0, cn.collision().at) >
                              distance_sq(c_at0, owner_at0))) {
                            return;
                        }
                    }
                    scratch.deferred.push_back({&c, UnitObb2D::make(c)});
                    return;
                }
                if (!c.navigator().has_spline() && !can_fly(c)) return;
                scratch.preferred.push_back({&c, UnitObb2D::make(c)});
            });
    }

    if (scratch.preferred.empty() && scratch.deferred.empty()) return;
    const UnitObb2D owner_obb = UnitObb2D::make(owner);
    {
        bool owner_has_col0 = false;
        f32 owner_held0 = 9999.0f;
        EntityId owner_col_other{};
        for (const auto& entry : scratch.preferred) {
            Unit* c = entry.unit;
            if (owner_has_col0 && owner_col_other != c->entity_id()) {
                const Vector3 c_at0 = first_pos_of(*c);
                if (!(owner_held0 > distance_sq(owner_at0, c_at0))) {
                    continue;
                }
            }
            predict_view(owner, owner_obb, owner_path, *c, entry.obb, spline_view(*c), now);
            if (nav.has_collision() && nav.collision().tick == now) {
                owner_has_col0 = true;
                owner_col_other = nav.collision().other;
                owner_held0 = distance_sq(owner_at0, nav.collision().at);
            }
        }
    }
    {
        for (const auto& entry : scratch.deferred) {
            Unit* c = entry.unit;
            predict_view(*c, entry.obb, spline_view(*c), owner, owner_obb, owner_path, now);
        }
    }
}

/// Moho's ResolvePossibleCollision (retail 0x0059DA00) at the tick of the meeting: no
/// threat (type 0), brake (4), or step aside (2), the other made to brake (5).
void resolve_moho(SimState& sim, Unit& owner) {
    Navigator& nav = owner.navigator();
    Navigator::Collision col = nav.collision();
    Entity* oe = sim.entity_registry().find(col.other);
    if (!oe || oe->destroyed() || !oe->is_unit()) return;
    auto& other = static_cast<Unit&>(*oe);
    const Vector3 owner_live = owner.position();
    const Vector3 other_live = other.position();
    const Vector3 owner_vel = owner.velocity();
    const Vector3 other_vel = other.velocity();
    const auto set = [&](u8 type, Vector3 avoid) {
        col.type = type;
        nav.set_collision(col);
        nav.set_avoid_target(avoid);
    };
    // A flier the engine leaves be; the owner's meeting is over.
    if (can_fly(other)) {
        set(0, owner.position());
        return;
    }
    const Vector3 owner_at = probe_at(owner);
    const Vector3 other_at = probe_at(other);
    steer_log(sim, owner, "resolve");
    // Velocities a tick apart in Moho's units: 1e-6 a tick squared is 1e-4 a second.
    const Vector3 dv = minus(other_vel, owner_vel);
    const bool threat = dot(other_vel, other_vel) > 0 &&
                        will_collide(owner, owner_at, owner_vel, other, other_at, other_vel,
                                     same_formation_layer(owner, other)) &&
                        dot(dv, dv) > 1e-4f && dot(minus(other_live, owner_live), dv) < 0;
    if (!threat) {
        set(0, owner.position());
        return;
    }
    const f32 apart = larger_size(owner) + larger_size(other) + 0.5f;
    const bool formation = same_formation_layer(owner, other);
    const Vector3 to_owner = minus(owner_live, other_live);
    const Vector3 away = normalized_or_zero(to_owner);
    const Vector3 heading = normalized_or_zero(other_vel);
    // Not within the cone, one ahead going its way among them, it brakes: retail's
    // overtaking is its path navigator's, which moves the target cell aside before.
    if (!(dot(away, heading) > kCone)) {
        steer_log(sim, owner, "hold");
        set(4, owner.position());
        return;
    }
    steer_log(sim, owner, "sidestep");
    // The other brakes (MarkSecondarySteeringForRepath).
    if (!formation) {
        const bool marks = other.is_naval()
                               ? owner.is_naval()
                               : !ignores_structures(other) || ignores_structures(owner);
        if (marks) {
            Navigator& on = other.navigator();
            Navigator::Collision oc = on.collision();
            oc.type = 5;
            on.set_collision(oc);
            on.set_avoid_target(other.position());
            on.set_held_for(owner.entity_id());
        }
    }
    Vector3 base = owner_at;
    Vector3 dir;
    if (dot(owner_vel, owner_vel) > 0 && dot(away, forward_moho(owner.orientation())) < 0) {
        const Vector3 own = normalized_or_zero(owner_vel);
        const Quaternion& q = other.orientation();
        Vector3 side{1.0f - ((q.z * q.z) + (q.y * q.y)) * 2.0f, ((q.w * q.z) + (q.y * q.x)) * 2.0f,
                     ((q.z * q.x) - (q.w * q.y)) * 2.0f};
        if (!(dot(side, away) > 0)) {
            side = {-side.x, -side.y, -side.z};
        }
        const f32 ways = dot(own, heading);
        if (ways > kCone) {
            dir = normalized_or_zero({away.x + side.x, away.y + side.y, away.z + side.z});
        } else if (-kCone > ways) {
            dir = side;
            base = other_live;
        } else {
            dir = normalized_or_zero({own.x + away.x, own.y + away.y, own.z + away.z});
        }
    } else {
        const f32 cross = to_owner.z * heading.x - heading.z * to_owner.x;
        const f32 turn = (formation ? kPi * 0.25f : kPi * 0.5f) * (cross > 0 ? -1.0f : 1.0f);
        const f32 c = osc::dmath::cos(turn), s = osc::dmath::sin(turn);
        dir = {heading.x * c + heading.z * s, heading.y, -heading.x * s + heading.z * c};
    }
    const Vector3 avoid{base.x + dir.x * apart, base.y + dir.y * apart, base.z + dir.z * apart};
    // Only where it fits; the point kept is the one aimed at, not where the fit found room.
    Vector3 fits = avoid;
    if (!place(sim, owner, fits)) return;
    set(2, avoid);
}

} // namespace

std::optional<u64> unit_cell_order_key(const EntityRegistry& registry, const Entity& e) {
    return registry.unit_cell_order_key(e.entity_id());
}

/// Moho's unit half of CUnitMotion::ProcessSurfaceCollisionFromLastMove and
/// Sim::DoCollisionsFor (FAF 0x00597CD0), read-only: the units `owner`'s box overlaps, in
/// any_unit_collider's order, up to the first on its own order (which pushes none of them).
bool compute_unit_collision_hits(const SimState& sim, const Unit& owner, bool allow_cells_fast_path,
                                 UnitCollisionHits& out) {
    out.clear();
    if (!owner.has_motion() || owner.is_air_unit() || owner.layer_enum() == UnitLayer::Sub ||
        owner.is_dying() || owner.is_being_built() || owner.parent_entity_id() || can_fly(owner) ||
        owner.pushed() || owner.is_naval() || owner.destroyed()) {
        return false;
    }
    const Vector3& ov = owner.motion_velocity();
    if (!(ov.x * ov.x + ov.y * ov.y + ov.z * ov.z > 0.000001f) && !owner.surface_collision())
        return false;
    const OrientedBox box =
        oriented_box(owner.position(), owner.orientation(),
                     {owner.size_x() * 0.5f, owner.size_y(), owner.size_z() * 0.5f});
    f32 reach_x = 0;
    f32 reach_y = 0;
    f32 reach_z = 0;
    for (size_t i = 0; i < 3; ++i) {
        reach_x += std::abs(box.axis[i].x) * box.extent[i];
        reach_y += std::abs(box.axis[i].y) * box.extent[i];
        reach_z += std::abs(box.axis[i].z) * box.extent[i];
    }
    const OwnerIgnoreCtx owner_ctx = OwnerIgnoreCtx::make(owner);
    const u32 owner_order =
        owner.command_queue().empty() ? 0 : owner.command_queue().front().command_id;
    const u64 owner_fl = attacking(owner) ? 0 : formation_layer(owner);

    const f32 lo_x = box.centre.x - reach_x;
    const f32 lo_y = box.centre.y - reach_y;
    const f32 lo_z = box.centre.z - reach_z;
    const f32 hi_x = box.centre.x + reach_x;
    const f32 hi_y = box.centre.y + reach_y;
    const f32 hi_z = box.centre.z + reach_z;

    // The test any_unit_collider's visit makes of a unit: its depth into the owner's box when
    // it counts as a hit (0 when not), and whether it is on the owner's order.
    const auto contact_of = [&](const Entity& e, bool& same_order) -> f32 {
        same_order = false;
        if (&e == &owner || e.destroyed()) return 0.0f;
        if (e.collision_shape().type != CollisionShapeType::BOX) return 0.0f;
        const auto& c = static_cast<const Unit&>(e);
        if (ignored_fast(owner_ctx, c) || c.is_air_unit()) return 0.0f;
        // Two on one order work together: none of them pushes.
        same_order = owner_order != 0 && !c.command_queue().empty() &&
                     c.command_queue().front().command_id == owner_order;
        if (!same_order) {
            if (!c.is_mobile()) return 0.0f;
            if (owner_fl != 0 && c.army() == owner_ctx.army && !attacking(c) &&
                formation_layer(c) == owner_fl) {
                return 0.0f;
            }
        }
        Vector3 c_lo, c_hi;
        if (e.has_reliable_world_aabb_y() && e.cached_world_aabb(c_lo, c_hi)) {
            if (c_hi.x < lo_x - 1e-4f || c_lo.x > hi_x + 1e-4f || c_hi.y < lo_y - 1e-4f ||
                c_lo.y > hi_y + 1e-4f || c_hi.z < lo_z - 1e-4f || c_lo.z > hi_z + 1e-4f) {
                return 0.0f;
            }
        }
        const auto shape = collision_box(e);
        if (!shape) return 0.0f; // shortcut: a sphere's contact is left out
        const auto contact = box_contact(*shape, box);
        if (!contact || contact->depth < 0.001f) return 0.0f;
        return contact->depth;
    };
    const auto add = [&](const Entity& e, f32 depth) {
        out.add({const_cast<Unit*>(static_cast<const Unit*>(&e)), depth});
    };

    const auto visit_fallback = [&](const Entity& e) {
        bool same_order = false;
        const f32 depth = contact_of(e, same_order);
        if (depth == 0.0f) return false;
        // Short-circuits before later hits while keeping every earlier one.
        if (same_order) return true;
        add(e, depth);
        return false;
    };

    // Bit-exact 4x4 CollisionCells fast path:
    // - Guarded by interior map bounds + !has_unindexed_units() + exact COLLIDER_REACH envelope
    //   (matching unit_blocking.cpp's any_unit_touching and EntityRegistry::any_unit_collider).
    // - Every unit any_unit_collider's walk could hit has a box over the owner's, so the cells
    //   hold it; each is tested as that walk tests it, once for its unit_cells_ visit (within
    //   may_reach) and once for its large_colliders_ visit (a large collider within its reach).
    // - The hits then go in the walk's order: unit_cells_ by unit_cell_order_key, then the
    //   large colliders by id (the std::set's order), with no dedup (a large collider can be
    //   met twice, as there), cut at the first on the owner's order.
    // - 0 hits, or a single plain one, need no order; otherwise without a key (or with a cell
    //   hit the walk would not reach) it takes any_unit_collider itself.
    struct FastHit {
        const Entity* e = nullptr;
        f32 depth = 0.0f;
        bool same_order = false;
        bool in_cells = false; ///< met in the unit_cells_ walk
        bool in_large = false; ///< met again in the large_colliders_ tail
        u64 key = 0;
    };
    thread_local std::vector<FastHit> fast_hits;
    fast_hits.clear();
    bool ran_fast = false;
    bool need_fallback = !allow_cells_fast_path;
    const CollisionCells& cells = sim.entity_registry().collision_cells();
    if (!need_fallback && cells.initialized() && !cells.has_unindexed_units() &&
        std::isfinite(lo_x) && std::isfinite(lo_z) && std::isfinite(hi_x) && std::isfinite(hi_z)) {
        const f32 world_w = static_cast<f32>(cells.width() << 2);
        const f32 world_h = static_cast<f32>(cells.height() << 2);
        if (lo_x > 0.0f && lo_z > 0.0f && hi_x < world_w && hi_z < world_h) {
            const i32 min_cx = std::max(0, (static_cast<i32>(std::floor(lo_x)) - 1) >> 2);
            const i32 min_cz = std::max(0, (static_cast<i32>(std::floor(lo_z)) - 1) >> 2);
            const i32 max_cx =
                std::min(cells.width(), (static_cast<i32>(std::ceil(hi_x)) + 4) >> 2);
            const i32 max_cz =
                std::min(cells.height(), (static_cast<i32>(std::ceil(hi_z)) + 4) >> 2);
            ran_fast = true;
            if (max_cx > min_cx && max_cz > min_cz) {
                const CollisionCells::Rect rect{
                    static_cast<u16>(min_cx),
                    static_cast<u16>(min_cz),
                    static_cast<u16>(max_cx - min_cx),
                    static_cast<u16>(max_cz - min_cz),
                };
                const auto near = [&](const Entity& e, f32 reach) {
                    const Vector3& p = e.position();
                    return p.x >= lo_x - reach && p.x <= hi_x + reach && p.z >= lo_z - reach &&
                           p.z <= hi_z + reach;
                };
                cells.for_each_in_rect(rect, true, false, false, [&](Entity& e) -> bool {
                    if (&e == &owner || e.destroyed() || !e.in_registry()) return false;
                    if (e.collision_shape().type != CollisionShapeType::BOX) return false;
                    const bool is_large = e.shape_reach() > EntityRegistry::COLLIDER_REACH;
                    // any_unit_collider's may_reach, for its unit_cells_ walk.
                    bool in_cells = near(e, EntityRegistry::COLLIDER_REACH);
                    if (in_cells) {
                        const Quaternion& q = e.orientation();
                        const f32 norm = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
                        const f32 reach = e.shape_reach() * 1.01f + 0.01f;
                        if (std::abs(norm - 1.0f) <= 1e-3f &&
                            reach < EntityRegistry::COLLIDER_REACH && !near(e, reach)) {
                            in_cells = false;
                        }
                    }
                    const bool in_large = is_large && near(e, e.shape_reach());
                    if (!in_cells && !in_large) return false;
                    bool same_order = false;
                    const f32 depth = contact_of(e, same_order);
                    if (depth == 0.0f) return false;
                    fast_hits.push_back({&e, depth, same_order, in_cells, in_large, 0});
                    return false;
                });
            }
        }
    }

    if (ran_fast && !need_fallback && !fast_hits.empty()) {
        const FastHit& first = fast_hits.front();
        if (fast_hits.size() == 1 && !first.same_order && first.in_cells && !first.in_large) {
            add(*first.e, first.depth);
        } else {
            // Order the cell hits as the unit_cells_ walk meets them.
            thread_local std::vector<FastHit> ordered;
            ordered.clear();
            const EntityRegistry& reg = sim.entity_registry();
            for (FastHit& h : fast_hits) {
                if (!h.in_cells) continue;
                const std::optional<u64> key = unit_cell_order_key(reg, *h.e);
                if (!key) {
                    need_fallback = true;
                    break;
                }
                h.key = *key;
                ordered.push_back(h);
            }
            if (!need_fallback) {
                std::sort(ordered.begin(), ordered.end(),
                          [](const FastHit& a, const FastHit& b) { return a.key < b.key; });
                const size_t cell_count = ordered.size();
                for (const FastHit& h : fast_hits) {
                    if (h.in_large) ordered.push_back(h);
                }
                std::sort(ordered.begin() + static_cast<std::ptrdiff_t>(cell_count), ordered.end(),
                          [](const FastHit& a, const FastHit& b) {
                              return a.e->entity_id() < b.e->entity_id();
                          });
                for (const FastHit& h : ordered) {
                    if (h.same_order) break;
                    add(*h.e, h.depth);
                }
            }
        }
    }

    if (!ran_fast || need_fallback) {
        out.clear();
        sim.entity_registry().any_unit_collider(lo_x, lo_z, hi_x, hi_z, visit_fallback);
    }
    return true;
}

void apply_unit_collision_hits(SimState& sim, Unit& owner, const UnitCollisionHits& hits) {
    using Hit = UnitCollisionHit;
    const auto& small_hits = hits.small;
    const size_t small_count = hits.small_count;
    const auto& extra_hits = hits.extra;
    if (small_count == 0) return;
    const Vector3& ov = owner.motion_velocity();
    const f32 owner_mass = owner.load_metric();
    const f32 speed = std::sqrt(ov.x * ov.x + ov.y * ov.y + ov.z * ov.z);
    const f32 approach = std::min(owner.max_speed() * 0.1f, speed);
    const f32 half_owner_size = larger_size(owner) * 0.5f;
    const auto allowed = [](const Unit& pushed, const Unit& against) {
        return pushed.footprint().flags == 0 ||
               (ignores_structures(pushed) && ignores_structures(against));
    };
    const auto apply_hit = [&](const Hit& hit) {
        Unit& c = *hit.unit;
        V2 dir{owner.last_position().x - c.position().x, owner.last_position().z - c.position().z};
        if (dir.x * dir.x + dir.z * dir.z < 0.000001f)
            dir = {sim.random().range(-1.0f, 1.0f), sim.random().range(-1.0f, 1.0f)};
        dir = normalized(dir);
        const f32 push = std::max(half_owner_size, hit.depth) + approach;
        const f32 their = owner_mass / (c.load_metric() + owner_mass);
        const f32 mine = 1.0f - their;
        if (mine > 0.1f && allowed(owner, c) && !owner.immobile())
            owner.add_impulse({dir.x * push * mine, 0, dir.z * push * mine},
                              owner.navigator().has_motion_node());
        if (their > 0.1f && allowed(c, owner) && !c.immobile())
            c.add_impulse({-dir.x * push * their, 0, -dir.z * push * their},
                          c.navigator().has_motion_node());
    };
    for (size_t i = 0; i < small_count; ++i) apply_hit(small_hits[i]);
    for (const Hit& hit : extra_hits) apply_hit(hit);
}

namespace {

/// Moho's unit half of CUnitMotion::ProcessSurfaceCollisionFromLastMove and
/// Sim::DoCollisionsFor (FAF 0x00597CD0): the units its box overlaps are pushed apart,
/// the push shared by their masses.
void collide_moho_units(SimState& sim, Unit& owner, bool allow_cells_fast_path) {
    thread_local UnitCollisionHits hits;
    if (!compute_unit_collision_hits(sim, owner, allow_cells_fast_path, hits)) return;
    apply_unit_collision_hits(sim, owner, hits);
}

void steer_stop_impl(SimState& sim, Unit& u, PreSteerSlot* pre = nullptr,
                     const SteerGrid* grid = nullptr) {
    Navigator& nav = u.navigator();
    if (nav.has_spline()) {
        const bool remaining = !nav.spline().empty();
        const bool match_pre = pre && pre->has_narrow && !pre->narrow_owner_has_spline &&
                               nav.spline_epoch() == pre->expected_owner_spline_epoch;
        nav.spline_stop();
        if (match_pre) {
            pre->narrow_owner_spline_epoch = nav.spline_epoch();
            pre->narrow_ready = true;
        }
        if (remaining) {
            check_moho(sim, u, pre, grid);
        }
    }
    u.stop_motion(nav.through_target());
}

/// ProcessSplineMovement's mPausedForStateTransition: held still, the steering stops and
/// does nothing more till let go. True while paused.
bool pause_steering(SimState& sim, Unit& u, path::PathType type, const SteerGrid* grid = nullptr) {
    Navigator& nav = u.navigator();
    const bool held = u.immobile() || u.is_stunned();
    if (!nav.steer_paused()) {
        if (held) {
            nav.set_steer_paused(true);
            steer_stop_impl(sim, u, nullptr, grid);
        }
        return held;
    }
    if (held) {
        return true;
    }
    if (const Vector3* dest = nav.steer_destination()) {
        nav.spline_generate(u, *dest, type, false);
        check_moho(sim, u, nullptr, grid);
    }
    nav.set_steer_paused(false);
    return false;
}

/// Moho's CAiSteeringImpl::Execute on a unit's spline, in its army's phase: the spline
/// made and checked, its meetings resolved, and the next node handed to its motion.
void steer_moho(SimState& sim, Unit& u, PreSteerSlot* pre = nullptr,
                const SteerGrid* grid = nullptr) {
    Navigator& nav = u.navigator();
    const i32 now = static_cast<i32>(sim.tick_count());
    const auto mode = [&] {
        return nav.through_target() ? path::PathType::TopSpeed : path::PathType::Normal;
    };
    const auto stop = [&] { steer_stop_impl(sim, u, pre, grid); };
    const auto generate = [&](const Vector3& target, path::PathType type, bool carry_on) {
        if (pre && pre->has_spline && pre->carry_on == carry_on && pre->type == type &&
            pre->dest.x == target.x && pre->dest.y == target.y && pre->dest.z == target.z) {
            nav.adopt_spline(std::move(pre->spline));
            pre->has_spline = false;
            if (pre->has_narrow && pre->narrow_owner_has_spline) {
                pre->narrow_owner_spline_epoch = nav.spline_epoch();
                pre->narrow_ready = true;
            }
        } else {
            nav.spline_generate(u, target, type, carry_on);
        }
    };
    // ProcessSplineMovement.
    const auto process = [&] {
        const Vector3* dest = nav.steer_destination();
        if (u.pushed()) {
            steer_log(sim, u, "pushed");
            // Pushed: off its spline till slower than a hundredth of its top speed a tick;
            // pushed off one, it asks its way afresh.
            if (nav.has_spline()) stop();
            const Vector3& v = u.motion_velocity();
            if (u.max_speed() * 0.01f > std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z)) {
                u.set_pushed(false);
                if (u.in_state_transition()) {
                    u.set_in_state_transition(false);
                    nav.moho_path().request_repath();
                    if (dest) {
                        generate(*dest, mode(), false);
                        check_moho(sim, u, pre, grid);
                    }
                }
            }
        } else if (nav.has_spline() && nav.spline().at_end()) {
            if (!dest || Navigator::unit_at(u, *dest)) {
                stop();
                return;
            }
            generate(*dest, mode(), true);
            check_moho(sim, u, pre, grid);
        }
        if (pause_steering(sim, u, mode(), grid)) {
            return;
        }
        const Navigator::Collision col = nav.collision();
        if (col.type == 5) {
            nav.spline_brake(u, 4);
        } else if (col.type == 1 && now >= col.tick) {
            resolve_moho(sim, u);
            const Navigator::Collision after = nav.collision();
            if (after.type == 0) {
                if (dest) {
                    if (!nav.has_spline() || nav.spline().empty()) {
                        generate(*dest, mode(), false);
                        u.set_motion_target(*dest);
                    }
                    check_moho(sim, u, pre, grid);
                }
            } else if (after.type == 2) {
                const Vector3 to = nav.avoid_target();
                u.set_motion_target(to);
                nav.spline_generate(u, to, path::PathType::Sidestep, false);
                nav.set_avoid_target({});
            } else if (after.type == 4) {
                nav.set_held_for(after.other);
                nav.spline_brake(u, 4);
            }
        }
        nav.advance_motion_node();
    };
    // DriveToNextWaypoint: on the spline it has, then afresh to a new waypoint.
    process();
    if (nav.take_waypoint_refresh()) {
        if (const Vector3* wp = nav.waypoint()) {
            nav.set_steer_destination(*wp);
            if (!Navigator::unit_at(u, *wp)) {
                u.set_motion_target(*wp);
                generate(*wp, mode(), false);
                check_moho(sim, u, pre, grid);
                process();
            }
        }
    }
}

/// Moho's ResolvePossibleCollision, at the tick of the meeting.
void resolve(SimState& sim, Unit& owner, i32 now, PathCache& cache) {
    Navigator& nav = owner.navigator();
    const Navigator::Collision col = nav.collision();
    nav.clear_collision();
    // Whatever it decides changes the paths ahead of the two.
    cache.erase(owner.entity_id());
    cache.erase(col.other);
    Entity* oe = sim.entity_registry().find(col.other);
    if (!oe || oe->destroyed() || !oe->is_unit()) {
        nav.set_next_check(now);
        return;
    }
    auto& other = static_cast<Unit&>(*oe);
    // A flier (on the ground) Moho stops; nothing else changes. The engine
    // doesn't stop it.
    if (can_fly(other)) return;
    steer_log(sim, owner, "resolve");
    const V2 owner_at{owner.position().x, owner.position().z};
    const V2 other_at{other.position().x, other.position().z};
    const V2 owner_vel{owner.velocity().x, owner.velocity().z};
    const V2 other_vel{other.velocity().x, other.velocity().z};
    // Not moving, not on course to meet, or not closing: nothing to do.
    const V2 rel_vel{owner_vel.x - other_vel.x, owner_vel.z - other_vel.z};
    const bool closing =
        !zero(other_vel) && !zero(rel_vel) &&
        will_collide(owner, owner.position(), owner.velocity(), other, other.position(),
                     other.velocity(), same_formation_layer(owner, other)) &&
        dot({owner_at.x - other_at.x, owner_at.z - other_at.z}, rel_vel) < 0;
    if (!closing) {
        nav.set_next_check(now);
        return;
    }
    const V2 to_other = normalized({other_at.x - owner_at.x, other_at.z - owner_at.z});
    const V2 from_other{-to_other.x, -to_other.z};
    V2 heading = normalized(other_vel);
    if (zero(heading)) heading = forward(other);
    // Moho's cone (retail 0x0059DA00): it is within the other's forward cone,
    // the other coming at it. faf-re's decompile reads it the other way round.
    const bool coming = dot(from_other, heading) > kCone;
    // shortcut: retail overtakes by its path navigator moving the target aside, which the engine
    // lacks; until it does, one ahead going its way is stepped round here.
    const bool overtaking = dot(from_other, heading) < -kCone;
    // Crossing: it stops and lets the other pass. When the other yields to
    // it too (two of other armies, or a tie in rank, where Moho's timing
    // tells them apart), the one that wins goes first: two yielding to each
    // other would stop for ever.
    steer_log(sim, owner, coming ? "sidestep" : "hold");
    if (!coming && !overtaking) {
        const Navigator& on = other.navigator();
        const bool other_yields =
            on.held_for() == owner.entity_id() || on.collision().other == owner.entity_id();
        if (other_yields && wins(owner, other)) {
            nav.set_next_check(now + kStep);
            return;
        }
        nav.hold(kHoldTicks, other.entity_id());
        return;
    }
    // Coming at it (or ahead going its way): it steps aside, and the other
    // stops (unless both are in one formation, or only the other is naval).
    const bool formation = same_formation(owner, other);
    if (!formation && (!other.is_naval() || owner.is_naval()))
        other.navigator().hold(kHoldTicks, owner.entity_id());
    const f32 apart = larger_size(owner) + larger_size(other) + 0.5f;
    if (coming) {
        // Retail's step aside (0x0059DA00): driving at the other, it makes for
        // a point off the other's side it is on (meeting head-on, beside the
        // other itself), else it turns from the other's way, a right angle
        // (half that in a formation).
        V2 from = owner_at;
        V2 dir;
        if (!zero(owner_vel) && dot(from_other, forward(owner)) < 0) {
            const V2 own = normalized(owner_vel);
            const V2 of = forward(other);
            V2 side{of.z, -of.x};
            if (dot(side, from_other) <= 0) side = {-side.x, -side.z};
            const f32 ways = dot(own, heading);
            if (ways > kCone) {
                dir = normalized({from_other.x + side.x, from_other.z + side.z});
            } else if (ways < -kCone) {
                dir = side;
                from = other_at;
            } else {
                dir = normalized({own.x + from_other.x, own.z + from_other.z});
            }
        } else {
            const f32 cross =
                (owner_at.z - other_at.z) * heading.x - heading.z * (owner_at.x - other_at.x);
            const f32 turn = (formation ? kPi * 0.25f : kPi * 0.5f) * (cross > 0 ? -1.0f : 1.0f);
            const f32 c = osc::dmath::cos(turn), s = osc::dmath::sin(turn);
            dir = {heading.x * c + heading.z * s, -heading.x * s + heading.z * c};
        }
        Vector3 point{from.x + dir.x * apart, owner.position().y, from.z + dir.z * apart};
        // No place it fits near there: Moho leaves it on its way.
        if (zero(dir) || !place(sim, owner, point)) {
            nav.set_next_check(now);
            return;
        }
        nav.sidestep(point);
        return;
    }
    V2 own_heading = moving(owner) && !zero(owner_vel) ? normalized(owner_vel) : forward(owner);
    if (zero(own_heading)) own_heading = forward(owner);
    V2 base = heading;
    if (!zero(owner_vel) && dot(own_heading, heading) > kCone)
        base = normalized({heading.x + own_heading.x, heading.z + own_heading.z});
    if (zero(base)) base = heading;
    V2 lateral = normalized({-base.z, base.x});
    if (zero(lateral)) lateral = normalized({-to_other.z, to_other.x});
    const f32 cross = to_other.x * base.z - to_other.z * base.x;
    if (cross > 0) lateral = {-lateral.x, -lateral.z};
    if (formation) lateral = {-lateral.x, -lateral.z};
    V2 away = normalized({base.x + lateral.x, base.z + lateral.z});
    if (zero(away)) away = {-to_other.x, -to_other.z};
    Vector3 point{owner_at.x + away.x * apart, owner.position().y, owner_at.z + away.z * apart};
    // Somewhere it can drive, or it stops instead.
    if (const auto* grid = sim.pathfinding_grid()) {
        u32 gx = 0, gz = 0;
        grid->world_to_grid(point.x, point.z, gx, gz);
        if (!grid->is_passable_for(gx, gz, owner.layer(), owner.naval_draft(),
                                   owner.is_amphibious() || owner.is_hover())) {
            nav.hold(kHoldTicks, other.entity_id());
            return;
        }
    }
    point = sim.clamp_to_playable(point, owner.army());
    nav.sidestep(point);
}

} // namespace

u64 formation_layer(const Unit& u) {
    const auto& q = u.command_queue();
    if (q.empty()) return 0;
    const UnitCommand& head = q.front();
    // (Moho's GuardBusy, a guard off fighting for its unit: here its head
    // order is the fight, so it isn't in the guard formation.)
    static const CategoryName kEngineer{"ENGINEER"};
    constexpr u32 kKindShift = 32 + EntityId::kGenerationBits;
    if (head.type == CommandType::Guard && head.target_id && !u.has_category(kEngineer)) {
        return (u64{1} << kKindShift) | head.target_id.key();
    }
    if (head.formed) {
        return (u64{2} << kKindShift) | head.command_id;
    }
    return 0;
}

bool same_formation_layer(const Unit& a, const Unit& b) {
    return !attacking(a) && !attacking(b) && same_formation(a, b);
}

bool outranks(const Unit& a, const Unit& b) {
    if (a.immobile() || a.has_unit_state(UnitState::Upgrading)) return true;
    if (b.immobile() || b.has_unit_state(UnitState::Upgrading)) return false;
    if (a.is_naval() != b.is_naval()) return a.is_naval();
    // One that paths through structures goes first.
    const bool a_ignores = (a.footprint().flags & blueprints::kFootprintIgnoreStructures) != 0;
    const bool b_ignores = (b.footprint().flags & blueprints::kFootprintIgnoreStructures) != 0;
    if (a_ignores != b_ignores) return a_ignores;
    const bool a_grounded_flier = can_fly(a) && !a.is_air_unit();
    const bool b_grounded_flier = can_fly(b) && !b.is_air_unit();
    if (a_grounded_flier) return true;
    if (b_grounded_flier) return false;
    if (awaited_transport(a) && !awaited_transport(b)) {
        return true;
    }
    if (guarded(a) == b.entity_id()) return false;
    if (guarded(b) == a.entity_id()) return true;
    if (moving(a) != moving(b)) return !moving(a);
    if (footprint(a) != footprint(b)) return footprint(a) > footprint(b);
    if (const Unit* line = more_in_line(b, a)) return line == &a;
    return a.entity_id() < b.entity_id();
}

namespace {

void steer_one_unit(SimState& sim, Unit& u, i32 now, PathCache& cache, PreSteerSlot* pre = nullptr,
                    const SteerGrid* grid = nullptr) {
    Navigator& nav = u.navigator();
    if (sim.moho_pathing() && (nav.moho_active() || nav.has_spline())) {
        if (steers_moho(u)) {
            steer_moho(sim, u, pre, grid);
        }
        return;
    }
    // Moho's steering ticks every unit, a still one too (CAiSteeringImpl::OnTick): one
    // pushed settles once slower than a hundredth of its top speed a tick
    // (ProcessSplineMovement), and meets what it runs into again.
    const bool pushed = sim.moho_pathing() && steers(u) && u.pushed();
    if (pushed) {
        const Vector3& v = u.motion_velocity();
        if (u.max_speed() * 0.01f > std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z)) {
            u.set_pushed(false);
            u.set_in_state_transition(false);
        }
    }
    if (sim.moho_pathing() && steers_moho(u)) {
        pause_steering(sim, u, path::PathType::Normal, grid);
    }
    if (pushed) {
        return;
    }
    if (!steers(u) || !nav.is_moving() || nav.holding() || nav.sidestepping()) return;
    if (nav.has_collision() && now >= nav.collision().tick) resolve(sim, u, now, cache);
    else if (now >= nav.next_check()) check(sim, u, now, cache);
}

} // namespace

void steer_units(SimState& sim, std::span<Unit* const> units) {
    const i32 now = static_cast<i32>(sim.tick_count());
    PathCache cache;

    // Flat per-army read-only steering grid + parallel broadphase/spline/narrowphase pre-pass:
    // builds a compact contiguous cache of steerable units in exact Moho CollisionCells LIFO
    // order (precomputing forward(), UnitObb2D, world AABB, reach, and rank flags once) so
    // check_moho never chases scattered 2 KB Units or recomputes atan2/sin/cos per neighbor.
    thread_local std::vector<PreSteerSlot> pre_slots;
    thread_local std::vector<i32> unit_to_slot;
    const SteerGrid* grid_ptr = nullptr;
    bool use_pre = false;
    if (sim.moho_pathing() && sim.entity_registry().collision_cells().initialized()) {
        grid_ptr = ensure_steer_grid(sim, false);
        if (!grid_ptr && units.size() >= 64) {
            size_t moho_count = 0;
            for (Unit* u : units) {
                if (!u || !u->in_registry() || u->destroyed()) continue;
                const Navigator& nav = u->navigator();
                if ((nav.moho_active() || nav.has_spline()) && steers_moho(*u)) ++moho_count;
            }
            if (moho_count >= 128) {
                grid_ptr = ensure_steer_grid(sim, true);
            }
        }
        if (grid_ptr && units.size() >= 16 && WorkerPool::instance().workers() > 0) {
            unit_to_slot.assign(units.size(), -1);
            size_t job_count = 0;
            for (size_t i = 0; i < units.size(); ++i) {
                Unit* u = units[i];
                if (!u || !u->in_registry() || u->destroyed()) continue;
                const Navigator& nav = u->navigator();
                if (!(nav.moho_active() || nav.has_spline()) || !steers_moho(*u)) continue;
                const path::PathType mode =
                    nav.through_target() ? path::PathType::TopSpeed : path::PathType::Normal;
                const Vector3* dest = nav.steer_destination();
                bool need_job = false;
                bool has_spline_plan = false;
                bool carry_on = false;
                bool want_stop_cands = false;
                Vector3 plan_dest{};
                size_t existing_nodes = 0;

                const bool wp_refresh = nav.waypoint_refresh() && nav.waypoint() &&
                                        !Navigator::unit_at(*u, *nav.waypoint());
                if (u->pushed()) {
                    const Vector3& v = u->motion_velocity();
                    const bool settling =
                        (u->max_speed() * 0.01f > std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z)) &&
                        u->in_state_transition() && dest != nullptr;
                    const bool will_stop = nav.has_spline() && !nav.spline().empty();
                    if (settling) {
                        need_job = true;
                        has_spline_plan = true;
                        carry_on = false;
                        plan_dest = *dest;
                        want_stop_cands = will_stop;
                    } else if (wp_refresh) {
                        need_job = true;
                        has_spline_plan = true;
                        carry_on = false;
                        plan_dest = *nav.waypoint();
                        want_stop_cands = will_stop;
                    } else if (will_stop) {
                        need_job = true;
                        has_spline_plan = false;
                        existing_nodes = 0; // matches steer_stop_impl() after nav.spline_stop()
                    }
                } else if (nav.has_spline() && nav.spline().at_end()) {
                    if (dest && !Navigator::unit_at(*u, *dest)) {
                        need_job = true;
                        has_spline_plan = true;
                        carry_on = true;
                        plan_dest = *dest;
                    } else if (wp_refresh) {
                        need_job = true;
                        has_spline_plan = true;
                        carry_on = false;
                        plan_dest = *nav.waypoint();
                        want_stop_cands = !nav.spline().empty();
                    } else if (!nav.spline().empty()) {
                        need_job = true;
                        has_spline_plan = false;
                        existing_nodes = 0;
                    }
                } else if (wp_refresh) {
                    need_job = true;
                    has_spline_plan = true;
                    carry_on = false;
                    plan_dest = *nav.waypoint();
                } else if (nav.collision().type == 1 && now >= nav.collision().tick) {
                    if (nav.has_spline() && !nav.spline().empty()) {
                        need_job = true;
                        has_spline_plan = false;
                        existing_nodes = nav.spline().nodes().size();
                    } else if (dest) {
                        need_job = true;
                        has_spline_plan = true;
                        carry_on = false;
                        plan_dest = *dest;
                    }
                } else if (nav.has_spline() && !nav.spline().empty() &&
                           grid_ptr->cell_crowded(u->position())) {
                    // Crowded spline unit may receive a tick==now collision from an earlier
                    // unit during this army's pass; pre-gather its candidates in parallel.
                    need_job = true;
                    has_spline_plan = false;
                    existing_nodes = nav.spline().nodes().size();
                }
                if (!need_job) continue;

                if (job_count >= pre_slots.size()) pre_slots.emplace_back();
                PreSteerSlot& s = pre_slots[job_count];
                s.owner = u;
                s.owner_unit_idx = static_cast<u32>(i);
                s.has_spline_plan = has_spline_plan;
                s.run_narrow =
                    has_spline_plan || (nav.collision().type == 1 && now >= nav.collision().tick);
                s.has_spline = false;
                s.carry_on = carry_on;
                s.want_stop_cands = want_stop_cands;
                s.has_stop_cands = false;
                s.type = mode;
                s.dest = plan_dest;
                s.has_cands = false;
                s.radius = 0.0f;
                s.stop_radius = 0.0f;
                s.existing_nodes = existing_nodes;
                s.cands.clear();
                s.stop_cands.clear();
                s.has_narrow = false;
                s.narrow_ready = false;
                s.pref_pre.clear();
                s.def_pre.clear();
                unit_to_slot[i] = static_cast<i32>(job_count);
                ++job_count;
            }
            if (job_count >= 16) {
                PROFILE_ZONE("Steer::par_prepass");
                use_pre = true;
                if (const map::Terrain* t = sim.terrain()) {
                    (void)t->cell_caps_lut();
                }
                // Dense lookup from unit Moho serial (`moho() & 0xFFFFFu`) to position in `units`
                // so parallel narrowphase can predict the +1 advance_motion_node() shift of
                // earlier same-army neighbors (whose spline_epoch/steer_epoch will bump by +1).
                thread_local std::vector<i32> ent_order;
                u32 max_idx = 0;
                for (Unit* u : units) {
                    if (u && u->in_registry() && !u->destroyed()) {
                        max_idx = std::max(max_idx, u->entity_id().moho() & 0xFFFFFu);
                    }
                }
                if (ent_order.size() <= max_idx) {
                    ent_order.resize(static_cast<size_t>(max_idx) + 1, -1);
                }
                for (size_t i = 0; i < units.size(); ++i) {
                    Unit* u = units[i];
                    if (u && u->in_registry() && !u->destroyed()) {
                        ent_order[u->entity_id().moho() & 0xFFFFFu] = static_cast<i32>(i);
                    }
                }
                Unit* const* const units_ptr = units.data();
                const i32* const ent_order_ptr = ent_order.data();
                const size_t ent_order_n = ent_order.size();
                const i32* const unit_to_slot_ptr = unit_to_slot.data();
                PreSteerSlot* const slots_ptr = pre_slots.data();
                const SteerGrid* const g_ptr = grid_ptr;
                WorkerPool::instance().parallel_for(job_count, 8, [&](size_t lo, size_t hi) {
                    for (size_t k = lo; k < hi; ++k) {
                        PreSteerSlot& s = slots_ptr[k];
                        Unit& owner = *s.owner;
                        size_t nodes_n = s.existing_nodes;
                        if (s.has_spline_plan) {
                            s.spline = owner.navigator().compute_spline_readonly(
                                owner, s.dest, s.type, s.carry_on);
                            s.has_spline = true;
                            nodes_n = s.spline.nodes().size();
                        }
                        if (owner.layer() == "Sub") continue;
                        const f32 top = owner.max_speed();
                        const f32 a = owner.drive().max_accel;
                        const f32 base_r =
                            (a > 0 ? top * top / (a * 2.0f) : 0.0f) + larger_size(owner);
                        const f32 radius = static_cast<f32>(nodes_n) * top * kTick + base_r;
                        s.radius = radius;
                        const OwnerIgnoreCtx owner_ctx = OwnerIgnoreCtx::make(owner);
                        const OwnerRankCtx owner_rank = OwnerRankCtx::make(owner);
                        g_ptr->for_each_meeting_sphere(
                            owner.position(), radius, owner_ctx,
                            [&](const SteerEntry& e, u32 entry_idx) {
                                const bool is_def =
                                    (e.army == owner_ctx.army && !outranks_entry(e, owner_rank));
                                s.cands.push_back(entry_idx |
                                                  (is_def ? PreSteerSlot::kDeferredBit : 0u));
                            });
                        s.has_cands = true;
                        // Speculatively evaluate check_moho's narrowphase in parallel only for
                        // units scheduled to run check_moho (spline plans or due resolutions);
                        // serial commit validates each candidate independently via epoch (+1 for
                        // earlier same-army neighbors expected to call advance_motion_node()).
                        if (s.run_narrow && !s.cands.empty()) {
                            const bool will_have_spline = s.has_spline || s.existing_nodes > 0;
                            SplineView owner_view{};
                            if (s.has_spline) {
                                const auto& nds = s.spline.nodes();
                                owner_view = {nds.data(), nds.size()};
                            } else if (s.existing_nodes > 0) {
                                owner_view = spline_view(owner);
                            }
                            UnitObb2D owner_obb = UnitObb2D::make(owner);
                            owner_obb.per = will_have_spline ? kTick : kStep * kTick;
                            const Vector3 owner_at0 =
                                owner_view.empty() ? owner.position() : owner_view.at(0);
                            const SteerEntry* const ent_ptr = g_ptr->entries.data();
                            for (const u32 packed : s.cands) {
                                const u32 eidx = packed & ~PreSteerSlot::kDeferredBit;
                                const bool is_def = (packed & PreSteerSlot::kDeferredBit) != 0;
                                const SteerEntry& e = ent_ptr[eidx];
                                const Unit& c = *e.unit;
                                const Navigator& cn = c.navigator();
                                const bool has_sp = cn.has_spline();
                                const u32 c_ent_idx = e.entity_id.moho() & 0xFFFFFu;
                                const i32 raw_ord =
                                    (e.army == owner_ctx.army && c_ent_idx < ent_order_n)
                                        ? ent_order_ptr[c_ent_idx]
                                        : -1;
                                const i32 c_ord =
                                    (raw_ord >= 0 && units_ptr[raw_ord] == e.unit) ? raw_ord : -1;
                                const bool expect_adv =
                                    c_ord >= 0 && static_cast<u32>(c_ord) < s.owner_unit_idx &&
                                    has_sp && !cn.spline().at_end() && !c.pushed() &&
                                    (unit_to_slot_ptr[c_ord] < 0 ||
                                     !slots_ptr[unit_to_slot_ptr[c_ord]].has_spline_plan);
                                SplineView cv = spline_view(c);
                                if (expect_adv && cv.count > 0) {
                                    cv = {cv.data + 1, cv.count - 1};
                                }
                                if (!is_def) {
                                    const u32 exp_epoch =
                                        cn.spline_epoch() + (expect_adv ? 1u : 0u);
                                    FirstCollisionHit hit{};
                                    if (!(has_sp &&
                                          cn.spline().type() == path::PathType::Sidestep) &&
                                        (has_sp || (e.flags & SteerEntry::kCanFly) != 0)) {
                                        UnitObb2D obb = e.obb;
                                        obb.per = has_sp ? kTick : kStep * kTick;
                                        hit = first_collision_readonly(owner, owner_obb, owner_view,
                                                                       c, obb, cv, now);
                                    }
                                    s.pref_pre.push_back({eidx, exp_epoch, hit});
                                } else {
                                    const u32 exp_epoch = cn.steer_epoch() + (expect_adv ? 1u : 0u);
                                    bool mutated = false;
                                    Navigator::Collision c_col = cn.collision();
                                    bool skip =
                                        has_sp && cn.spline().type() == path::PathType::Sidestep;
                                    if (!skip && cn.has_collision() && cn.collision().tick == now &&
                                        cn.collision().other != owner_ctx.owner_id) {
                                        const Vector3 c_at0 = cv.empty() ? c.position() : cv.at(0);
                                        if (!(distance_sq(c_at0, cn.collision().at) >
                                              distance_sq(c_at0, owner_at0))) {
                                            skip = true;
                                        }
                                    }
                                    if (!skip) {
                                        UnitObb2D obb = e.obb;
                                        obb.per = has_sp ? kTick : kStep * kTick;
                                        mutated = predict_collision_readonly(
                                            c, obb, cv, owner, owner_obb, owner_view, now, c_col);
                                    }
                                    s.def_pre.push_back({eidx, exp_epoch, mutated, c_col});
                                }
                            }
                            s.has_narrow = true;
                            s.narrow_ready = !s.has_spline && s.existing_nodes > 0;
                            s.narrow_owner_has_spline = will_have_spline;
                            s.expected_owner_spline_epoch = owner.navigator().spline_epoch();
                            s.narrow_owner_spline_epoch = s.expected_owner_spline_epoch;
                            s.narrow_owner_nodes = owner_view.size();
                        }
                        if (s.want_stop_cands && base_r != radius) {
                            s.stop_radius = base_r;
                            g_ptr->for_each_meeting_sphere(
                                owner.position(), base_r, owner_ctx,
                                [&](const SteerEntry& e, u32 entry_idx) {
                                    const bool is_def = (e.army == owner_ctx.army &&
                                                         !outranks_entry(e, owner_rank));
                                    s.stop_cands.push_back(
                                        entry_idx | (is_def ? PreSteerSlot::kDeferredBit : 0u));
                                });
                            s.has_stop_cands = true;
                        }
                    }
                });
                for (Unit* u : units) {
                    if (u && u->in_registry() && !u->destroyed()) {
                        ent_order[u->entity_id().moho() & 0xFFFFFu] = -1;
                    }
                }
            }
        }
    }

    for (size_t i = 0; i < units.size(); ++i) {
        Unit* u = units[i];
        if (!u || !u->in_registry() || u->destroyed()) continue;
        PreSteerSlot* pre =
            (use_pre && unit_to_slot[i] >= 0) ? &pre_slots[unit_to_slot[i]] : nullptr;
        steer_one_unit(sim, *u, now, cache, pre, grid_ptr);
    }
}

void steer_units(SimState& sim, const std::vector<EntityId>& ids) {
    const i32 now = static_cast<i32>(sim.tick_count());
    PathCache cache;
    for (const EntityId id : ids) {
        Entity* e = sim.entity_registry().find(id);
        if (!e || e->destroyed() || !e->is_unit()) continue;
        steer_one_unit(sim, static_cast<Unit&>(*e), now, cache);
    }
}

void collide_units(SimState& sim, Unit& u) {
    collide_moho_units(sim, u, true);
}

void collide_units_via_grid(SimState& sim, Unit& u) {
    collide_moho_units(sim, u, false);
}

void note_platform_candidates(SimState& sim, Unit& owner) {
    if (!owner.has_motion() || owner.is_being_built()) {
        return;
    }
    const Vector3& ov = owner.motion_velocity();
    if (!(ov.x * ov.x + ov.y * ov.y + ov.z * ov.z > 0.000001f) && !owner.surface_collision()) {
        return;
    }
    std::vector<EntityId> met;
    if (owner.layer_enum() != UnitLayer::Air && owner.layer_enum() != UnitLayer::Sub &&
        !owner.is_dying() && !owner.parent_entity_id() && !can_fly(owner) && !owner.pushed()) {
        const OrientedBox box =
            oriented_box(owner.position(), owner.orientation(),
                         {owner.size_x() * 0.5f, owner.size_y(), owner.size_z() * 0.5f});
        f32 reach_x = 0;
        f32 reach_z = 0;
        for (size_t i = 0; i < 3; ++i) {
            reach_x += std::abs(box.axis[i].x) * box.extent[i];
            reach_z += std::abs(box.axis[i].z) * box.extent[i];
        }
        sim.entity_registry().any_unit_collider(box.centre.x - reach_x, box.centre.z - reach_z,
                                                box.centre.x + reach_x, box.centre.z + reach_z,
                                                [&](const Entity& e) {
                                                    if (&e == &owner || e.destroyed()) {
                                                        return false;
                                                    }
                                                    const auto shape = collision_box(e);
                                                    if (shape && box_contact(*shape, box)) {
                                                        met.push_back(e.entity_id());
                                                    }
                                                    return false;
                                                });
    }
    owner.set_raised_platform_candidates(std::move(met));
}

void steer_stop(SimState& sim, Unit& u) {
    const SteerGrid* grid = ensure_steer_grid(sim, sim.entity_registry().count() >= 128);
    steer_stop_impl(sim, u, nullptr, grid);
}

void steer_no_waypoints(SimState& sim, Unit& u) {
    Navigator& nav = u.navigator();
    if (!nav.has_spline()) {
        return;
    }
    nav.clear_collision();
    if (!u.is_dying() && !u.is_being_built() && !u.destroyed()) {
        nav.spline_brake(u, 3);
    }
    check_moho(sim, u);
    nav.advance_motion_node();
}

void steer_ground_units(SimState& sim) {
    std::vector<EntityId> ids;
    sim.entity_registry().for_each_unit([&](Entity& e) {
        if (auto& u = static_cast<Unit&>(e); steers(u) && moving(u)) {
            ids.push_back(u.entity_id());
        }
    });
    std::sort(ids.begin(), ids.end());
    steer_units(sim, ids);
}

} // namespace osc::sim
