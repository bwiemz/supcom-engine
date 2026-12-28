#include "sim/entity.hpp"
#include "core/test_status.hpp"
#include "sim/bone_data.hpp"
#include "sim/collision.hpp"
#include "sim/entity_registry.hpp"
#include "sim/pose.hpp"
#include "sim/prop.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"

extern "C" {
#include <lua.h>
}

#include <spdlog/spdlog.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <string>

namespace osc::sim {

namespace {

bool same_f32_bits_finite(f32 a, f32 b) {
    return a == b && std::isfinite(a) && std::bit_cast<u32>(a) == std::bit_cast<u32>(b);
}

bool same_vec3_finite(const Vector3& a, const Vector3& b) {
    return same_f32_bits_finite(a.x, b.x) && same_f32_bits_finite(a.y, b.y) &&
           same_f32_bits_finite(a.z, b.z);
}

bool same_quat_finite(const Quaternion& a, const Quaternion& b) {
    return same_f32_bits_finite(a.x, b.x) && same_f32_bits_finite(a.y, b.y) &&
           same_f32_bits_finite(a.z, b.z) && same_f32_bits_finite(a.w, b.w);
}

} // namespace

Entity::~Entity() {
    if (sim_ && !sim_->destroying()) {
        sim_->on_entity_unlinking(*this);
    }
}

void Entity::set_health(f32 h) {
    const f32 clamped = std::max(0.0f, h);
    if (clamped == health_) {
        return;
    }
    const f32 previous = health_;
    const bool was_worth_repairing = worth_repairing();
    health_ = clamped;
    if (registry_ && is_prop()) {
        notify_prop_changed();
    }
    if (worth_repairing() != was_worth_repairing) {
        note_worth_repairing_changed();
    }
    report_health_quarter(previous);
    if (registry_) {
        registry_->coords_to_tail(*this);
    }
}

void Entity::report_health_quarter(f32 previous) {
    if (!(max_health_ > 0.0f) || !sim_ || lua_table_ref_ < 0) {
        return;
    }
    // Moho's Entity::SetHealth scales by the inverse of the max, not by dividing
    const f32 inverse = 1.0f / max_health_;
    const f32 now = std::floor(inverse * health_ * 4.0f) * 0.25f;
    const f32 was = std::floor(inverse * previous * 4.0f) * 0.25f;
    lua_State* L = sim_->lua_state();
    if (now == was || !L) {
        return;
    }
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref_);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "OnHealthChanged");
        lua_gettable(L, -2);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, top + 1);
            lua_pushnumber(L, now);
            lua_pushnumber(L, was);
            if (lua_pcall(L, 3, 0, 0) != 0) {
                const char* err = lua_tostring(L, -1);
                const std::string message =
                    std::string("OnHealthChanged error: ") + (err ? err : "(unknown)");
                spdlog::warn("{}", message);
                if (test_status::count_lua_failures()) {
                    test_status::record_failure(message);
                }
            }
        }
    }
    lua_settop(L, top);
}

void Entity::adjust_health(f32 delta) {
    if (delta == 0.0f) {
        return;
    }
    const bool no_damage = sim_ && sim_->con_vars().no_damage;
    const bool dead = is_unit() && static_cast<const Unit&>(*this).is_dying();
    if ((no_damage && delta < 0.0f) || (dead && delta > 0.0f)) {
        return;
    }
    set_health(std::min(health_ + delta, max_health_));
}

void Entity::set_registry(EntityRegistry* r) {
    if (registry_ == r) {
        if (r && !aabb_cache_valid_) update_world_aabb_cache();
        return;
    }
    if (sim_ && !sim_->destroying() && r == nullptr) {
        sim_->on_entity_unlinking(*this);
    }
    registry_ = r;
    sim_ = r ? SimState::from_registry(r) : nullptr;
    if (r) {
        update_world_aabb_cache();
        if (sim_ && !sim_->destroying()) {
            sim_->on_entity_registered(*this);
        }
    }
}

