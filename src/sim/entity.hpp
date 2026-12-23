#pragma once

#include "core/types.hpp"
#include "core/interned_string.hpp"
#include "core/prefetch.hpp"
#include "core/dmath.hpp"
#include "sim/entity_id.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace osc::sim {

struct Vector3 {
    f32 x = 0, y = 0, z = 0;
};

struct Quaternion {
    f32 x = 0, y = 0, z = 0, w = 1;
};

/// A bone's transform: in model space (the unit's own frame), or relative
/// to its parent bone.
struct BonePose {
    Vector3 position;
    Quaternion rotation;
};

// --- Quaternion math utilities ---

/// Rotate a vector by a quaternion (Hamilton product: q * v * q_conjugate).
inline Vector3 quat_rotate(const Quaternion& q, const Vector3& v) {
    f32 t2  =  q.w * q.x;
    f32 t3  =  q.w * q.y;
    f32 t4  =  q.w * q.z;
    f32 t5  = -q.x * q.x;
    f32 t6  =  q.x * q.y;
    f32 t7  =  q.x * q.z;
    f32 t8  = -q.y * q.y;
    f32 t9  =  q.y * q.z;
    f32 t10 = -q.z * q.z;
    return {
        2.0f * ((t8 + t10) * v.x + (t6 -  t4) * v.y + (t3 + t7) * v.z) + v.x,
        2.0f * ((t4 +  t6) * v.x + (t5 + t10) * v.y + (t9 - t2) * v.z) + v.y,
        2.0f * ((t7 -  t3) * v.x + (t2 +  t9) * v.y + (t5 + t8) * v.z) + v.z
    };
}

/// Precomputed quaternion products matching `quat_rotate()` (`entity.hpp`) operation-for-operation
/// so fused bounds/OBB transforms are 0-ULP bit-identical while computing products once instead
/// of 4x-8x per candidate.
struct QuatBasis {
    f32 m00, m01, m02; // (t8+t10), (t6-t4), (t3+t7)
    f32 m10, m11, m12; // (t4+t6), (t5+t10), (t9-t2)
    f32 m20, m21, m22; // (t7-t3), (t2+t9), (t5+t8)

    explicit QuatBasis(const Quaternion& q) {
        const f32 t2 = q.w * q.x;
        const f32 t3 = q.w * q.y;
        const f32 t4 = q.w * q.z;
        const f32 t5 = -q.x * q.x;
        const f32 t6 = q.x * q.y;
        const f32 t7 = q.x * q.z;
        const f32 t8 = -q.y * q.y;
        const f32 t9 = q.y * q.z;
        const f32 t10 = -q.z * q.z;
        m00 = t8 + t10;
        m01 = t6 - t4;
        m02 = t3 + t7;
        m10 = t4 + t6;
        m11 = t5 + t10;
        m12 = t9 - t2;
        m20 = t7 - t3;
        m21 = t2 + t9;
        m22 = t5 + t8;
    }

    Vector3 rotate(const Vector3& v) const {
        return {
            2.0f * (m00 * v.x + m01 * v.y + m02 * v.z) + v.x,
            2.0f * (m10 * v.x + m11 * v.y + m12 * v.z) + v.y,
            2.0f * (m20 * v.x + m21 * v.y + m22 * v.z) + v.z,
        };
    }

    /// Exact match to `quat_rotate(q, {sx, 0, 0})`, `{0, sy, 0}`, `{0, 0, sz}`.
    /// Zero lanes keep `+ 0.0f` so IEEE-754 `-0.0f` canonicalizes to `+0.0f` identically to
    /// `quat_rotate()` (e.g., `dmath::atan2(±0.0f, -1.0f)` in `Prop::whack`).
    Vector3 rotate_x(f32 sx) const {
        return {2.0f * (m00 * sx) + sx, 2.0f * (m10 * sx) + 0.0f, 2.0f * (m20 * sx) + 0.0f};
    }
    Vector3 rotate_y(f32 sy) const {
        return {2.0f * (m01 * sy) + 0.0f, 2.0f * (m11 * sy) + sy, 2.0f * (m21 * sy) + 0.0f};
    }
    Vector3 rotate_z(f32 sz) const {
        return {2.0f * (m02 * sz) + 0.0f, 2.0f * (m12 * sz) + 0.0f, 2.0f * (m22 * sz) + sz};
    }

    /// Exact match to `quat_rotate(q, {1, 0, 0})`, `{0, 1, 0}`, `{0, 0, 1}`.
    Vector3 axis_x() const { return {2.0f * m00 + 1.0f, 2.0f * m10 + 0.0f, 2.0f * m20 + 0.0f}; }
    Vector3 axis_y() const { return {2.0f * m01 + 0.0f, 2.0f * m11 + 1.0f, 2.0f * m21 + 0.0f}; }
    Vector3 axis_z() const { return {2.0f * m02 + 0.0f, 2.0f * m12 + 0.0f, 2.0f * m22 + 1.0f}; }
};