void Entity::update_world_aabb_cache() {
    const CollisionShape& s = collision_shape_;
    if (s.type == CollisionShapeType::NONE) {
        aabb_center_offset_ = {};
        aabb_half_extents_ = {};
        aabb_cache_valid_ = true;
        aabb_y_reliable_ = false;
        return;
    }
    const Quaternion& q = orientation_;
    const auto reliable = [&q](const Vector3& offset, const Vector3& half) {
        const f32 len2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
        return std::isfinite(len2) && std::abs(len2 - 1.0f) <= 1e-4f && std::isfinite(offset.x) &&
               std::isfinite(offset.y) && std::isfinite(offset.z) && std::isfinite(half.x) &&
               std::isfinite(half.y) && std::isfinite(half.z) && half.x >= 0.0f && half.y >= 0.0f &&
               half.z >= 0.0f;
    };
    // The quaternion's products once (QuatBasis, quat_rotate's very operations): with every
    // value finite its rotate_x/y/z differ from quat_rotate's only in zeros' signs, which the
    // abs() below drops.
    const QuatBasis qb(q);
    Vector3 offset = qb.rotate({s.cx, s.cy, s.cz});
    Vector3 half{s.sx, s.sx, s.sx};
    if (s.type == CollisionShapeType::BOX) {
        const Vector3 ax = qb.rotate_x(s.sx);
        const Vector3 ay = qb.rotate_y(s.sy);
        const Vector3 az = qb.rotate_z(s.sz);
        half = {std::abs(ax.x) + std::abs(ay.x) + std::abs(az.x),
                std::abs(ax.y) + std::abs(ay.y) + std::abs(az.y),
                std::abs(ax.z) + std::abs(ay.z) + std::abs(az.z)};
    }
    bool ok = reliable(offset, half);
    if (!ok && s.type == CollisionShapeType::BOX) {
        // A broken orientation or shape (an infinity, a NaN): the four full rotations, so even
        // the unreliable values are bit for bit what they always were.
        offset = quat_rotate(q, {s.cx, s.cy, s.cz});
        const Vector3 ax = quat_rotate(q, {s.sx, 0.0f, 0.0f});
        const Vector3 ay = quat_rotate(q, {0.0f, s.sy, 0.0f});
        const Vector3 az = quat_rotate(q, {0.0f, 0.0f, s.sz});
        half = {std::abs(ax.x) + std::abs(ay.x) + std::abs(az.x),
                std::abs(ax.y) + std::abs(ay.y) + std::abs(az.y),
                std::abs(ax.z) + std::abs(ay.z) + std::abs(az.z)};
        ok = reliable(offset, half);
    }
    aabb_center_offset_ = offset;
    aabb_half_extents_ = half;
    aabb_cache_valid_ = true;
    aabb_y_reliable_ = ok;
}

void Entity::note_worth_repairing_changed() {
    if (is_unit() && sim_ && !sim_->destroying()) {
        sim_->bump_repair_epoch();
    }
}

void Entity::set_do_not_target(bool b) {
    if (do_not_target_ == b) return;
    do_not_target_ = b;
    if (sim_ && !sim_->destroying()) {
        sim_->bump_target_world_epoch();
    }
}

void Entity::notify_prop_changed() {
    if (registry_) {
        registry_->note_prop_mutated(static_cast<const Prop&>(*this));
    }
}

void Entity::set_army(i32 a) {
    if (army_ == a) return;
    const i32 old_army = army_;
    army_ = a;
    if (registry_) {
        registry_->notify_army_changed(*this, old_army, a);
        if (is_prop()) {
            notify_prop_changed();
        }
    }
    if (sim_ && !sim_->destroying()) {
        sim_->on_entity_army_changed(*this);
    }
}

void Entity::set_blueprint_id(std::string_view id) {
    const InternedString next(id);
    if (blueprint_id_ == next) return;
    blueprint_id_ = next;
    if (registry_ && is_prop()) {
        notify_prop_changed();
    }
}

void Entity::mark_destroyed() {
    if (destroyed_) return;
    if (is_unit()) {
        static_cast<const Unit*>(this)->run_waiting_manipulators();
    }
    if (registry_) {
        registry_->note_entity_marked_destroyed(*this);
    }
    destroyed_ = true;
    if (registry_ && is_prop()) {
        notify_prop_changed();
    }
    if (registry_ && has_recon_entry_ && !recon_gone_queued_) {
        recon_gone_queued_ = true;
        registry_->note_recon_entity_gone(entity_id_);
    }
    if (sim_ && !sim_->destroying()) {
        sim_->on_entity_destroyed_flag(*this);
    }
}

void Entity::mark_coord_dirty() {
    if (registry_ && !in_dirty_coords_) {
        registry_->mark_coord_dirty(*this);
    }
}

bool Entity::needs_coord_advance() const {
    return !placed_ || !same_vec3_finite(position_, pending_position_) ||
           !same_vec3_finite(last_position_, position_) ||
           !same_quat_finite(orientation_, pending_orientation_) ||
           !same_quat_finite(last_orientation_, orientation_);
}

void Entity::set_position(const Vector3& p) {
    const bool pending_changed = !same_vec3_finite(pending_position_, p);
    pending_position_ = p;
    if (pending_changed) arms_noted_ = false;
    if (!placed_) {
        position_ = p;
        last_position_ = p;
        if (pending_changed && registry_ && is_prop()) {
            notify_prop_changed();
        }
    } else if (registry_) {
        if (pending_changed && !is_unit()) {
            registry_->coords_join(*this);
        }
        if (!in_dirty_coords_ && !same_vec3_finite(position_, p)) {
            registry_->mark_coord_dirty(*this);
        }
        if (pending_changed && is_prop()) {
            notify_prop_changed();
        }
    }
    if (pending_changed && sim_ && !sim_->destroying()) {
        if (is_unit()) {
            sim_->bump_target_world_epoch();
            if (!placed_) sim_->bump_intel_world_epoch();
        }
        if (!placed_ && !is_prop() &&
            (is_unit() || is_shield() || collision_shape_.type != CollisionShapeType::NONE)) {
            sim_->bump_proj_world_epoch();
        }
    }
}

void Entity::set_orientation(const Quaternion& o) {
    const bool pending_changed = !same_quat_finite(pending_orientation_, o);
    if (pending_changed) {
        if (is_unit()) {
            static_cast<const Unit*>(this)->run_waiting_manipulators();
        }
        ori_norm_fixed_ = false;
        arms_noted_ = false;
    }
    pending_orientation_ = o;
    if (!placed_) {
        orientation_ = o;
        last_orientation_ = o;
        update_world_aabb_cache();
        if (pending_changed && registry_ && is_prop()) {
            notify_prop_changed();
        }
    } else if (registry_) {
        if (pending_changed && !is_unit()) {
            registry_->coords_join(*this);
        }
        if (!in_dirty_coords_ && !same_quat_finite(orientation_, o)) {
            registry_->mark_coord_dirty(*this);
        }
        if (pending_changed && is_prop()) {
            notify_prop_changed();
        }
    }
    if (pending_changed && sim_ && !sim_->destroying()) {
        if (is_unit()) {
            sim_->bump_target_world_epoch();
            if (!placed_) sim_->bump_intel_world_epoch();
        }
        if (!placed_ && !is_prop() &&
            (is_unit() || is_shield() || collision_shape_.type != CollisionShapeType::NONE)) {
            sim_->bump_proj_world_epoch();
        }
    }
}

void Entity::place_now() {
    if (registry_ && !is_unit()) {
        registry_->coords_join(*this);
    }
    advance_coords();
    advance_coords();
}