/// A quaternion made unit length as Moho's NormalizeQuatInPlace (0x004EDAA0): the squares
/// summed w, x, y, z, each lane times the inverse length; all zero below 1e-6 (or NaN).
inline Quaternion quat_normalized_moho(const Quaternion& q) {
    const f32 length = std::sqrt(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
    if (!(length > 1.0e-6f)) return {0, 0, 0, 0};
    const f32 inv = 1.0f / length;
    return {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
}

/// MultiplyQuat (0x0054BCDC) as Moho groups each lane's sum.
inline Quaternion quat_multiply_moho(const Quaternion& a, const Quaternion& b) {
    return {((a.x * b.w + a.y * b.z) + a.w * b.x) - a.z * b.y,
            ((a.z * b.x + a.y * b.w) + a.w * b.y) - a.x * b.z,
            ((a.x * b.y + a.z * b.w) + a.w * b.z) - a.y * b.x,
            ((a.w * b.w - a.x * b.x) - a.y * b.y) - a.z * b.z};
}

/// Multiply two quaternions (Hamilton product).
inline Quaternion quat_multiply(const Quaternion& a, const Quaternion& b) {
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
    };
}

/// Convert Euler angles (heading=Y, pitch=X, roll=Z, intrinsic YXZ) to quaternion.
/// FA convention: heading rotates around Y axis, pitch around X, roll around Z.
inline Quaternion euler_to_quat(f32 heading, f32 pitch, f32 roll) {
    f32 ch = osc::dmath::cos(heading * 0.5f), sh = osc::dmath::sin(heading * 0.5f);
    f32 cp = osc::dmath::cos(pitch * 0.5f), sp = osc::dmath::sin(pitch * 0.5f);
    f32 cr = osc::dmath::cos(roll * 0.5f), sr = osc::dmath::sin(roll * 0.5f);
    // YXZ intrinsic = ZXY extrinsic
    return {
        ch * sp * cr + sh * cp * sr,  // x
        sh * cp * cr - ch * sp * sr,  // y
        ch * cp * sr - sh * sp * cr,  // z
        ch * cp * cr + sh * sp * sr   // w
    };
}

/// The heading (yaw about Y) of an orientation: atan2 of its forward vector's
/// x and z, the inverse of euler_to_quat's heading.
inline f32 quat_yaw(const Quaternion& q) {
    return osc::dmath::atan2(2.0f * (q.w * q.y + q.x * q.z), 1.0f - 2.0f * (q.y * q.y + q.x * q.x));
}

/// Convert 3x3 rotation matrix (row-major: [row0][row1][row2]) to quaternion.
/// Uses Shepperd's method to avoid numerical instability.
inline Quaternion rot_matrix_to_quat(const f32 m[9]) {
    // m[0..2] = row 0 (X basis), m[3..5] = row 1 (Y basis), m[6..8] = row 2 (Z basis)
    f32 m00 = m[0], m01 = m[1], m02 = m[2];
    f32 m10 = m[3], m11 = m[4], m12 = m[5];
    f32 m20 = m[6], m21 = m[7], m22 = m[8];

    f32 trace = m00 + m11 + m22;
    Quaternion q;
    if (trace > 0) {
        f32 s = std::sqrt(trace + 1.0f) * 2.0f; // s = 4*w
        q.w = 0.25f * s;
        q.x = (m21 - m12) / s;
        q.y = (m02 - m20) / s;
        q.z = (m10 - m01) / s;
    } else if (m00 > m11 && m00 > m22) {
        f32 s = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
        q.w = (m21 - m12) / s;
        q.x = 0.25f * s;
        q.y = (m01 + m10) / s;
        q.z = (m02 + m20) / s;
    } else if (m11 > m22) {
        f32 s = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
        q.w = (m02 - m20) / s;
        q.x = (m01 + m10) / s;
        q.y = 0.25f * s;
        q.z = (m12 + m21) / s;
    } else {
        f32 s = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
        q.w = (m10 - m01) / s;
        q.x = (m02 + m20) / s;
        q.y = (m12 + m21) / s;
        q.z = 0.25f * s;
    }
    return q;
}

/// Visibility mode for per-army rendering control.
enum class VizMode : u8 { ALWAYS, INTEL, NEVER };

/// Collision shape variant.
enum class CollisionShapeType : u8 { NONE, SPHERE, BOX };
struct CollisionShape {
    CollisionShapeType type = CollisionShapeType::NONE;
    f32 cx = 0, cy = 0, cz = 0; // center offset
    f32 sx = 0, sy = 0, sz = 0; // radius (sphere) or half-extents (box)
};

/// Where an entity stands in the sim's collision cells (CollisionCells):
/// the cells its collision box covered when it was last linked (Moho's
/// CollisionDBRect), and that link's place in their order.
struct CellLink {
    u16 x = 0, z = 0; ///< the first cell across and down
    u16 w = 0, h = 0; ///< the cells across and down from it: none if either is 0
    u64 seq = 0;      ///< the link's order (later links are higher), 0 if unlinked
    /// First node of this entity's chain in its CollisionCells pool (kNil when none;
    /// repurposed from the obsolete gather mark, never serialized).
    u32 mark = 0xFFFFFFFFu;
};

/// Attachment child record.
struct ChildAttachment {
    EntityId entity_id{};
    i32 bone = -1; // which bone of parent the child is attached to
};

/// Moho's EScrollType.
enum class ScrollType : u8 { None, PingPong, Manual, MotionDerived };

/// A texture offset in u: `u` for the vertices with v above 0.95, `v` for
/// those above 0.90.
struct Scroll {
    f32 u = 0, v = 0;
};

/// Moho's SScroller, as the Add*Scroller bindings fill it.
struct ScrollerSpec {
    ScrollType type = ScrollType::None;
    Scroll rate;
    f32 ping_seconds[2] = {};
    f32 pong_seconds[2] = {};
    Scroll ping, pong;
    f32 side_dist = 1.0f;
    f32 scroll_mult = 1.0f;
};

/// Moho's CTextureScroller.
struct TextureScroller {
    ScrollerSpec spec;
    bool in_ping[2] = {};
    i32 countdown[2] = {};
    Vector3 last_position;
    Quaternion last_orientation;

    void set(const ScrollerSpec& s, Scroll& start, Scroll& end);
    void tick(const Vector3& position, const Quaternion& orientation, Scroll& start, Scroll& end);
};

struct BlipSnapshot; // forward decl (sim_state.hpp)
struct BoneData; // forward decl
class EntityRegistry; // forward decl for grid auto-notify
class LineColliderGrid; // forward decl for inline spatial handle
class SimState;         // forward decl for epoch notifications

class Entity {
    friend struct StateIO; // snapshots (state_io.hpp)
public:
    Entity() = default;
    virtual ~Entity();

    EntityId entity_id() const { return entity_id_; }
    void set_entity_id(EntityId id) { entity_id_ = id; }

    i32 army() const { return army_; }
    void set_army(i32 a);

    /// The committed transform (Moho's GetPosition, GetTransform).
    const Vector3& position() const { return position_; }
    const Quaternion& orientation() const { return orientation_; }
    /// Where its own step has put it this tick (Moho's mPendingTransform).
    const Vector3& pending_position() const { return pending_position_; }
    const Quaternion& pending_orientation() const { return pending_orientation_; }
    /// The transform committed before the current one (Moho's mLastTransform).
    const Vector3& last_position() const { return last_position_; }
    const Quaternion& last_orientation() const { return last_orientation_; }

    /// Set the pending transform; one never committed (being made) is placed at once.
    void set_position(const Vector3& p);
    void set_orientation(const Quaternion& o);
    /// Moho's AdvanceCoords: the pending transform becomes the committed one.
    virtual void advance_coords();
    /// Whether advance_coords() could change any state or notify the registry.
    virtual bool needs_coord_advance() const;
    /// Moho's script-set pending transform: at a velocity scale of 1.
    virtual void reset_velocity_scale() {}
    bool in_dirty_coords() const { return in_dirty_coords_; }
    void set_in_dirty_coords(bool dirty) { in_dirty_coords_ = dirty; }
    void mark_coord_dirty();
    // Transient blip/recon bookkeeping flags (rebuilt on StateIO::load in build_intel_grids).
    bool has_blip_cache() const { return has_blip_cache_; }
    void set_has_blip_cache(bool on) { has_blip_cache_ = on; }
    BlipSnapshot* blip_slot() const { return blip_slot_; }
    void set_blip_slot(BlipSnapshot* slot) { blip_slot_ = slot; }
    bool in_dirty_blips() const { return in_dirty_blips_; }
    void set_in_dirty_blips(bool on) { in_dirty_blips_ = on; }
    bool has_recon_entry() const { return has_recon_entry_; }
    void set_has_recon_entry(bool on) { has_recon_entry_ = on; }
    bool recon_gone_queued() const { return recon_gone_queued_; }
    void set_recon_gone_queued(bool on) { recon_gone_queued_ = on; }
    /// Moho's Warp: committed at once, with no move between the last and the current.
    void place_now() {
        advance_coords();
        advance_coords();
    }

    /// The entity teleported (Warp, or SetPosition with `immediate`): the
    /// renderer jumps it to its new pose instead of sliding it there.
    void note_snap() {
        ++snap_serial_;
        if (registry_ && is_prop()) notify_prop_changed();
    }
    u32 snap_serial() const { return snap_serial_; }

    f32 health() const { return health_; }
    void set_health(f32 h);
    /// Moho's Entity::AdjustHealth: the NoDamage sim variable refuses a loss, a dead unit a gain.
    void adjust_health(f32 delta);

    f32 max_health() const { return max_health_; }
    void set_max_health(f32 h) {
        if (h == max_health_) return;
        const bool was_worth_repairing = worth_repairing();
        max_health_ = h;
        if (registry_ && is_prop()) notify_prop_changed();
        if (worth_repairing() != was_worth_repairing) {
            note_worth_repairing_changed();
        }
    }
    bool worth_repairing() const { return health_ < max_health_ * 0.9f; }

    f32 regen_rate() const { return regen_rate_; }
    void set_regen_rate(f32 r) { regen_rate_ = r; }

    f32 fraction_complete() const { return fraction_complete_; }
    void set_fraction_complete(f32 f) {
        if (f == fraction_complete_) return;
        fraction_complete_ = f;
        if (registry_ && is_prop()) notify_prop_changed();
    }

    bool destroyed() const { return destroyed_; }
    void mark_destroyed();

    /// The script's OnDestroy has run (Moho calls it once, however the
    /// entity goes: script Destroy or engine removal).
    bool script_destroy_notified() const { return script_destroy_notified_; }
    void set_script_destroy_notified() { script_destroy_notified_ = true; }
    /// Kill() handed the death to the script's OnKilled, which destroys the
    /// entity itself when its death sequence ends; the engine's own death
    /// animation and crash handling then stay out of the way.
    bool script_owns_death() const { return script_owns_death_; }
    void set_script_owns_death() { script_owns_death_ = true; }

    const std::string& blueprint_id() const { return blueprint_id_; }
    /// The same, interned: what the world snapshot copies.
    InternedString interned_blueprint_id() const { return blueprint_id_; }
    void set_blueprint_id(std::string_view id);

    int lua_table_ref() const { return lua_table_ref_; }
    void set_lua_table_ref(int ref) { lua_table_ref_ = ref; }
    /// Moho's mLuaPositionCache: the one table GetPosition refills and hands out.
    int lua_position_ref() const { return lua_position_ref_; }
    void set_lua_position_ref(int ref) { lua_position_ref_ = ref; }

    /// The loops this entity wants, by name: a unit's blueprint Audio entry
    /// (ConstructLoop and ActiveLoop can both play), or SetAmbientSound's
    /// slots. Sim state, saved with the game: the audio side starts and
    /// stops them (Moho's entity loops, begun when the entity is in view;
    /// app/window_frame.cpp) and nothing here depends on whether they play.
    struct AmbientSound {
        // A blueprint's few, on every unit made of it.
        InternedString name;
        InternedString bank;
        InternedString cue;
        InternedString lod_cutoff; ///< its Sound{LodCutoff=...} variable, if any
    };
    const std::vector<AmbientSound>& ambient_sounds() const {
        static const std::vector<AmbientSound> none;
        return ambient_sounds_ ? *ambient_sounds_ : none;
    }
    /// The loop wanted under `name`, or null.
    const AmbientSound* ambient_sound(std::string_view name) const {
        for (const auto& a : ambient_sounds())
            if (a.name == name) return &a;
        return nullptr;
    }
    /// Want `bank`/`cue` under `name` (an empty cue: want none there).
    void set_ambient_sound(std::string_view name, std::string_view bank, std::string_view cue,
                           std::string_view lod_cutoff = {}) {
        if (ambient_sounds_) {
            std::erase_if(*ambient_sounds_, [&](const AmbientSound& a) { return a.name == name; });
        }
        if (cue.empty()) return;
        if (!ambient_sounds_) ambient_sounds_.emplace();
        ambient_sounds_->push_back({InternedString(name), InternedString(bank), InternedString(cue),
                                    InternedString(lod_cutoff)});
    }
    /// Want no loops.
    void clear_ambient_sounds() { ambient_sounds_.reset(); }

    const BoneData* bone_data() const { return bone_data_; }
    void set_bone_data(const BoneData* bd) {
        if (bone_data_ != bd) {
            bone_data_ = bd;
            on_bone_data_changed();
        }
    }
    virtual void on_bone_data_changed() {}
    /// Moho's Entity::GetBoneLocalTransform: a bone of its mesh in its own frame, the rest bone
    /// inverted and its offset scaled; -1 is its collision box's centre; any other the identity.
    BonePose bone_local_transform(i32 bone) const;
    /// Moho's GetBoneWorldTransform: bone_local_transform under its transform, its transform
    /// for a bone below -1.
    virtual BonePose bone_world_transform(i32 bone) const;

    // Targeting/reclaimable flags
    bool do_not_target() const { return do_not_target_; }
    void set_do_not_target(bool b);
    bool reclaimable() const { return reclaimable_; }
    void set_reclaimable(bool b) { reclaimable_ = b; }

    const std::string& custom_name() const { return rare().custom_name; }
    InternedString interned_custom_name() const { return rare().custom_name; }
    void set_custom_name(std::string_view name) {
        const InternedString next(name);
        if (rare().custom_name == next) return;
        rare_to_set().custom_name = next;
        if (registry_ && is_prop()) notify_prop_changed();
    }
    u32 ui_refresh_requests() const { return ui_refresh_requests_; }
    void request_ui_refresh() { ++ui_refresh_requests_; }

    /// The strategic icon underlay a script set (Unit:SetStrategicUnderlay):
    /// an icon's name under the strategic icons' directory, drawn beneath
    /// the unit's icon (the objectives' rings); empty for none.
    const std::string& strategic_underlay() const { return rare().strategic_underlay; }
    InternedString interned_strategic_underlay() const { return rare().strategic_underlay; }
    void set_strategic_underlay(std::string_view name) {
        const InternedString next(name);
        if (rare().strategic_underlay == next) return;
        rare_to_set().strategic_underlay = next;
        if (registry_ && is_prop()) notify_prop_changed();
    }

    f32 scale_x() const { return scale_x_; }
    f32 scale_y() const { return scale_y_; }
    f32 scale_z() const { return scale_z_; }
    void set_scale(f32 sx, f32 sy, f32 sz) {
        if (scale_x_ == sx && scale_y_ == sy && scale_z_ == sz) return;
        scale_x_ = sx;
        scale_y_ = sy;
        scale_z_ = sz;
        if (registry_ && is_prop()) notify_prop_changed();
    }

    // Visibility
    VizMode viz_allies() const { return viz_allies_; }
    VizMode viz_enemies() const { return viz_enemies_; }
    VizMode viz_focus_player() const { return viz_focus_player_; }
    VizMode viz_neutrals() const { return viz_neutrals_; }
    void set_viz_allies(VizMode m) {
        if (viz_allies_ == m) return;
        viz_allies_ = m;
        if (registry_ && is_prop()) notify_prop_changed();
    }
    void set_viz_enemies(VizMode m) {
        if (viz_enemies_ == m) return;
        viz_enemies_ = m;
        if (registry_ && is_prop()) notify_prop_changed();
    }
    void set_viz_focus_player(VizMode m) {
        if (viz_focus_player_ == m) return;
        viz_focus_player_ = m;
        if (registry_ && is_prop()) notify_prop_changed();
    }
    void set_viz_neutrals(VizMode m) {
        if (viz_neutrals_ == m) return;
        viz_neutrals_ = m;
        if (registry_ && is_prop()) notify_prop_changed();
    }

    // Collision shape: its blueprint's until a script sets one ('None'
    // included); RevertCollisionShape goes back to the blueprint's.
    const CollisionShape& collision_shape() const { return collision_shape_; }
    /// How far the shape reaches from the position, turned any way
    /// (collision_reach, kept with the shape for the registry's walks).
    f32 shape_reach() const { return shape_reach_; }
    void set_collision_shape(const CollisionShape& s); // entity.cpp: tells the registry
    void set_default_collision_shape(const CollisionShape& s) {
        default_collision_shape_ = s;
        set_collision_shape(s);
    }
    void revert_collision_shape() { set_collision_shape(default_collision_shape_); }
    /// Its blueprint's collision box (or none), whatever its scripts have set
    const CollisionShape& default_collision_shape() const { return default_collision_shape_; }

    // Footprint, in whole cells: its blueprint's Footprint, else its size
    // rounded up (Moho's REntityBlueprint default). Structures block it on
    // the pathfinding grid; build, reclaim and capture ranges measure from it.
    f32 footprint_size_x() const { return footprint_size_x_; }
    f32 footprint_size_z() const { return footprint_size_z_; }
    void set_footprint_size(f32 sx, f32 sz) {
        footprint_size_x_ = sx;
        footprint_size_z_ = sz;
    }

    // Mesh override (runtime mesh switching via SetMesh)
    const std::string& mesh_override() const { return mesh_override_; }
    InternedString interned_mesh_override() const { return mesh_override_; }
    void set_mesh_override(std::string_view path) {
        if (mesh_override_ == path) return;
        mesh_override_ = InternedString(path);
        ++mesh_changes_;
        if (registry_ && is_prop()) notify_prop_changed();
    }
    /// Counts its mesh overrides' changes: the renderer remakes a mesh
    /// instance when it moves, without comparing names every frame.
    u32 mesh_changes() const { return mesh_changes_; }

    // Wreckage flag (set by SetMaxReclaimValues to visually distinguish wrecks)
    bool is_wreckage() const { return is_wreckage_; }
    void set_is_wreckage(bool b) {
        if (is_wreckage_ == b) return;
        is_wreckage_ = b;
        if (registry_ && is_prop()) notify_prop_changed();
    }

    // Selection
    bool unselectable() const { return unselectable_; }
    void set_unselectable(bool b) { unselectable_ = b; }

    /// Its thread in Moho's stage A.
    enum class Walk : u8 { Stepping, Parked, Done };
    Walk walk() const { return walk_; }
    void set_walk(Walk w) { walk_ = w; }
    /// Moho's mLastTickProcessed.
    u32 stepped_tick() const { return stepped_tick_; }
    void set_stepped_tick(u32 tick) { stepped_tick_ = tick; }
    /// Moho's TaskResume.
    void wake();

    // Attachment — parent tracking
    EntityId parent_entity_id() const { return parent_entity_id_; }
    i32 parent_bone() const { return parent_bone_; }
    i32 attached_bone() const { return attached_bone_; }
    /// Moho's AttachTo, which wakes a parked entity.
    void set_parent(EntityId pid, i32 pbone, i32 abone = -1);
    /// The parent's snap serial when this entity last followed it: the
    /// entity jumps with its parent (see SimState::follow_parent).
    u32 followed_parent_snap() const { return followed_parent_snap_; }
    void set_followed_parent_snap(u32 s) { followed_parent_snap_ = s; }
    void clear_parent();
    const Vector3& parent_offset() const { return parent_offset_; }
    void set_parent_offset(const Vector3& off) { parent_offset_ = off; }

    // Attachment — children tracking
    const std::vector<ChildAttachment>& children() const {
        static const std::vector<ChildAttachment> none;
        return children_ ? *children_ : none;
    }
    void add_child(EntityId eid, i32 bone) {
        if (!children_) children_.emplace();
        children_->push_back({eid, bone});
    }
    void remove_child(EntityId eid) {
        if (!children_) return;
        std::erase_if(*children_, [eid](const ChildAttachment& c) { return c.entity_id == eid; });
    }
    void remove_children_at_bone(i32 bone) {
        if (!children_) return;
        std::erase_if(*children_, [bone](const ChildAttachment& c) { return c.bone == bone; });
    }

    // Spatial grid cell tracking (managed by EntityRegistry)
    i32 grid_cell_x() const { return grid_cell_x_; }
    i32 grid_cell_z() const { return grid_cell_z_; }
    void set_grid_cell(i32 cx, i32 cz) { grid_cell_x_ = cx; grid_cell_z_ = cz; }
    i32 prop_cell() const { return prop_cell_; }
    void set_prop_cell(i32 cell) { prop_cell_ = cell; }
    CellLink& cell_link() { return cell_link_; }
    const CellLink& cell_link() const { return cell_link_; }

    // Inline LineColliderGrid handle (managed by LineColliderGrid; avoids SlotMap probes on move).
    const LineColliderGrid* line_grid_owner() const { return line_grid_owner_; }
    u32 line_grid_gen() const { return line_grid_gen_; }
    i32 line_grid_bucket() const { return line_grid_bucket_; }
    u32 line_grid_slot() const { return line_grid_slot_; }
    void set_line_grid_handle(const LineColliderGrid* owner, u32 gen, i32 bucket, u32 slot) {
        line_grid_owner_ = owner;
        line_grid_gen_ = gen;
        line_grid_bucket_ = bucket;
        line_grid_slot_ = slot;
    }
    void set_line_grid_slot(u32 slot) { line_grid_slot_ = slot; }
    void clear_line_grid_handle() {
        line_grid_owner_ = nullptr;
        line_grid_gen_ = 0;
        line_grid_bucket_ = -1;
        line_grid_slot_ = 0;
    }

    bool ori_norm_fixed() const { return ori_norm_fixed_; }
    void set_ori_norm_fixed(bool on) { ori_norm_fixed_ = on; }

    // Cached rotated world AABB offsets relative to committed position_ (recomputed only when
    // orientation_ or collision_shape_ changes; strictly const during parallel queries).
    bool has_cached_world_aabb() const { return aabb_cache_valid_; }
    bool has_reliable_world_aabb_y() const { return aabb_y_reliable_; }
    bool cached_world_aabb(Vector3& out_min, Vector3& out_max) const {
        if (!aabb_cache_valid_ || collision_shape_.type == CollisionShapeType::NONE) {
            return false;
        }
        const f32 cx = position_.x + aabb_center_offset_.x;
        const f32 cy = position_.y + aabb_center_offset_.y;
        const f32 cz = position_.z + aabb_center_offset_.z;
        out_min = {cx - aabb_half_extents_.x, cy - aabb_half_extents_.y, cz - aabb_half_extents_.z};
        out_max = {cx + aabb_half_extents_.x, cy + aabb_half_extents_.y, cz + aabb_half_extents_.z};
        return true;
    }
    bool cached_world_aabb_y(f32& out_min_y, f32& out_max_y) const {
        if (!aabb_y_reliable_) return false;
        const f32 cy = position_.y + aabb_center_offset_.y;
        out_min_y = cy - aabb_half_extents_.y;
        out_max_y = cy + aabb_half_extents_.y;
        return true;
    }

    void set_registry(EntityRegistry* r);
    /// False once unregistered (the object may outlive that until the beat ends).
    bool in_registry() const { return registry_ != nullptr; }
    const EntityRegistry* registry() const { return registry_; }
    EntityRegistry* registry() { return registry_; }
    SimState* sim_state() const { return sim_; }
    /// Its place in the order its registry took entities (the registry's
    /// to set): how the registry finds its slot in that order.
    u64 registry_seq() const { return registry_seq_; }
    void set_registry_seq(u64 seq) { registry_seq_ = seq; }

    virtual bool is_unit() const { return false; }
    virtual bool is_projectile() const { return false; }
    virtual bool is_prop() const { return false; }
    virtual bool is_shield() const { return false; }
    bool is_collision_beam() const { return is_collision_beam_; }
    void set_collision_beam(bool b) { is_collision_beam_ = b; }

    // CollisionBeam-specific fields
    bool beam_enabled() const { return beam_enabled_; }
    void set_beam_enabled(bool b) { beam_enabled_ = b; }
    const Vector3& beam_endpoint() const { return rare().beam_endpoint; }
    void set_beam_endpoint(const Vector3& p) { rare_to_set().beam_endpoint = p; }
    EntityId beam_launcher_id() const { return rare().beam_launcher_id; }
    void set_beam_launcher_id(EntityId id) { rare_to_set().beam_launcher_id = id; }
    int beam_fx_ref() const { return rare().beam_fx_ref; }
    void set_beam_fx_ref(int r) {
        if (r != beam_fx_ref()) rare_to_set().beam_fx_ref = r;
    }
    /// Where a collision beam fires from and how often it checks (M206c):
    /// its launcher's weapon and the muzzle bone (spec.OtherBone) it sits
    /// on, the ticks between checks (spec.CollisionCheckInterval; a check
    /// every interval + 1 ticks), the countdown to the next, how far it
    /// reaches (MaximumBeamLength, else MaxRadius), and how far its last
    /// check reached.
    struct BeamSetup {
        i32 weapon = -1;
        i32 muzzle_bone = -1;
        u32 check_interval = 0;
        u32 check_clock = 0;
        f32 length = 0;
        f32 reached = 0;
        bool operator==(const BeamSetup&) const = default;
    };
    BeamSetup& beam_setup() { return rare_to_set().beam_setup; }
    const BeamSetup& beam_setup() const { return rare().beam_setup; }

    /// Out-of-line optional storage (8 bytes inline vs sizeof(T)), drop-in compatible with
    /// std::optional's observer/emplace/reset interface. All const reads are strictly read-only.
    template <class T> class HeapOptional {
    public:
        HeapOptional() = default;
        HeapOptional(const HeapOptional& o)
            : ptr_(o.ptr_ ? std::make_unique<T>(*o.ptr_) : nullptr) {}
        HeapOptional& operator=(const HeapOptional& o) {
            if (this != &o) ptr_ = o.ptr_ ? std::make_unique<T>(*o.ptr_) : nullptr;
            return *this;
        }
        HeapOptional(HeapOptional&&) noexcept = default;
        HeapOptional& operator=(HeapOptional&&) noexcept = default;

        bool has_value() const noexcept { return ptr_ != nullptr; }
        explicit operator bool() const noexcept { return ptr_ != nullptr; }
        T& operator*() noexcept { return *ptr_; }
        const T& operator*() const noexcept { return *ptr_; }
        T* operator->() noexcept { return ptr_.get(); }
        const T* operator->() const noexcept { return ptr_.get(); }
        void reset() noexcept { ptr_.reset(); }
        template <class... Args> T& emplace(Args&&... args) {
            ptr_ = std::make_unique<T>(std::forward<Args>(args)...);
            return *ptr_;
        }

    private:
        std::unique_ptr<T> ptr_;
    };

    const HeapOptional<TextureScroller>& scroller() const { return scroller_; }
    void change_scroller(const ScrollerSpec& spec);
    /// Ask for what a pass reads of it (see the members' order), ahead of reaching it.
    void prefetch_head() const noexcept { osc::prefetch(this); }
    void prefetch_blips() const noexcept {
        osc::prefetch(&parent_entity_id_);
        osc::prefetch(&blueprint_id_);
    }
    void prefetch_move() const noexcept {
        osc::prefetch(&aabb_center_offset_);
        osc::prefetch(&parent_entity_id_);
    }
    /// Once that is there.
    void prefetch_scroller() const noexcept {
        if (scroller_) osc::prefetch(&*scroller_);
    }
    void tick_scroller() {
        if (scroller_) {
            scroller_->tick(position_, orientation_, scroll_start_, scroll_end_);
        }
    }
    /// Moho's mScrollBeatStart and mScrollBeatEnd: a frame draws between them.
    const Scroll& scroll_start() const { return scroll_start_; }
    const Scroll& scroll_end() const { return scroll_end_; }

protected:
    /// Whether a unit's arms are noted where it stands (Unit::note_arms); moving it ends that.
    bool arms_noted_here() const { return arms_noted_; }
    void set_arms_noted_here(bool noted) const { arms_noted_ = noted; }

private:
    /// What a collision beam has, and what few entities are given: kept apart, as a map has tens
    /// of thousands of trees.
    struct Rare {
        EntityId beam_launcher_id{};
        Vector3 beam_endpoint;
        int beam_fx_ref = -2; // LUA_NOREF — stored IEffect Lua table ref
        BeamSetup beam_setup;
        InternedString custom_name;
        InternedString strategic_underlay;
    };
    const Rare& rare() const {
        static const Rare none;
        return rare_ ? *rare_ : none;
    }
    Rare& rare_to_set() { return rare_ ? *rare_ : rare_.emplace(); }

    void notify_prop_changed();
    void note_worth_repairing_changed();
    void report_health_quarter(f32 previous);
    void update_world_aabb_cache();

    // The first five cache lines are what the passes over all entities read, a line to a group:
    // a field read by none of them belongs further down.
    // --- Cache Line 0: the vptr, which entity, where, and whether it is one to pass over ---
    EntityId entity_id_{};               // 8 B (off 8)
    EntityRegistry* registry_ = nullptr; // 8 B (off 16) // back-pointer for auto grid update
    Vector3 position_;                   // 12 B (off 24)
    i32 army_ = -1;                      // 4 B (off 36)
    Quaternion orientation_;             // 16 B (off 40)
    bool destroyed_ = false;             // 1 B (off 56)
    Walk walk_ = Walk::Stepping;         // 1 B (off 57)
    bool placed_ = false;                // 1 B (off 58)
    bool do_not_target_ = false;         // 1 B (off 59)
    bool is_collision_beam_ = false;     // 1 B (off 60)
    bool is_wreckage_ = false;           // 1 B (off 61)
    bool aabb_cache_valid_ = false;      // 1 B (off 62) // transient: world AABB cache valid
    bool aabb_y_reliable_ = false;       // 1 B (off 63) // transient: unit quat + finite extents

    // --- Cache Line 1 (64..128 B): hot collision AABB + shape ---
    Vector3 aabb_center_offset_{};           // 12 B (off 64)
    f32 shape_reach_ = 0;                    // 4 B (off 76) ///< collision_reach(collision_shape_)
    Vector3 aabb_half_extents_{};            // 12 B (off 80)
    CollisionShape collision_shape_;         // 28 B (off 92)
    HeapOptional<TextureScroller> scroller_; // 8 B (off 120)

    // --- Cache Line 2 (128..192 B): its parent and the move it is making ---
    EntityId parent_entity_id_{};    // 8 B (off 128)
    Vector3 pending_position_;       // 12 B (off 136)
    Quaternion pending_orientation_; // 16 B (off 148)
    Vector3 last_position_;          // 12 B (off 164)
    u32 stepped_tick_ = 0;           // 4 B (off 176)
    u32 snap_serial_ = 0;            // 4 B (off 180)
    bool in_dirty_coords_ = false;   // 1 B (off 184) // transient: queued in dirty_coords_
    bool has_blip_cache_ = false;    // 1 B (off 185) // transient: present in blip_cache_
    bool in_dirty_blips_ = false;    // 1 B (off 186) // transient: queued in dirty_blips_
    bool has_recon_entry_ = false;   // 1 B (off 187) // transient: present in recon maps
    bool recon_gone_queued_ = false; // 1 B (off 188) // transient: queued in gone_recon_entities_
    bool ori_norm_fixed_ = false;    // 1 B (off 189) // transient: Moho-norm fixed point
    mutable bool arms_noted_ = false; // 1 B (off 190) // transient: see Unit::note_arms

    // --- Cache Line 3 (192..256 B): 4x4 cell link + spatial grid + what a report reads ---
    CellLink cell_link_;                  // 24 B (off 192) // the registry's CollisionCells'
    i32 grid_cell_x_ = -1;                // 4 B (off 216) // spatial grid cell, -1 = not in grid
    i32 grid_cell_z_ = -1;                // 4 B (off 220)
    InternedString blueprint_id_;         // 8 B (off 224)
    const BoneData* bone_data_ = nullptr; // 8 B (off 232) // shared per-blueprint, not owned
    BlipSnapshot* blip_slot_ = nullptr;   // 8 B (off 240) // transient: into SimState::blip_cache_
    f32 health_ = 0;                      // 4 B (off 248)
    f32 max_health_ = 0;                  // 4 B (off 252)

    // --- Cache Line 4 (256..320 B) on ---
    SimState* sim_ = nullptr; // transient back-pointer
    u64 registry_seq_ = 0;    // see registry_seq
    const LineColliderGrid* line_grid_owner_ = nullptr;
    i32 prop_cell_ = -1;
    Quaternion last_orientation_;

    // --- Cold: attachment / beam / scroller fields ---
    // Few of a map's entities have either, and most of those that do one.
    HeapOptional<std::vector<AmbientSound>> ambient_sounds_;
    HeapOptional<std::vector<ChildAttachment>> children_;
    static constexpr u32 kNotFollowed = ~0u;
    u32 followed_parent_snap_ = kNotFollowed;
    f32 regen_rate_ = 0;
    f32 fraction_complete_ = 1.0f;
    f32 footprint_size_x_ = 0;
    f32 footprint_size_z_ = 0;
    int lua_table_ref_ = -2; // LUA_NOREF
    int lua_position_ref_ = -2;
    InternedString mesh_override_;
    u32 ui_refresh_requests_ = 0;
    u32 mesh_changes_ = 0;
    f32 scale_x_ = 1.0f;
    f32 scale_y_ = 1.0f;
    f32 scale_z_ = 1.0f;
    CollisionShape default_collision_shape_;
    i32 parent_bone_ = -1;
    i32 attached_bone_ = -1;
    Vector3 parent_offset_;
    u32 line_grid_gen_ = 0; // transient inline LineColliderGrid handle
    i32 line_grid_bucket_ = -1;
    u32 line_grid_slot_ = 0;
    HeapOptional<Rare> rare_;
    Scroll scroll_start_;
    Scroll scroll_end_;
    VizMode viz_allies_ = VizMode::INTEL;
    VizMode viz_enemies_ = VizMode::INTEL;
    VizMode viz_focus_player_ = VizMode::ALWAYS;
    VizMode viz_neutrals_ = VizMode::INTEL;
    bool reclaimable_ = true;
    bool unselectable_ = false;
    bool script_destroy_notified_ = false;
    bool script_owns_death_ = false;
    bool beam_enabled_ = false;
};

} // namespace osc::sim