void Entity::advance_coords() {
    placed_ = true;
    const bool last_changed =
        last_position_.x != position_.x || last_position_.y != position_.y ||
        last_position_.z != position_.z || last_orientation_.x != orientation_.x ||
        last_orientation_.y != orientation_.y || last_orientation_.z != orientation_.z ||
        last_orientation_.w != orientation_.w;
    last_position_ = position_;
    last_orientation_ = orientation_;
    const bool moved = position_.x != pending_position_.x || position_.y != pending_position_.y ||
                       position_.z != pending_position_.z;
    const bool turned =
        orientation_.x != pending_orientation_.x || orientation_.y != pending_orientation_.y ||
        orientation_.z != pending_orientation_.z || orientation_.w != pending_orientation_.w;
    position_ = pending_position_;
    orientation_ = pending_orientation_;
    if (turned || !aabb_cache_valid_) {
        update_world_aabb_cache();
    }
    if (registry_ && (moved || turned)) {
        registry_->notify_moved(*this, moved);
        if (is_prop()) {
            notify_prop_changed();
        }
    } else if (registry_ && last_changed && is_prop()) {
        notify_prop_changed();
    }
    if ((moved || turned) && sim_ && !sim_->destroying()) {
        sim_->on_entity_coords_advanced(*this);
    }
}

BonePose Entity::bone_local_transform(i32 bone) const {
    if (bone_data_ && bone_data_->is_valid(bone)) {
        BonePose local = inverse_moho(bone_data_->bones[static_cast<size_t>(bone)].inverse_bind);
        const f32 s = bone_data_->model_scale;
        local.position = {local.position.x * (s * scale_x_), local.position.y * (s * scale_y_),
                          local.position.z * (s * scale_z_)};
        return local;
    }
    if (bone == -1) {
        const CollisionShape& box = default_collision_shape_;
        return {{box.cx, box.cy, box.cz}, Quaternion{}};
    }
    return {};
}

BonePose Entity::bone_world_transform(i32 bone) const {
    if (bone < -1) {
        return {position_, orientation_};
    }
    return compose_moho(bone_local_transform(bone), {position_, orientation_});
}

void Entity::wake() {
    if (registry_ && walk_ == Walk::Parked) {
        registry_->wake(*this);
    }
}

void Entity::set_parent(EntityId pid, i32 pbone, i32 abone) {
    const bool parent_changed = parent_entity_id_ != pid;
    parent_entity_id_ = pid;
    parent_bone_ = pbone;
    attached_bone_ = abone;
    followed_parent_snap_ = kNotFollowed; // attaching is a jump
    wake();
    if (registry_ && is_prop()) notify_prop_changed();
    if (parent_changed && sim_ && !sim_->destroying()) {
        if (is_unit()) sim_->bump_target_world_epoch();
        if (!is_prop() &&
            (is_unit() || is_shield() || collision_shape_.type != CollisionShapeType::NONE)) {
            sim_->bump_proj_world_epoch();
        }
    }
}

void Entity::clear_parent() {
    const bool had_parent = static_cast<bool>(parent_entity_id_);
    parent_entity_id_ = EntityId();
    parent_bone_ = -1;
    attached_bone_ = -1;
    if (had_parent && registry_ && is_prop()) notify_prop_changed();
    if (had_parent && sim_ && !sim_->destroying()) {
        if (is_unit()) sim_->bump_target_world_epoch();
        if (!is_prop() &&
            (is_unit() || is_shield() || collision_shape_.type != CollisionShapeType::NONE)) {
            sim_->bump_proj_world_epoch();
        }
    }
}

void Entity::set_collision_shape(const CollisionShape& s) {
    collision_shape_ = s;
    shape_reach_ = collision_reach(s);
    update_world_aabb_cache();
    if (registry_) registry_->notify_collision_shape_changed(*this);
    if (sim_ && !sim_->destroying()) {
        sim_->on_entity_shape_changed(*this);
    }
}

void TextureScroller::set(const ScrollerSpec& s, Scroll& start, Scroll& end) {
    spec = s;
    if (spec.type == ScrollType::None) {
        end = start;
    } else if (spec.type == ScrollType::PingPong) {
        in_ping[0] = false;
        in_ping[1] = false;
        countdown[0] = 0;
        countdown[1] = 0;
    }
}

namespace {

Vector3 side_axis(const Quaternion& q) {
    return {1.0f - 2.0f * (q.y * q.y + q.z * q.z), 2.0f * (q.x * q.y + q.w * q.z),
            2.0f * (q.x * q.z - q.w * q.y)};
}

Vector3 forward_axis(const Quaternion& q) {
    return {2.0f * (q.x * q.z + q.w * q.y), 2.0f * (q.y * q.z - q.w * q.x),
            1.0f - 2.0f * (q.x * q.x + q.y * q.y)};
}

f32 forward_move(const Vector3& forward, const Vector3& now, const Vector3& before) {
    return forward.x * (now.x - before.x) + forward.y * (now.y - before.y) +
           forward.z * (now.z - before.z);
}

} // namespace

void TextureScroller::tick(const Vector3& position, const Quaternion& orientation, Scroll& start,
                           Scroll& end) {
    const Vector3 last = last_position;
    const Quaternion last_q = last_orientation;
    last_position = position;
    last_orientation = orientation;
    switch (spec.type) {
    case ScrollType::PingPong: {
        bool changed = false;
        for (int lane = 0; lane < 2; ++lane) {
            if (--countdown[lane] > 0) {
                continue;
            }
            changed = true;
            in_ping[lane] = !in_ping[lane];
            const f32 seconds = in_ping[lane] ? spec.ping_seconds[lane] : spec.pong_seconds[lane];
            countdown[lane] = static_cast<i32>(std::floor(seconds * 10.0f));
        }
        if (changed) {
            start = {in_ping[0] ? spec.ping.u : spec.pong.u,
                     in_ping[1] ? spec.ping.v : spec.pong.v};
            end = start;
        }
        return;
    }
    case ScrollType::Manual:
        start = end;
        end.u += spec.rate.u;
        end.v += spec.rate.v;
        return;
    case ScrollType::MotionDerived: {
        if (position.x == last.x && position.y == last.y && position.z == last.z) {
            return;
        }
        const Vector3 side = side_axis(orientation);
        const Vector3 last_side = side_axis(last_q);
        const Vector3 f = forward_axis(orientation);
        const Vector3 last_f = forward_axis(last_q);
        const Vector3 forward{(f.x + last_f.x) * 0.5f, (f.y + last_f.y) * 0.5f,
                              (f.z + last_f.z) * 0.5f};
        const f32 d = spec.side_dist;
        const f32 lead = forward_move(
            forward, {position.x + side.x * d, position.y + side.y * d, position.z + side.z * d},
            {last.x + last_side.x * d, last.y + last_side.y * d, last.z + last_side.z * d});
        const f32 trail = forward_move(
            forward, {position.x - side.x * d, position.y - side.y * d, position.z - side.z * d},
            {last.x - last_side.x * d, last.y - last_side.y * d, last.z - last_side.z * d});
        start = end;
        end.u += lead * spec.scroll_mult;
        end.v += trail * spec.scroll_mult;
        return;
    }
    case ScrollType::None: return;
    }
}

void Entity::change_scroller(const ScrollerSpec& spec) {
    if (!scroller_) {
        scroller_.emplace();
        scroller_->last_position = position_;
        scroller_->last_orientation = orientation_;
    }
    scroller_->set(spec, scroll_start_, scroll_end_);
    if (registry_ && is_prop()) {
        notify_prop_changed();
    }
}

} // namespace osc::sim
