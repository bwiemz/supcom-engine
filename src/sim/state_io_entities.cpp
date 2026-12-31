// The entities' state, and what they own (M208c-b; see state_io.hpp). Each
// class's fields in declaration order; a comment names each one left out,
// and why.

#include "sim/state_io.hpp"

#include "sim/anim_cache.hpp"
#include "sim/bone_cache.hpp"
#include "sim/category_expr.hpp"
#include "sim/collision.hpp"
#include "sim/manipulator.hpp"
#include "sim/navigator.hpp"
#include "sim/projectile.hpp"
#include "sim/prop.hpp"
#include "sim/shield.hpp"
#include "sim/sim_state.hpp"
#include "sim/transport_slots.hpp"
#include "sim/unit.hpp"
#include "sim/unit_command.hpp"
#include "sim/weapon.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <memory>
#include <unordered_set>

namespace osc::sim {

namespace {

// A snapshot is read only by the build that wrote it, so enums go as their
// values.
template <typename E> void enum8(StateWriter& w, E e) {
    w.u8v(static_cast<u8>(e));
}
template <typename E> E enum8(StateReader& r) {
    return static_cast<E>(r.u8v());
}

template <typename Set> void save_strings(StateWriter& w, const Set& set) {
    std::vector<std::string> sorted(set.begin(), set.end());
    std::sort(sorted.begin(), sorted.end());
    w.size(sorted.size());
    for (const auto& s : sorted) w.str(s);
}
template <typename Set> Set load_strings(StateReader& r) {
    Set set;
    const size_t n = r.size(4);
    for (size_t i = 0; i < n; ++i) set.insert(r.str());
    return set;
}

template <typename Map> void save_str_f64(StateWriter& w, const Map& map) {
    std::vector<std::pair<std::string, f64>> sorted(map.begin(), map.end());
    std::sort(sorted.begin(), sorted.end());
    w.size(sorted.size());
    for (const auto& [k, v] : sorted) {
        w.str(k);
        w.f64v(v);
    }
}
template <typename Map> Map load_str_f64(StateReader& r) {
    Map map;
    const size_t n = r.size(12);
    for (size_t i = 0; i < n; ++i) {
        std::string k = r.str();
        map[k] = r.f64v();
    }
    return map;
}

void save_i32_set(StateWriter& w, const std::unordered_set<i32>& set) {
    std::vector<i32> sorted(set.begin(), set.end());
    std::sort(sorted.begin(), sorted.end());
    w.size(sorted.size());
    for (i32 v : sorted) w.i32v(v);
}
std::unordered_set<i32> load_i32_set(StateReader& r) {
    std::unordered_set<i32> set;
    const size_t n = r.size(4);
    for (size_t i = 0; i < n; ++i) set.insert(r.i32v());
    return set;
}

void save_i32s(StateWriter& w, const std::vector<i32>& v) {
    w.size(v.size());
    for (i32 x : v) w.i32v(x);
}
std::vector<i32> load_i32s(StateReader& r) {
    std::vector<i32> v(r.size(4));
    for (i32& x : v) x = r.i32v();
    return v;
}

void save_poses(StateWriter& w, const std::vector<BonePose>& poses) {
    w.size(poses.size());
    for (const BonePose& p : poses) {
        w.vec3(p.position);
        w.quat(p.rotation);
    }
}
std::vector<BonePose> load_poses(StateReader& r) {
    std::vector<BonePose> poses(r.size(28));
    for (BonePose& p : poses) {
        p.position = r.vec3();
        p.rotation = r.quat();
    }
    return poses;
}

void save_bytes(StateWriter& w, const std::vector<u8>& v) {
    w.size(v.size());
    if (!v.empty()) w.raw(v.data(), v.size());
}
std::vector<u8> load_bytes(StateReader& r) {
    std::vector<u8> v(r.size());
    if (!v.empty()) r.raw(v.data(), v.size());
    return v;
}

void save_shape(StateWriter& w, const CollisionShape& s) {
    enum8(w, s.type);
    w.f32v(s.cx);
    w.f32v(s.cy);
    w.f32v(s.cz);
    w.f32v(s.sx);
    w.f32v(s.sy);
    w.f32v(s.sz);
}
CollisionShape load_shape(StateReader& r) {
    CollisionShape s;
    s.type = enum8<CollisionShapeType>(r);
    s.cx = r.f32v();
    s.cy = r.f32v();
    s.cz = r.f32v();
    s.sx = r.f32v();
    s.sy = r.f32v();
    s.sz = r.f32v();
    return s;
}

} // namespace

// ---------------------------------------------------------------- Entity

void StateIO::save(StateWriter& w, const Entity& e) {
    w.tag("ENTY");
    w.id(e.entity_id_);
    w.i32v(e.army_);
    w.vec3(e.position_);
    w.quat(e.orientation_);
    w.vec3(e.pending_position_);
    w.quat(e.pending_orientation_);
    w.vec3(e.last_position_);
    w.quat(e.last_orientation_);
    // placed_: every registered entity's
    enum8(w, e.walk_);
    w.u32v(e.stepped_tick_);
    w.u32v(e.snap_serial_);
    w.u32v(e.followed_parent_snap_);
    w.f32v(e.health_);
    w.f32v(e.max_health_);
    w.f32v(e.regen_rate_);
    w.f32v(e.fraction_complete_);
    w.f32v(e.footprint_size_x_);
    w.f32v(e.footprint_size_z_);
    w.b(e.destroyed_);
    w.str(e.blueprint_id_.str());
    w.i32v(e.lua_table_ref_);
    w.i32v(e.lua_position_ref_);
    w.size(e.ambient_sounds().size());
    for (const auto& a : e.ambient_sounds()) {
        w.str(a.name.str());
        w.str(a.bank.str());
        w.str(a.cue.str());
        w.str(a.lod_cutoff.str());
    }
    // bone_data_: from the bone cache (load_unit / load_prop)
    w.b(e.do_not_target_);
    w.b(e.reclaimable_);
    w.str(e.custom_name());
    w.str(e.strategic_underlay());
    w.f32v(e.scale_x_);
    w.f32v(e.scale_y_);
    w.f32v(e.scale_z_);
    enum8(w, e.viz_allies_);
    enum8(w, e.viz_enemies_);
    enum8(w, e.viz_focus_player_);
    enum8(w, e.viz_neutrals_);
    save_shape(w, e.collision_shape_);
    save_shape(w, e.default_collision_shape_);
    // cell_link_: its order (seq) and what it was filed by; its cells follow from its committed
    // transform, and mark is a gather's own
    w.u64v(e.cell_link_.seq);
    w.u64v(e.coord_seq_);
    w.u64v(e.coord_beat_);
    w.b(e.cell_link_.by_shape);
    w.str(e.mesh_override_
              .str()); // (mesh_changes_ isn't: the renderer's, whose meshes a load remakes)

    w.b(e.unselectable_);
    w.b(e.is_wreckage_);
    w.id(e.parent_entity_id_);
    w.i32v(e.parent_bone_);
    w.i32v(e.attached_bone_);
    w.vec3(e.parent_offset_);
    w.size(e.children().size());
    for (const ChildAttachment& c : e.children()) {
        w.id(c.entity_id);
        w.i32v(c.bone);
    }
    // grid_cell_x_, grid_cell_z_, prop_cell_, registry_, registry_seq_, in_dirty_coords_,
    // has_recon_entry_, recon_gone_queued_,
    // line_grid_gen_, line_grid_bucket_, line_grid_slot_, line_grid_owner_,
    // aabb_min_, aabb_max_, aabb_cache_valid_,
    // aabb_y_reliable_, ori_norm_fixed_, arms_noted_:
    // the registry's / recon's / collider-grid's transient bookkeeping, rebuilt on load
    // rare_ (Entity::Rare): its fields, each through its accessor
    w.b(e.script_destroy_notified_);
    w.b(e.script_owns_death_);
    w.b(e.is_collision_beam_);
    w.b(e.beam_enabled_);
    w.vec3(e.beam_endpoint());
    w.id(e.beam_launcher_id());
    w.i32v(e.beam_fx_ref());
    w.i32v(e.beam_setup().weapon);
    w.i32v(e.beam_setup().muzzle_bone);
    w.u32v(e.beam_setup().check_interval);
    w.u32v(e.beam_setup().check_clock);
    w.f32v(e.beam_setup().length);
    w.f32v(e.beam_setup().reached);
    w.b(e.scroller_.has_value());
    if (e.scroller_) {
        const TextureScroller& s = *e.scroller_;
        enum8(w, s.spec.type);
        w.f32v(s.spec.rate.u);
        w.f32v(s.spec.rate.v);
        for (int lane = 0; lane < 2; ++lane) {
            w.f32v(s.spec.ping_seconds[lane]);
            w.f32v(s.spec.pong_seconds[lane]);
            w.b(s.in_ping[lane]);
            w.i32v(s.countdown[lane]);
        }
        w.f32v(s.spec.ping.u);
        w.f32v(s.spec.ping.v);
        w.f32v(s.spec.pong.u);
        w.f32v(s.spec.pong.v);
        w.f32v(s.spec.side_dist);
        w.f32v(s.spec.scroll_mult);
        w.vec3(s.last_position);
        w.quat(s.last_orientation);
    }
    w.f32v(e.scroll_start_.u);
    w.f32v(e.scroll_start_.v);
    w.f32v(e.scroll_end_.u);
    w.f32v(e.scroll_end_.v);
}

void StateIO::load(StateReader& r, Entity& e) {
    r.tag("ENTY");
    e.entity_id_ = r.id();
    e.army_ = r.i32v();
    e.position_ = r.vec3();
    e.orientation_ = r.quat();
    e.pending_position_ = r.vec3();
    e.pending_orientation_ = r.quat();
    e.last_position_ = r.vec3();
    e.last_orientation_ = r.quat();
    e.placed_ = true;
    e.walk_ = enum8<Entity::Walk>(r);
    e.stepped_tick_ = r.u32v();
    e.snap_serial_ = r.u32v();
    e.followed_parent_snap_ = r.u32v();
    e.health_ = r.f32v();
    e.max_health_ = r.f32v();
    e.regen_rate_ = r.f32v();
    e.fraction_complete_ = r.f32v();
    e.footprint_size_x_ = r.f32v();
    e.footprint_size_z_ = r.f32v();
    e.destroyed_ = r.b();
    e.blueprint_id_ = InternedString(r.str());
    e.lua_table_ref_ = r.i32v();
    e.lua_position_ref_ = r.i32v();
    e.ambient_sounds_.reset();
    const size_t sounds = r.size(16);
    if (sounds > 0) e.ambient_sounds_.emplace().resize(sounds);
    for (size_t i = 0; i < sounds; ++i) {
        Entity::AmbientSound& a = (*e.ambient_sounds_)[i];
        a.name = r.str();
        a.bank = r.str();
        a.cue = r.str();
        a.lod_cutoff = r.str();
    }
    e.do_not_target_ = r.b();
    e.reclaimable_ = r.b();
    e.rare_.reset();
    if (const InternedString name(r.str()); !name.empty()) e.rare_to_set().custom_name = name;
    // ui_refresh_requests_ isn't saved: the selection's refresh only looks for a change in it
    if (const InternedString underlay(r.str()); !underlay.empty()) {
        e.rare_to_set().strategic_underlay = underlay;
    }
    e.scale_x_ = r.f32v();
    e.scale_y_ = r.f32v();
    e.scale_z_ = r.f32v();
    e.viz_allies_ = enum8<VizMode>(r);
    e.viz_enemies_ = enum8<VizMode>(r);
    e.viz_focus_player_ = enum8<VizMode>(r);
    e.viz_neutrals_ = enum8<VizMode>(r);
    e.collision_shape_ = load_shape(r);
    e.shape_reach_ = collision_reach(e.collision_shape_); // derived, not saved
    e.default_collision_shape_ = load_shape(r);
    e.cell_link_ = CellLink{};
    e.cell_link_.seq = r.u64v(); // linked in this order once all are loaded
    e.coord_seq_ = r.u64v();
    e.coord_beat_ = r.u64v();
    e.cell_link_.by_shape = r.b();
    e.mesh_override_ = InternedString(r.str());

    e.unselectable_ = r.b();
    e.is_wreckage_ = r.b();
    e.parent_entity_id_ = r.id();
    e.parent_bone_ = r.i32v();
    e.attached_bone_ = r.i32v();
    e.parent_offset_ = r.vec3();
    e.children_.reset();
    const size_t children = r.size(12);
    if (children > 0) e.children_.emplace().resize(children);
    for (size_t i = 0; i < children; ++i) {
        ChildAttachment& c = (*e.children_)[i];
        c.entity_id = r.id();
        c.bone = r.i32v();
    }
    e.script_destroy_notified_ = r.b();
    e.script_owns_death_ = r.b();
    e.is_collision_beam_ = r.b();
    e.beam_enabled_ = r.b();
    Entity::Rare beam;
    beam.beam_endpoint = r.vec3();
    beam.beam_launcher_id = r.id();
    beam.beam_fx_ref = r.i32v();
    beam.beam_setup.weapon = r.i32v();
    beam.beam_setup.muzzle_bone = r.i32v();
    beam.beam_setup.check_interval = r.u32v();
    beam.beam_setup.check_clock = r.u32v();
    beam.beam_setup.length = r.f32v();
    beam.beam_setup.reached = r.f32v();
    const Entity::Rare none;
    const bool any = beam.beam_launcher_id || beam.beam_fx_ref != none.beam_fx_ref ||
                     beam.beam_endpoint.x != 0.0f || beam.beam_endpoint.y != 0.0f ||
                     beam.beam_endpoint.z != 0.0f || beam.beam_setup != none.beam_setup;
    if (any) {
        Entity::Rare& kept = e.rare_to_set();
        beam.custom_name = kept.custom_name;
        beam.strategic_underlay = kept.strategic_underlay;
        kept = beam;
    }
    e.scroller_.reset();
    if (r.b()) {
        TextureScroller& s = e.scroller_.emplace();
        s.spec.type = enum8<ScrollType>(r);
        s.spec.rate.u = r.f32v();
        s.spec.rate.v = r.f32v();
        for (int lane = 0; lane < 2; ++lane) {
            s.spec.ping_seconds[lane] = r.f32v();
            s.spec.pong_seconds[lane] = r.f32v();
            s.in_ping[lane] = r.b();
            s.countdown[lane] = r.i32v();
        }
        s.spec.ping.u = r.f32v();
        s.spec.ping.v = r.f32v();
        s.spec.pong.u = r.f32v();
        s.spec.pong.v = r.f32v();
        s.spec.side_dist = r.f32v();
        s.spec.scroll_mult = r.f32v();
        s.last_position = r.vec3();
        s.last_orientation = r.quat();
    }
    e.scroll_start_.u = r.f32v();
    e.scroll_start_.v = r.f32v();
    e.scroll_end_.u = r.f32v();
    e.scroll_end_.v = r.f32v();
}

// --------------------------------------------------------------- Commands

void StateIO::save(StateWriter& w, const UnitCommand& c) {
    enum8(w, c.type);
    w.vec3(c.target_pos);
    w.id(c.target_id);
    w.str(c.blueprint_id);
    w.u32v(c.command_id);
    w.u32v(c.insert_before);
    w.u32v(c.serial);
    w.str(c.formation);
    w.b(c.has_facing);
    w.f32v(c.facing);
    w.b(c.form_move);
    w.f32v(c.speed_cap);
    w.b(c.formed);
    w.ids(c.unload_ids);
    w.str(c.script_args);
    w.u32v(c.task_serial);
    w.b(c.factory);
    w.b(c.from_factory);
    w.b(c.launched);
    w.b(c.started);
    w.b(c.approached);
    w.b(c.engaged);
    w.i32v(c.facing_clock);
    w.i32v(c.backoff_wait);
    w.vec3(c.goal_aim);
    w.f32v(c.site_skirt_x);
    w.f32v(c.site_skirt_z);
    w.b(c.site_cleared);
    w.b(c.prepared);
    w.b(c.reached);
    w.b(c.building);
    w.b(c.faced);
    w.id(c.rebuild_wreck_id);
    w.f32v(c.rebuild_bonus);
    w.id(c.clearing_prop_id);
    w.b(c.clearing_approached);
    w.b(c.end_walk);
    w.id(c.beacon_id);
    w.id(c.assigned_id);
    w.i32v(c.rolloff_wait);
    w.i32v(c.task_wait);
    enum8(w, c.assist_phase);
    w.i32v(c.site_tries);
    w.i32v(c.sacrifice_wait);
    w.i32v(c.count);
    w.i32v(c.max_count);
    w.u32v(c.work_order);
    w.ids(c.launch_queue);
    w.i32v(c.launch_wait);
    enum8(w, c.dock_phase);
    w.i32v(c.dock_wait);
    w.b(c.from_patrol);
    w.i32v(c.patrol_scan);
    w.i32v(c.handout_wait);
    w.b(c.guard_prepared);
    w.b(c.guard_ward_unfinished);
    w.b(c.guard_bound);
    w.b(c.silo_assist);
    w.ids(c.patrol_claimed);
    w.vec3(c.patrol_from);
    w.i32v(c.patrol_runs);
    w.b(c.patrol_moving);
    w.b(c.begun);
    w.b(c.from_guard);
    w.b(c.guard_returning);
    w.b(c.leash_armed);
    w.id(c.leash_anchor_id);
    w.vec3(c.leash_anchor_pos);
    w.b(c.form_attack);
    w.b(c.has_slot);
    w.b(c.formation_dropped);
    w.i32v(c.target_point);
    w.b(c.goal_prepared);
    w.vec3(c.prepared_goal);
    w.vec3(c.prepared_for);
    w.id(c.blip);
    w.u32v(c.coordinate_with);
    w.quat(c.orientation);
    enum8(w, c.fire_at.phase);
    w.i32v(c.fire_at.weapon);
    w.vec3(c.fire_at.target_pos);
    w.id(c.fire_at.target_id);
    w.id(c.fire_at.blip);
    w.i32v(c.fire_at.target_point);
}

void StateIO::load(StateReader& r, UnitCommand& c) {
    c.type = enum8<CommandType>(r);
    c.target_pos = r.vec3();
    c.target_id = r.id();
    c.blueprint_id = r.str();
    c.command_id = r.u32v();
    c.insert_before = r.u32v();
    c.serial = r.u32v();
    c.formation = r.str();
    c.has_facing = r.b();
    c.facing = r.f32v();
    c.form_move = r.b();
    c.speed_cap = r.f32v();
    c.formed = r.b();
    c.unload_ids = r.ids();
    c.script_args = r.str();
    c.task_serial = r.u32v();
    c.factory = r.b();
    c.from_factory = r.b();
    c.launched = r.b();
    c.started = r.b();
    c.approached = r.b();
    c.engaged = r.b();
    c.facing_clock = r.i32v();
    c.backoff_wait = r.i32v();
    c.goal_aim = r.vec3();
    c.site_skirt_x = r.f32v();
    c.site_skirt_z = r.f32v();
    c.site_cleared = r.b();
    c.prepared = r.b();
    c.reached = r.b();
    c.building = r.b();
    c.faced = r.b();
    c.rebuild_wreck_id = r.id();
    c.rebuild_bonus = r.f32v();
    c.clearing_prop_id = r.id();
    c.clearing_approached = r.b();
    c.end_walk = r.b();
    c.beacon_id = r.id();
    c.assigned_id = r.id();
    c.rolloff_wait = r.i32v();
    c.task_wait = r.i32v();
    c.assist_phase = enum8<AssistPhase>(r);
    c.site_tries = r.i32v();
    c.sacrifice_wait = r.i32v();
    c.count = r.i32v();
    c.max_count = r.i32v();
    c.work_order = r.u32v();
    c.launch_queue = r.ids();
    c.launch_wait = r.i32v();
    c.dock_phase = enum8<DockPhase>(r);
    c.dock_wait = r.i32v();
    c.from_patrol = r.b();
    c.patrol_scan = r.i32v();
    c.handout_wait = r.i32v();
    c.guard_prepared = r.b();
    c.guard_ward_unfinished = r.b();
    c.guard_bound = r.b();
    c.silo_assist = r.b();
    c.patrol_claimed = r.ids();
    c.patrol_from = r.vec3();
    c.patrol_runs = r.i32v();
    c.patrol_moving = r.b();
    c.begun = r.b();
    c.from_guard = r.b();
    c.guard_returning = r.b();
    c.leash_armed = r.b();
    c.leash_anchor_id = r.id();
    c.leash_anchor_pos = r.vec3();
    c.form_attack = r.b();
    c.has_slot = r.b();
    c.formation_dropped = r.b();
    c.target_point = r.i32v();
    c.goal_prepared = r.b();
    c.prepared_goal = r.vec3();
    c.prepared_for = r.vec3();
    c.blip = r.id();
    c.coordinate_with = r.u32v();
    c.orientation = r.quat();
    c.fire_at.phase = enum8<FireAtPhase>(r);
    c.fire_at.weapon = r.i32v();
    c.fire_at.target_pos = r.vec3();
    c.fire_at.target_id = r.id();
    c.fire_at.blip = r.id();
    c.fire_at.target_point = r.i32v();
}

// ------------------------------------------------------------- Navigator

void StateIO::save(StateWriter& w, const Navigator& n) {
    // sim_: set by the unit's load
    w.vec3(n.goal_);
    enum8(w, n.status_);
    w.b(n.ended_);
    w.b(n.speed_through_goal_);
    w.vec3(n.air_hold_);
    w.b(n.air_hold_set_);
    w.vec3(n.air_goal_);
    w.size(n.waypoints_.size());
    for (const Vector3& p : n.waypoints_) w.vec3(p);
    w.u64v(n.waypoint_index_);
    w.f32v(n.best_dist_);
    w.i32v(n.stalled_);
    w.id(n.collision_.other);
    w.i32v(n.collision_.tick);
    w.vec3(n.collision_.at);
    w.i32v(n.next_check_);
    w.b(n.sidestep_);
    w.u64v(n.sidestep_index_);
    w.i32v(n.hold_ticks_);
    w.id(n.held_for_);
    enum8(w, n.gear_);
    w.b(n.backup_);
    w.vec3(n.gear_target_);
    w.b(n.gear_fresh_);
    w.b(n.has_failed_request_);
    w.vec3(n.failed_goal_);
    w.vec3(n.failed_from_);
    w.i32v(n.suppressed_requests_);
    // Moho pathing (roadmap item 4c-2c)
    save(w, n.moho_);
    w.b(n.moho_pending_);
    w.b(n.moho_active_);
    w.b(n.moho_steering_);
    w.b(n.moho_regoal_);
    w.b(n.through_target_);
    w.b(n.force_top_speed_);
    w.b(n.top_speed_calc2_);
    w.i32v(n.moho_waypoint_cell_.x);
    w.i32v(n.moho_waypoint_cell_.z);
    w.vec3(n.last_pos_);
    w.str(n.moho_layer_);
    w.f32v(n.moho_draft_);
    w.b(n.moho_amphibious_);
    w.i32v(n.moho_square_.x0);
    w.i32v(n.moho_square_.z0);
    w.i32v(n.moho_square_.x1);
    w.i32v(n.moho_square_.z1);
    w.b(n.moho_square_set_);
    // prepare_memo_: a cache of prepare_move's search, not saved (a loaded one searches again)
    save(w, n.spline_);
    w.b(n.has_spline_);
    w.b(n.waypoint_refresh_);
    w.vec3(n.steer_dest_);
    w.b(n.steer_dest_set_);
    w.vec3(n.avoid_target_);
    w.vec3(n.motion_node_.position);
    w.vec3(n.motion_node_.direction);
    w.b(n.motion_node_set_);
    w.b(n.motion_node_stops_);
    w.b(n.drove_moho_);
    w.u8v(n.collision_.type);
    w.b(n.steer_paused_);
    // steer_epoch_, spline_epoch_: transient mutation epochs for parallel check_moho validation.
}

void StateIO::load(StateReader& r, Navigator& n, SimState& sim, i32 army) {
    n.goal_ = r.vec3();
    n.status_ = enum8<Navigator::Status>(r);
    n.ended_ = r.b();
    n.speed_through_goal_ = r.b();
    n.air_hold_ = r.vec3();
    n.air_hold_set_ = r.b();
    n.air_goal_ = r.vec3();
    n.waypoints_.resize(r.size(12));
    for (Vector3& p : n.waypoints_) p = r.vec3();
    n.waypoint_index_ = static_cast<size_t>(r.u64v());
    n.best_dist_ = r.f32v();
    n.stalled_ = r.i32v();
    n.collision_.other = r.id();
    n.collision_.tick = r.i32v();
    n.collision_.at = r.vec3();
    n.next_check_ = r.i32v();
    n.sidestep_ = r.b();
    n.sidestep_index_ = static_cast<size_t>(r.u64v());
    n.hold_ticks_ = r.i32v();
    n.held_for_ = r.id();
    n.gear_ = enum8<Navigator::Gear>(r);
    n.backup_ = r.b();
    n.gear_target_ = r.vec3();
    n.gear_fresh_ = r.b();
    n.has_failed_request_ = r.b();
    n.failed_goal_ = r.vec3();
    n.failed_from_ = r.vec3();
    n.suppressed_requests_ = r.i32v();
    load(r, n.moho_, sim, army);
    n.moho_pending_ = r.b();
    n.moho_active_ = r.b();
    n.moho_steering_ = r.b();
    n.moho_regoal_ = r.b();
    n.through_target_ = r.b();
    n.force_top_speed_ = r.b();
    n.top_speed_calc2_ = r.b();
    n.moho_waypoint_cell_.x = r.i32v();
    n.moho_waypoint_cell_.z = r.i32v();
    n.last_pos_ = r.vec3();
    n.moho_layer_ = r.str();
    n.moho_draft_ = r.f32v();
    n.moho_amphibious_ = r.b();
    n.moho_square_.x0 = r.i32v();
    n.moho_square_.z0 = r.i32v();
    n.moho_square_.x1 = r.i32v();
    n.moho_square_.z1 = r.i32v();
    n.moho_square_set_ = r.b();
    load(r, n.spline_);
    n.has_spline_ = r.b();
    n.waypoint_refresh_ = r.b();
    n.steer_dest_ = r.vec3();
    n.steer_dest_set_ = r.b();
    n.avoid_target_ = r.vec3();
    n.motion_node_.position = r.vec3();
    n.motion_node_.direction = r.vec3();
    n.motion_node_set_ = r.b();
    n.motion_node_stops_ = r.b();
    n.drove_moho_ = r.b();
    n.collision_.type = r.u8v();
    n.steer_paused_ = r.b();
}

// ------------------------------------------------------ Category rules

void StateIO::save(StateWriter& w, const CategoryExpr& c) {
    // terms_: shared among all that spell the same (CategoryExpr::shared); a CategoryList's
    // rules_, likewise, are written one by one. Term's id is its name's, interned again on a load.
    w.size(c.terms().size());
    for (const CategoryExpr::Term& term : c.terms()) {
        enum8(w, term.op);
        w.str(term.name);
    }
}

void StateIO::load(StateReader& r, CategoryExpr& c) {
    std::vector<CategoryExpr::Term> terms(r.size(5));
    for (CategoryExpr::Term& term : terms) {
        term.op = enum8<CategoryExpr::Op>(r);
        term.name = r.str();
        // The id: interned from the name (the ids are this process's)
        if (term.op == CategoryExpr::Op::Name) term.id = CategoryIds::intern(term.name);
    }
    c = {};
    if (terms.empty()) return;
    std::optional<CategoryExpr> rule = CategoryExpr::from_terms(std::move(terms));
    if (!rule) return r.fail("a malformed category rule");
    c = std::move(*rule).shared();
}

// ----------------------------------------------------------------- Weapon

void StateIO::save(StateWriter& w, const Weapon& wp) {
    // target_priorities_version_, cached_muzzle_bd_, cached_muzzle_bone_idx_,
    // cached_fire_control_, cached_fc_manip_ver_, cached_fc_label_,
    // cached_aims_manip_ver_, cached_aims_, cached_aim_count_, cached_aim_overflow_:
    // transient caches/versions.
    w.tag("WEAP");
    w.str(wp.label.str());
    w.f32v(wp.max_range);
    w.f32v(wp.min_range);
    w.f32v(wp.rate_of_fire);
    w.f32v(wp.damage);
    w.f32v(wp.damage_radius);
    w.str(wp.damage_type.str());
    w.f32v(wp.muzzle_velocity);
    w.f32v(wp.projectile_lifetime);
    w.f32v(wp.projectile_lifetime_multiplier);
    enum8(w, wp.ballistic_arc);
    w.b(wp.lead_target);
    w.f32v(wp.muzzle_velocity_reduce_distance);
    w.f32v(wp.muzzle_velocity_random);
    w.b(wp.use_firing_solution);
    w.b(wp.projectile_physics.has_value());
    if (wp.projectile_physics) {
        w.b(wp.projectile_physics->track_target);
        w.b(wp.projectile_physics->use_gravity);
        w.f32v(wp.projectile_physics->max_speed);
        w.b(wp.projectile_physics->straight_down);
    }
    w.b(wp.fire_on_death);
    w.b(wp.dummy);
    w.b(wp.manual_fire);
    w.b(wp.counted_projectile);
    w.b(wp.nuke_weapon);
    w.i32v(wp.max_projectile_storage);
    w.b(wp.targets_projectiles);
    w.b(wp.overcharge);
    w.b(wp.ignores_ally);
    w.b(wp.beam);
    w.f32v(wp.max_beam_length);
    w.str(wp.muzzle_bone_name.str());
    w.f32v(wp.firing_randomness);
    w.u8v(wp.fire_target_layer_caps);
    w.f32v(wp.max_height_diff);
    w.f32v(wp.firing_tolerance);
    w.f32v(wp.tracking_radius);
    w.f32v(wp.heading_arc_center);
    w.f32v(wp.heading_arc_range);
    w.b(wp.slaved_to_body);
    w.f32v(wp.slaved_arc_range);
    w.b(wp.turreted);
    w.i32v(wp.aim_bone);
    w.str(wp.projectile_bp_id.str());
    w.str(wp.fire_control_label.str());
    w.b(wp.need_compute_bomb_drop);
    w.b(wp.auto_initiate_attack_command);
    w.b(wp.need_prep);
    w.f32v(wp.bomb_drop_threshold);
    w.size(wp.target_priorities.size());
    for (const CategoryExpr& c : wp.target_priorities) save(w, c);
    save(w, wp.restrict_disallow);
    save(w, wp.restrict_only_allow);
    w.b(wp.above_water_targets_only);
    w.b(wp.below_water_targets_only);
    w.b(wp.ignore_if_disabled);
    w.b(wp.yaw_only_on_target);
    w.b(wp.aims_straight_on_disable);
    w.b(wp.above_water_fire_only);
    w.b(wp.always_recheck_target);
    w.b(wp.prefers_primary_weapon_target);
    w.b(wp.stop_on_primary_weapon_busy);
    w.b(wp.retarget_on_miss);
    w.u32v(wp.target_check_period);
    w.i32v(wp.aim_reset_ticks);
    w.b(wp.cannot_attack_ground);
    w.i32v(wp.attack_ground_tries);
    w.i32v(wp.weapon_priorities_ref);
    w.i32v(wp.blueprint_ref);
    w.i32v(wp.lua_table_ref);
    w.b(wp.script_class);
    w.i32v(wp.weapon_index);
    w.id(wp.owner_entity_id);
    w.id(wp.target_entity_id);
    w.i32v(wp.aim_spot);
    w.id(wp.aim_spot_target);
    w.id(wp.target_blip);
    w.b(wp.has_ground_target);
    w.vec3(wp.ground_target);
    w.b(wp.ground_from_order);
    w.u32v(wp.shots_at_target);
    w.b(wp.last_order_point.has_value());
    w.vec3(wp.last_order_point.value_or(Vector3{}));
    w.b(wp.enabled);
    w.u32v(wp.fire_clock);
    w.u32v(wp.target_check_clock);
    w.i32v(wp.retarget_misses);
    w.i32v(wp.retarget_cooldown);
    w.size(wp.blacklist.size());
    for (const auto& [id, changes] : wp.blacklist) {
        w.id(id);
        w.i32v(changes);
    }
    w.b(wp.target_held);
    w.id(wp.shooter_of);
    w.vec3(wp.aiming_at);
    w.id(wp.blip_lane_mark.entity);
    w.b(wp.blip_lane_mark.ground);
    w.vec3(wp.blip_lane_mark.point);
    w.b(wp.blip_lane_mark.held);
    w.id(wp.blip_lane_mark.blip);
}

void StateIO::load(StateReader& r, Weapon& wp) {
    r.tag("WEAP");
    wp.label = r.str();
    wp.max_range = r.f32v();
    wp.min_range = r.f32v();
    wp.rate_of_fire = r.f32v();
    wp.damage = r.f32v();
    wp.damage_radius = r.f32v();
    wp.damage_type = r.str();
    wp.muzzle_velocity = r.f32v();
    wp.projectile_lifetime = r.f32v();
    wp.projectile_lifetime_multiplier = r.f32v();
    wp.ballistic_arc = enum8<Weapon::Arc>(r);
    wp.lead_target = r.b();
    wp.muzzle_velocity_reduce_distance = r.f32v();
    wp.muzzle_velocity_random = r.f32v();
    wp.use_firing_solution = r.b();
    wp.projectile_physics.reset();
    if (r.b()) {
        Weapon::ProjectilePhysics physics;
        physics.track_target = r.b();
        physics.use_gravity = r.b();
        physics.max_speed = r.f32v();
        physics.straight_down = r.b();
        wp.projectile_physics = physics;
    }
    wp.fire_on_death = r.b();
    wp.dummy = r.b();
    wp.manual_fire = r.b();
    wp.counted_projectile = r.b();
    wp.nuke_weapon = r.b();
    wp.max_projectile_storage = r.i32v();
    wp.targets_projectiles = r.b();
    wp.overcharge = r.b();
    wp.ignores_ally = r.b();
    wp.beam = r.b();
    wp.max_beam_length = r.f32v();
    wp.muzzle_bone_name = r.str();
    wp.firing_randomness = r.f32v();
    wp.fire_target_layer_caps = r.u8v();
    wp.max_height_diff = r.f32v();
    wp.firing_tolerance = r.f32v();
    wp.tracking_radius = r.f32v();
    wp.heading_arc_center = r.f32v();
    wp.heading_arc_range = r.f32v();
    wp.slaved_to_body = r.b();
    wp.slaved_arc_range = r.f32v();
    wp.turreted = r.b();
    wp.aim_bone = r.i32v();
    wp.projectile_bp_id = r.str();
    wp.fire_control_label = r.str();
    wp.need_compute_bomb_drop = r.b();
    wp.auto_initiate_attack_command = r.b();
    wp.need_prep = r.b();
    wp.bomb_drop_threshold = r.f32v();
    std::vector<CategoryExpr> priorities(r.size(5));
    for (CategoryExpr& c : priorities) load(r, c);
    wp.target_priorities = CategoryList(std::move(priorities));
    wp.note_target_priorities_changed();
    load(r, wp.restrict_disallow);
    load(r, wp.restrict_only_allow);
    wp.above_water_targets_only = r.b();
    wp.below_water_targets_only = r.b();
    wp.ignore_if_disabled = r.b();
    wp.yaw_only_on_target = r.b();
    wp.aims_straight_on_disable = r.b();
    wp.above_water_fire_only = r.b();
    wp.always_recheck_target = r.b();
    wp.prefers_primary_weapon_target = r.b();
    wp.stop_on_primary_weapon_busy = r.b();
    wp.retarget_on_miss = r.b();
    wp.target_check_period = r.u32v();
    wp.aim_reset_ticks = r.i32v();
    wp.cannot_attack_ground = r.b();
    wp.attack_ground_tries = r.i32v();
    wp.weapon_priorities_ref = r.i32v();
    wp.blueprint_ref = r.i32v();
    wp.lua_table_ref = r.i32v();
    wp.script_class = r.b();
    wp.weapon_index = r.i32v();
    wp.owner_entity_id = r.id();
    wp.target_entity_id = r.id();
    wp.aim_spot = r.i32v();
    wp.aim_spot_target = r.id();
    wp.target_blip = r.id();
    wp.has_ground_target = r.b();
    wp.ground_target = r.vec3();
    wp.ground_from_order = r.b();
    wp.shots_at_target = r.u32v();
    const bool has_order_point = r.b();
    const Vector3 order_point = r.vec3();
    wp.last_order_point = has_order_point ? std::optional<Vector3>(order_point) : std::nullopt;
    wp.enabled = r.b();
    wp.fire_clock = r.u32v();
    wp.target_check_clock = r.u32v();
    wp.retarget_misses = r.i32v();
    wp.retarget_cooldown = r.i32v();
    wp.blacklist.resize(r.size(12));
    for (auto& [id, changes] : wp.blacklist) {
        id = r.id();
        changes = r.i32v();
    }
    wp.target_held = r.b();
    wp.shooter_of = r.id();
    wp.aiming_at = r.vec3();
    wp.blip_lane_mark.entity = r.id();
    wp.blip_lane_mark.ground = r.b();
    wp.blip_lane_mark.point = r.vec3();
    wp.blip_lane_mark.held = r.b();
    wp.blip_lane_mark.blip = r.id();
}

// ----------------------------------------------------------- Manipulators

void StateIO::save(StateWriter& w, const Manipulator& m) {
    w.tag("MANP");
    const Manipulator::Kind kind = m.kind_;
    enum8(w, kind);
    // Waitable, then Manipulator (owner_: the unit loading it; kind_: written above)
    w.size(m.waiters_.size());
    for (const Waitable::Waiter& wt : m.waiters_) {
        w.i32v(wt.ref);
        w.u64v(wt.serial);
    }
    w.i32v(m.bone_index_);
    w.i32v(m.precedence_);
    w.b(m.enabled_);
    w.b(m.destroyed_);
    w.i32v(m.lua_table_ref_);
    switch (kind) {
    case Manipulator::Kind::Rotate: {
        const auto& x = static_cast<const RotateManipulator&>(m);
        w.vec3(x.axis_);
        w.f32v(x.current_angle_);
        w.f32v(x.goal_angle_);
        w.f32v(x.speed_);
        w.f32v(x.target_speed_);
        w.f32v(x.accel_);
        w.b(x.has_goal_);
        w.b(x.spin_down_);
        w.b(x.signaled_);
        break;
    }
    case Manipulator::Kind::Anim: {
        const auto& x = static_cast<const AnimManipulator&>(m);
        w.str(x.current_anim_);
        w.f32v(x.rate_);
        w.f32v(x.time_);
        w.f32v(x.duration_);
        w.b(x.looping_);
        w.b(x.directional_);
        w.b(x.motion_scaled_);
        w.b(x.signaled_);
        w.b(x.overwrite_);
        w.b(x.disable_on_signal_);
        // sca_data_: from the animation cache, if the play found it
        w.b(x.sca_data_ != nullptr);
        save_i32s(w, x.sca_to_scm_map_);
        save_i32_set(w, x.disabled_bones_);
        w.f32v(x.blend_time_);
        w.f32v(x.blend_remaining_);
        save_poses(w, x.last_);
        save_bytes(w, x.last_set_);
        save_poses(w, x.blend_from_);
        save_bytes(w, x.blend_from_set_);
        break;
    }
    case Manipulator::Kind::Slide: {
        const auto& x = static_cast<const SlideManipulator&>(m);
        w.vec3(x.current_);
        w.vec3(x.goal_);
        w.f32v(x.speed_);
        w.f32v(x.current_speed_);
        w.f32v(x.acceleration_);
        w.f32v(x.deceleration_);
        w.b(x.world_units_);
        w.b(x.signaled_);
        break;
    }
    case Manipulator::Kind::Aim: {
        const auto& x = static_cast<const AimManipulator&>(m);
        w.i32v(x.yaw_bone_);
        w.i32v(x.pitch_bone_);
        w.i32v(x.muzzle_bone_);
        w.i32v(x.weapon_index_);
        w.str(x.label_.str());
        w.f32v(x.heading_);
        w.f32v(x.pitch_);
        w.f32v(x.yaw_min_);
        w.f32v(x.yaw_max_);
        w.f32v(x.yaw_speed_);
        w.f32v(x.pitch_min_);
        w.f32v(x.pitch_max_);
        w.f32v(x.pitch_speed_);
        w.i32v(x.reset_pose_ticks_);
        w.f32v(x.aim_heading_offset_);
        w.vec3(x.target_);
        w.f32v(x.tolerance_);
        w.i32v(x.reset_ticks_);
        w.b(x.has_target_);
        w.b(x.target_gone_);
        w.b(x.weapon_aims_);
        w.b(x.on_target_);
        w.b(x.builder_arm_);
        w.b(x.tracking_);
        // told_tracking_: told within its tick; alone_: rebuild_manipulator_flags'
        w.vec3(x.aim_from_);
        w.vec3(x.aim_forward_);
        w.b(x.yaw_only_on_target_);
        w.b(x.aims_straight_on_disable_);
        w.b(x.pitch_led_);
        // direction_, turns_in_pose_: within a tick; settled_: the next turn finds it again;
        // noted_ahead_, ahead_from_, ahead_forward_: a look ahead, made again when it is wanted
        break;
    }
    case Manipulator::Kind::Slaver: {
        const auto& x = static_cast<const SlaverManipulator&>(m);
        w.i32v(x.slave_bone_);
        w.i32v(x.master_bone_);
        w.quat(x.master_turn_);
        w.quat(x.current_);
        w.f32v(x.max_rate_rad_);
        w.b(x.at_goal_);
        break;
    }
    case Manipulator::Kind::CollisionDetector: {
        const auto& x = static_cast<const CollisionDetectorManipulator&>(m);
        w.size(x.watched_.size());
        for (const auto& watch : x.watched_) {
            w.i32v(watch.bone);
            w.b(watch.below_foot_height);
            w.b(watch.below_surface);
        }
        w.b(x.terrain_check_);
        break;
    }
    case Manipulator::Kind::FootPlant: {
        const auto& x = static_cast<const FootPlantManipulator&>(m);
        w.i32v(x.foot_bone_);
        w.i32v(x.knee_bone_);
        w.i32v(x.hip_bone_);
        w.b(x.straight_legs_);
        w.f32v(x.max_foot_fall_);
        break;
    }
    case Manipulator::Kind::Storage: {
        const auto& x = static_cast<const StorageManipulator&>(m); // sim_: the loading sim
        w.b(x.mass_);
        w.vec3(x.empty_);
        w.vec3(x.full_);
        w.vec3(x.current_);
        break;
    }
    case Manipulator::Kind::Thrust: {
        const auto& x = static_cast<const ThrustManipulator&>(m);
        w.vec3(x.cap_min_);
        w.vec3(x.cap_max_);
        w.f32v(x.turn_force_mult_);
        w.f32v(x.turn_speed_);
        w.vec3(x.rest_);
        w.quat(x.orientation_);
        w.vec3(x.force_);
        w.vec3(x.last_velocity_);
        w.b(x.has_last_velocity_);
        break;
    }
    case Manipulator::Kind::BoneEntity: {
        const auto& x = static_cast<const BoneEntityManipulator&>(m); // sim_: the loading sim
        w.id(x.target_id_);
        w.i32v(x.target_bone_);
        break;
    }
    }
}

std::unique_ptr<Manipulator> StateIO::load_manipulator(StateReader& r, Unit& owner, SimState& sim) {
    r.tag("MANP");
    const auto kind = enum8<Manipulator::Kind>(r);
    const size_t waiter_count = r.size(12);
    std::vector<Waitable::Waiter> waiters;
    waiters.reserve(waiter_count);
    for (size_t wi = 0; wi < waiter_count && r.ok(); ++wi) {
        Waitable::Waiter wt;
        wt.ref = r.i32v();
        wt.serial = r.u64v();
        waiters.push_back(wt);
    }
    const i32 bone = r.i32v();
    const i32 precedence = r.i32v();
    const bool enabled = r.b();
    const bool destroyed = r.b();
    const int table_ref = r.i32v();
    std::unique_ptr<Manipulator> m;
    switch (kind) {
    case Manipulator::Kind::Rotate: {
        auto x = std::make_unique<RotateManipulator>();
        x->axis_ = r.vec3();
        x->current_angle_ = r.f32v();
        x->goal_angle_ = r.f32v();
        x->speed_ = r.f32v();
        x->target_speed_ = r.f32v();
        x->accel_ = r.f32v();
        x->has_goal_ = r.b();
        x->spin_down_ = r.b();
        x->signaled_ = r.b();
        m = std::move(x);
        break;
    }
    case Manipulator::Kind::Anim: {
        auto x = std::make_unique<AnimManipulator>();
        x->current_anim_ = r.str();
        x->rate_ = r.f32v();
        x->time_ = r.f32v();
        x->duration_ = r.f32v();
        x->looping_ = r.b();
        x->directional_ = r.b();
        x->motion_scaled_ = r.b();
        x->signaled_ = r.b();
        x->overwrite_ = r.b();
        x->disable_on_signal_ = r.b();
        if (r.b()) {
            x->sca_data_ = sim.anim_cache() ? sim.anim_cache()->get(x->current_anim_) : nullptr;
            if (!x->sca_data_) r.fail("an animation that no longer loads: " + x->current_anim_);
        }
        x->sca_to_scm_map_ = load_i32s(r);
        x->disabled_bones_ = load_i32_set(r);
        x->blend_time_ = r.f32v();
        x->blend_remaining_ = r.f32v();
        x->last_ = load_poses(r);
        x->last_set_ = load_bytes(r);
        x->blend_from_ = load_poses(r);
        x->blend_from_set_ = load_bytes(r);
        m = std::move(x);
        break;
    }
    case Manipulator::Kind::Slide: {
        auto x = std::make_unique<SlideManipulator>();
        x->current_ = r.vec3();
        x->goal_ = r.vec3();
        x->speed_ = r.f32v();
        x->current_speed_ = r.f32v();
        x->acceleration_ = r.f32v();
        x->deceleration_ = r.f32v();
        x->world_units_ = r.b();
        x->signaled_ = r.b();
        m = std::move(x);
        break;
    }
    case Manipulator::Kind::Aim: {
        auto x = std::make_unique<AimManipulator>();
        x->yaw_bone_ = r.i32v();
        x->pitch_bone_ = r.i32v();
        x->muzzle_bone_ = r.i32v();
        x->weapon_index_ = r.i32v();
        x->label_ = r.str();
        x->heading_ = r.f32v();
        x->pitch_ = r.f32v();
        x->yaw_min_ = r.f32v();
        x->yaw_max_ = r.f32v();
        x->yaw_speed_ = r.f32v();
        x->pitch_min_ = r.f32v();
        x->pitch_max_ = r.f32v();
        x->pitch_speed_ = r.f32v();
        x->reset_pose_ticks_ = r.i32v();
        x->aim_heading_offset_ = r.f32v();
        x->target_ = r.vec3();
        x->tolerance_ = r.f32v();
        x->reset_ticks_ = r.i32v();
        x->has_target_ = r.b();
        x->target_gone_ = r.b();
        x->weapon_aims_ = r.b();
        x->on_target_ = r.b();
        x->builder_arm_ = r.b();
        x->tracking_ = r.b();
        x->told_tracking_ = x->tracking_;
        x->aim_from_ = r.vec3();
        x->aim_forward_ = r.vec3();
        x->yaw_only_on_target_ = r.b();
        x->aims_straight_on_disable_ = r.b();
        x->pitch_led_ = r.b();
        m = std::move(x);
        break;
    }
    case Manipulator::Kind::Slaver: {
        auto x = std::make_unique<SlaverManipulator>();
        x->slave_bone_ = r.i32v();
        x->master_bone_ = r.i32v();
        x->master_turn_ = r.quat();
        x->current_ = r.quat();
        x->max_rate_rad_ = r.f32v();
        x->at_goal_ = r.b();
        m = std::move(x);
        break;
    }
    case Manipulator::Kind::CollisionDetector: {
        auto x = std::make_unique<CollisionDetectorManipulator>();
        x->watched_.resize(r.size(6));
        for (auto& watch : x->watched_) {
            watch.bone = r.i32v();
            watch.below_foot_height = r.b();
            watch.below_surface = r.b();
        }
        x->terrain_check_ = r.b();
        m = std::move(x);
        break;
    }
    case Manipulator::Kind::FootPlant: {
        auto x = std::make_unique<FootPlantManipulator>();
        x->foot_bone_ = r.i32v();
        x->knee_bone_ = r.i32v();
        x->hip_bone_ = r.i32v();
        x->straight_legs_ = r.b();
        x->max_foot_fall_ = r.f32v();
        m = std::move(x);
        break;
    }
    case Manipulator::Kind::Storage: {
        const bool mass = r.b();
        const Vector3 empty = r.vec3();
        const Vector3 full = r.vec3();
        auto x = std::make_unique<StorageManipulator>(&sim, mass, empty, full);
        x->current_ = r.vec3();
        m = std::move(x);
        break;
    }
    case Manipulator::Kind::Thrust: {
        auto x = std::make_unique<ThrustManipulator>();
        x->cap_min_ = r.vec3();
        x->cap_max_ = r.vec3();
        x->turn_force_mult_ = r.f32v();
        x->turn_speed_ = r.f32v();
        x->rest_ = r.vec3();
        x->orientation_ = r.quat();
        x->force_ = r.vec3();
        x->last_velocity_ = r.vec3();
        x->has_last_velocity_ = r.b();
        m = std::move(x);
        break;
    }
    case Manipulator::Kind::BoneEntity: {
        const EntityId target = r.id();
        const i32 target_bone = r.i32v();
        m = std::make_unique<BoneEntityManipulator>(&sim, target, target_bone);
        break;
    }
    default: r.fail("a manipulator of an unknown kind"); return nullptr;
    }
    m->waiters_ = std::move(waiters);
    m->owner_ = &owner;
    m->bone_index_ = bone;
    m->precedence_ = precedence;
    m->enabled_ = enabled;
    m->destroyed_ = destroyed;
    m->lua_table_ref_ = table_ref;
    return m;
}

// ------------------------------------------------------------------- Unit

void StateIO::save(StateWriter& w, const Unit& u) {
    save(w, static_cast<const Entity&>(u));
    w.tag("UNIT");
    w.str(u.unit_id_.str());
    w.str(u.armor_type_.str());
    w.f32v(u.build_rate_);
    w.f32v(u.cap_cost_);
    w.f32v(u.max_build_distance_);
    w.f32v(u.guard_scan_radius_);
    w.b(u.near_enemies_ != nullptr);
    if (u.near_enemies_) {
        w.u32v(u.near_enemies_->looked_at);
        w.size(u.near_enemies_->ids.size());
        for (const EntityId id : u.near_enemies_->ids) w.id(id);
    }
    w.b(u.need_unpack_);
    w.b(u.need_to_face_target_to_build_);
    w.f32v(u.guard_return_radius_);
    w.f32v(u.attack_angle_);
    w.b(u.slaved_turning_);
    w.vec3(u.attack_facing_);
    w.b(u.turned_in_place_);
    w.str(u.layer_.str());
    w.str(u.motion_type_.str());
    w.f32v(u.layer_change_offset_);
    w.f32v(u.layer_transition_duration_);
    const Unit::MotionFxCold default_fx{};
    const Unit::MotionFxCold& fx = u.motion_fx_ ? *u.motion_fx_ : default_fx;
    w.f32v(fx.layer_transition_ticks);
    w.vec3(fx.layer_transition_from);
    w.quat(fx.layer_transition_from_facing);
    w.vec3(fx.layer_transition_to);
    w.quat(fx.layer_transition_to_facing);
    w.vec3(fx.layer_transition_step);
    w.u8v(u.terrain_type_);
    if (u.structure_cold_) {
        w.size(u.structure_cold_->raised_platforms.size());
        for (f32 v : u.structure_cold_->raised_platforms) {
            w.f32v(v);
        }
    } else {
        w.size(0);
    }
    w.b(u.stand_upright_);
    w.b(u.sink_lower_);
    w.f32v(u.hover_physics_.banking_slope);
    w.f32v(u.hover_physics_.max_acceleration);
    w.f32v(u.hover_physics_.wobble_factor);
    w.f32v(u.hover_physics_.wobble_speed);
    for (const Vector3* v : {&u.motion_accel_, &fx.hover_tilt, &fx.wobble_offset,
                             &fx.wobble_velocity, &fx.wobble_target}) {
        w.vec3(*v);
    }
    for (const blueprints::Footprint* fp : {&u.footprints_.main, &u.footprints_.alt}) {
        w.u8v(fp->size_x);
        w.u8v(fp->size_z);
        w.u8v(fp->caps);
        w.u8v(fp->flags);
        w.f32v(fp->max_slope);
        w.f32v(fp->min_water_depth);
        w.f32v(fp->max_water_depth);
    }
    w.i32v(u.footprints_.main_class);
    w.i32v(u.footprints_.alt_class);
    w.b(u.using_alt_footprint_);
    w.b(u.force_alt_footprint_);
    w.f32v(u.naval_draft_);
    w.u32v(u.jammer_blips_);
    w.f32v(u.jam_radius_min_);
    w.f32v(u.jam_radius_max_);
    w.ids(u.recon_blips_);
    w.b(u.is_being_built_);
    w.f32v(u.max_speed_);
    save(w, u.navigator_);
    // EconomyCell's quiet_ and active_: its next step finds them again
    const UnitEconomy& ec = u.economy_ro();
    w.f64v(ec.production_mass);
    w.f64v(ec.production_energy);
    w.f64v(ec.consumption_mass);
    w.f64v(ec.consumption_energy);
    w.b(ec.production_active);
    w.b(ec.consumption_active);
    w.b(ec.natural_producer);
    w.b(ec.script_consumption_active);
    w.b(ec.maintenance_active);
    w.f64v(ec.energy_maintenance_override);
    w.f64v(ec.storage_mass);
    w.f64v(ec.storage_energy);
    w.f32v(ec.reclaim_mass);
    w.f32v(ec.reclaim_energy);
    w.f64v(ec.produced_mass);
    w.f64v(ec.produced_energy);
    w.f64v(ec.reclaimed_mass);
    w.f64v(ec.reclaimed_energy);
    w.f64v(ec.silo_mass);
    w.f64v(ec.silo_energy);
    w.f64v(ec.dock_repair_mass);
    w.f64v(ec.dock_repair_energy);
    w.f64v(ec.capture_mass);
    w.f64v(ec.capture_energy);
    for (const EconRequest* q : {&ec.silo_request, &ec.dock_repair_request, &ec.capture_request}) {
        save(w, *q);
    }
    save(w, ec.consumption_request);
    w.f64v(ec.resource_consumed);
    w.f64v(ec.spent_mass);
    w.f64v(ec.spent_energy);
    for (const EconValue* v : {&ec.maintenance_cost, &ec.script_consumption}) {
        w.f32v(v->mass);
        w.f32v(v->energy);
    }
    w.b(ec.event_cost_ends);
    w.b(ec.dock_cost_held);
    save_strings(w, u.categories());
    // category_bits_: serialized via u.categories() (interned ids are process-local)
    w.size(u.command_queue_.size());
    for (const UnitCommand& c : u.command_queue_) save(w, c);
    w.size(u.weapons_.size());
    for (const auto& wp : u.weapons_) save(w, *wp);
    const auto& rally = u.rally_orders();
    w.size(rally.size());
    for (const UnitCommand& c : rally) save(w, c);
    w.id(u.build_target_id_);
    w.f64v(u.build_time());
    w.f64v(u.build_cost_mass());
    w.f64v(u.build_cost_energy());
    w.f32v(u.work_progress_);
    w.f32v(u.build_progress_seen_);
    w.id(u.reclaim_target_id_);
    w.f32v(u.reclaim_time_);
    w.i32v(u.reclaim_wait_);
    w.b(u.builder_on_target_);
    w.b(u.arm_awaited_);
    w.id(u.repair_target_id_);
    w.f64v(u.structure_cold_ ? u.structure_cold_->repair_build_time : 0.0);
    w.f64v(u.structure_cold_ ? u.structure_cold_->repair_cost_mass : 0.0);
    w.f64v(u.structure_cold_ ? u.structure_cold_->repair_cost_energy : 0.0);
    w.b(u.structure_cold_ ? u.structure_cold_->repair_inherits_work : false);
    w.id(u.capture_target_id_);
    w.i32v(u.capture_ticks_);
    w.i32v(u.capture_progress_);
    w.b(u.capturable_);
    w.i32v(u.captor_count_);
    w.b(u.paused_);
    enum8(w, u.motion_horz_);
    enum8(w, u.motion_turn_);
    enum8(w, u.motion_turn_next_);
    const Unit::Drive& d = u.drive_;
    w.f32v(d.max_accel);
    w.f32v(d.max_brake);
    w.f32v(d.turn_rate);
    w.f32v(d.turn_radius);
    w.b(d.rotate_on_spot);
    w.f32v(d.rotate_threshold);
    w.f32v(d.max_speed_reverse);
    w.f32v(d.backup_distance);
    w.f32v(d.max_steer_force);
    w.f32v(d.turn_degrees);
    w.f32v(d.turn_facing_degrees);
    const Unit::LifeBar& bar = u.life_bar_;
    w.f32v(bar.size);
    w.f32v(bar.height);
    w.f32v(bar.offset);
    w.b(bar.render);
    w.b(bar.hide);
    w.f32v(u.ground_speed_);
    w.f32v(u.target_speed_);
    w.f32v(u.top_speed_);
    w.b(u.drove_);
    w.b(u.jostled_);
    w.vec3(u.motion_velocity_);
    w.vec3(u.motion_pos_);
    w.vec3(u.motion_target_);
    enum8(w, u.common_move_);
    w.b(u.pushed_);
    w.b(u.in_state_transition_);
    w.b(u.surface_collision_);
    const auto& raised_candidates = u.raised_platform_candidates();
    w.size(raised_candidates.size());
    for (const EntityId id : raised_candidates) {
        w.id(id);
    }
    w.id(u.structure_cold_ ? u.structure_cold_->raised_platform_id : EntityId{});
    w.id(u.shield_entity_id_);
    w.b(u.busy_);
    w.i32v(u.stun_ticks_);
    w.id(u.formation_lead_);
    w.b(u.block_command_queue_);
    w.i32v(u.fire_state_);
    w.u16v(u.script_bits_);
    w.u32v(u.creation_tick_);
    {
        auto save_toggle_caps = [&](u16 bits, const std::unordered_set<std::string>* custom) {
            std::vector<std::string> sorted;
            for (size_t i = 0; i < kToggleCapCount; ++i) {
                if ((bits & static_cast<u16>(1u << i)) != 0) {
                    sorted.emplace_back(kToggleCapNames[i]);
                }
            }
            if (custom) {
                for (const std::string& s : *custom) sorted.push_back(s);
            }
            std::sort(sorted.begin(), sorted.end());
            w.size(sorted.size());
            for (const auto& s : sorted) w.str(s);
        };
        save_toggle_caps(u.toggle_caps_bits_,
                         u.rare_lua_ ? u.rare_lua_->custom_toggle_caps.get() : nullptr);
        save_toggle_caps(u.original_toggle_caps_bits_,
                         u.rare_lua_ ? u.rare_lua_->original_custom_toggle_caps.get() : nullptr);
    }
    w.f32v(u.surface_threat_);
    w.f32v(u.air_threat_);
    w.f32v(u.sub_threat_);
    w.f32v(u.economy_threat_);
    const Unit::ScriptTaskRun default_st{};
    const Unit::ScriptTaskRun& st_run =
        u.structure_cold_ ? u.structure_cold_->script_task : default_st;
    w.u32v(st_run.serial);
    w.i32v(st_run.object_ref);
    w.u32v(st_run.wait);
    w.b(st_run.suspended);
    w.u32v(u.next_task_serial_);
    w.i32v(u.script_task_result_);
    const auto& enhancements = u.enhancements();
    w.size(enhancements.size());
    for (const auto& [slot, name] : enhancements) {
        w.str(slot);
        w.str(name);
    }
    static const std::string kEmptyStr;
    w.b(u.enhancing_);
    w.f64v(u.enhance_ ? u.enhance_->enhance_build_time : 0.0);
    w.str(u.enhance_ ? u.enhance_->enhance_name : kEmptyStr);
    w.str(u.enhance_ ? u.enhance_->enhance_slot : kEmptyStr);
    w.b(u.immobile_);
    w.b(u.factory_assist_build_);
    // auto_attack_target_ isn't saved: a weapon sets it and the unit uses it
    // in the same update.
    w.f32v(u.nav_speed_);
    // nav_requested_ and course_ aren't saved: each update clears or sets them before
    // they are read. Nor are destroyed_before_orders_, set for its order step alone, and
    // mobile_build_ended_, whose order goes in the step that sets it, or ending_reclaim_ and
    // ending_enhance_, set only as the unit's script hears of the end.
    w.u32v(u.build_command_id_);
    w.b(u.build_released_with_order_);
    w.b(u.build_repairs_);
    w.str(u.build_order());
    w.i32v(u.assist_rolloff_wait_);
    w.str(u.assist_pending_bp());
    w.size(u.rebuilds().size());
    for (const Unit::Rebuild& rebuild : u.rebuilds()) {
        w.str(rebuild.blueprint_id);
        w.vec3(rebuild.at);
        w.id(rebuild.fallen);
    }
    w.u32v(u.sacrifice_order_);
    {
        std::vector<std::string> sorted;
        u64 bits = u.unit_state_bits_;
        while (bits != 0) {
            const auto idx = static_cast<unsigned>(std::countr_zero(bits));
            sorted.emplace_back(unit_state_name(static_cast<UnitState>(idx)));
            bits &= bits - 1;
        }
        if (u.rare_lua_ && u.rare_lua_->custom_unit_states) {
            for (const std::string& s : *u.rare_lua_->custom_unit_states) sorted.push_back(s);
            std::sort(sorted.begin(), sorted.end());
        }
        w.size(sorted.size());
        for (const auto& s : sorted) w.str(s);
    }
    w.f32v(u.shield_ratio_);
    if (u.rare_lua_) {
        save_i32_set(w, u.rare_lua_->hidden_bones);
    } else {
        w.size(0);
    }
    {
        // intel_states_cache_, intel_states_cache_dirty_: derived view over intel_radii_,
        // intel_present_mask_, intel_enabled_mask_, custom_intel_states_.
        std::vector<std::pair<std::string, IntelState>> intel;
        u16 present = u.intel_present_mask_;
        while (present != 0) {
            const auto idx = static_cast<size_t>(std::countr_zero(present));
            const u16 bit = static_cast<u16>(1u << idx);
            intel.emplace_back(kUnitIntelNames[idx],
                               IntelState{u.intel_radii_[idx], (u.intel_enabled_mask_ & bit) != 0});
            present = static_cast<u16>(present & (present - 1));
        }
        if (u.rare_lua_ && u.rare_lua_->custom_intel_states) {
            for (const auto& [name, st] : *u.rare_lua_->custom_intel_states) {
                intel.emplace_back(name, st);
            }
        }
        std::sort(intel.begin(), intel.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        w.size(intel.size());
        for (const auto& [name, st] : intel) {
            w.str(name);
            w.f32v(st.radius);
            w.b(st.enabled);
        }
        w.b(u.has_painted_intel_);
        if (u.has_painted_intel_) {
            const PaintedIntel& p = u.painted_intel_;
            w.i32v(p.army);
            for (const IntelHandle& h : p.handles) {
                w.u32v(h.radius);
                w.b(h.enabled);
                w.vec3(h.pos);
                w.u32v(h.last_tick);
            }
            w.vec3(p.last_pos);
            w.b(p.moved);
            w.u32v(p.pass);
        }
    }
    u.ensure_pose();
    w.size(u.manipulators_.size());
    for (const auto& m : u.manipulators_) save(w, *m);
    save_poses(w, u.pose_);
    save_poses(w, u.pose_locals_.local);
    save_bytes(w, u.pose_locals_.model_space);
    w.b(u.pose_state_.load(std::memory_order_acquire) == Unit::kPosePendingNextTick);
    // pose_order_, pose_locals_.changed, pose_bone_data_, pose_order_dirty_,
    // pose_serial_, has_builder_arm_, has_collision_detector_, has_slaver_, has_aim_manipulator_,
    // has_anim_manipulator_, has_always_active_pose_, has_external_manip_, painted_enabled_mask_,
    // can_defer_pose_, in_manipulator_tick_, owner_weapon_epoch_, owner_pose_epoch_,
    // manipulator_version_, pose_affected_mask_, recon_vis_, has_manual_fire_weapon_,
    // manipulators_deferred_: update_pose's scratch and manipulator/intel/recon transient caches
    // rebuilt on load.
    w.ids(u.cargo_ids());
    w.i32v(u.storage_slots_);
    w.ids(u.stored_ids());
    w.u32v(u.launch_index_);
    w.ids(u.storage_reserved_ids());
    w.u32v(u.next_generic_);
    w.i32v(u.generic_overflow_);
    enum8(w, u.retrieve_phase_);
    w.ids(u.retrieve_ids());
    w.i32v(u.retrieve_wait_);
    const Unit::CarrierLanding default_landing{};
    const Unit::CarrierLanding& l = u.air_flight_ ? u.air_flight_->landing : default_landing;
    w.id(l.carrier);
    enum8(w, l.phase);
    w.vec3(l.place.point);
    w.f32v(l.place.heading);
    w.f32v(l.place.height);
    w.i32v(l.place.delay);
    w.vec3(l.approach);
    w.i32v(l.wait);
    w.b(l.glided);
    w.b(l.deck_set);
    w.id(u.transport_id_);
    w.f32v(u.speed_mult_);
    w.i32v(u.transport_class_);
    w.i32v(u.transport_capacity_);
    const TransportLayout default_tl{};
    const TransportLayout& tl =
        u.structure_cold_ ? u.structure_cold_->transport_layout : default_tl;
    w.i32v(tl.class_generic_up_to);
    w.i32v(tl.class2_attach_size);
    w.i32v(tl.class3_attach_size);
    w.i32v(tl.class4_attach_size);
    w.i32v(tl.class_s_attach_size);
    // transport_slots_: made lazily from the skeleton; its layout_ is the
    // unit's, its points (class1_, class2_, class3_, class4_, special_,
    // generic_, launch_) follow from the skeleton, its slots are saved
    const TransportSlots* tslots = u.built_transport_slots();
    w.b(tslots != nullptr);
    if (tslots) {
        const auto& slots = tslots->slots_;
        w.size(slots.size());
        for (const TransportSlots::Slot& s : slots) {
            w.id(s.unit_id);
            w.i32v(s.bone);
            w.i32v(s.unit_bone);
            save_i32s(w, s.bones);
        }
    }
    w.f32v(u.size_x_);
    w.f32v(u.size_y_);
    w.f32v(u.size_z_);
    w.f32v(u.average_density_);
    w.vec3(u.inertia_tensor_);
    w.u8v(u.vet_level_);
    save_str_f64(w, u.stats());
    w.i32v(u.nuke_silo_ammo());
    w.i32v(u.tactical_silo_ammo());
    if (u.silo_) {
        w.size(u.silo_->silo_orders.size());
        for (bool nuke : u.silo_->silo_orders) w.b(nuke);
    } else {
        w.size(0);
    }
    const Unit::SiloBuild& sb = u.silo_build();
    w.i32v(sb.weapon);
    w.b(sb.nuke);
    enum8(w, sb.stage);
    w.f32v(sb.segments);
    w.f32v(sb.laid);
    w.f32v(sb.segment_cost.mass);
    w.f32v(sb.segment_cost.energy);
    w.f64v(sb.build_time);
    w.f64v(sb.energy);
    w.f64v(sb.mass);
    w.id(u.silo_assist_id_); // (silo_assist_renewed_ isn't: a tick's update sets it afresh)
    w.b(u.teleporting_);
    w.u32v(u.teleport_snap_);
    w.b(u.overcharge_armed_);
    enum8(w, u.pickup_phase_);
    w.ids(u.pickup_ids());
    w.ids(u.pickup_called());
    w.ids(u.pickup_slotted());
    w.ids(u.load_requested());
    w.vec3(u.transport_cold_ ? u.transport_cold_->pickup_center : Vector3{});
    w.quat(u.transport_cold_ ? u.transport_cold_->pickup_facing : Quaternion{});
    w.i32v(u.pickup_ticks_);
    w.f32v(u.transport_hover_height_);
    // Idle aircraft (item 6)
    w.f32v(u.auto_land_time_);
    w.f32v(u.start_turn_distance_);
    const Unit::IdleLanding& il = u.idle_landing();
    w.u32v(il.idle_since);
    w.b(il.descending);
    w.vec3(il.target);
    w.str(il.layer);
    w.i32v(il.reserved.x0);
    w.i32v(il.reserved.z0);
    w.i32v(il.reserved.x1);
    w.i32v(il.reserved.z1);
    const Unit::OrderReservation default_res{};
    const Unit::OrderReservation& res =
        u.structure_cold_ ? u.structure_cold_->order_reservation : default_res;
    w.b(res.held);
    w.u32v(res.order);
    w.i32v(res.reserved.x0);
    w.i32v(res.reserved.z0);
    w.i32v(res.reserved.x1);
    w.i32v(res.reserved.z1);
    const Unit::LandGoal default_lg{};
    const Unit::LandGoal& lg = u.structure_cold_ ? u.structure_cold_->land_goal : default_lg;
    w.b(lg.held);
    w.u32v(lg.order);
    w.vec3(lg.asked);
    w.vec3(lg.at);
    w.b(lg.arrived);
    w.b(u.stepping_aside_);
    w.vec3(u.aside_goal_);
    w.i32v(u.beam_up_ticks_);
    w.vec3(u.transport_cold_ ? u.transport_cold_->beam_from : Vector3{});
    w.quat(u.transport_cold_ ? u.transport_cold_->beam_from_orientation : Quaternion{});
    enum8(w, u.ferry_phase_);
    w.i32v(u.ferry_index_);
    w.b(u.ferry_leg_set_);
    w.id(u.ferry_for_);
    const auto& adjacent = u.adjacent_unit_ids();
    w.size(adjacent.size());
    for (const EntityId id : adjacent) {
        w.id(id);
    }
    w.f32v(u.skirt_size_x_);
    w.f32v(u.skirt_size_z_);
    w.f32v(u.skirt_offset_x_);
    w.f32v(u.skirt_offset_z_);
    w.f32v(u.accel_mult_);
    w.f32v(u.turn_mult_);
    w.f32v(u.break_off_distance_mult_);
    w.f32v(u.break_off_trigger_mult_);
    w.f32v(u.fuel_ratio_);
    w.f32v(u.fuel_use_time_);
    w.f32v(u.fuel_recharge_rate_);
    w.b(u.refuel_started_);
    w.b(u.dock_repair_asked_);
    w.b(u.holds_storage_);
    w.f32v(u.held_storage_.mass);
    w.f32v(u.held_storage_.energy);
    w.b(u.air_class_);
    w.i32v(u.docking_slots_);
    const StagingRules& st = u.staging_rules();
    w.f32v(st.refuel_multiplier);
    w.f32v(st.repair_amount);
    w.f32v(st.repair_energy);
    w.f32v(st.repair_mass);
    w.f32v(st.scan_radius);
    const AirCombatRules& ar = u.air_combat_rules();
    w.b(ar.winged);
    for (const f32 v : {ar.min_airspeed, ar.combat_turn_speed, ar.tight_turn_multiplier,
                        ar.sustained_turn_threshold, ar.engage_distance, ar.break_off_trigger,
                        ar.break_off_distance})
        w.f32v(v);
    w.b(ar.break_off_if_near_new_target);
    for (const f32 v : {ar.random_break_off_distance_mult, ar.random_min_change_combat_state_time,
                        ar.random_max_change_combat_state_time, ar.predict_ahead_for_bomb_drop,
                        ar.attack_elevation, ar.k_turn, ar.k_turn_damping, ar.k_move,
                        ar.k_move_damping, ar.k_lift, ar.k_lift_damping, ar.lift_factor})
        w.f32v(v);
    w.b(ar.hover_over_attack);
    w.b(ar.circling_dir_change);
    for (const f32 v : {ar.circling_min_airspeed, ar.circling_turn_mult, ar.circling_radius_min,
                        ar.circling_radius_max, ar.circling_radius_vs_air_mult,
                        ar.circling_elevation_ratio, ar.circling_change_frequency, ar.bank_factor,
                        ar.k_roll, ar.k_roll_damping, ar.ground_collision_offset})
        w.f32v(v);
    w.b(ar.bank_forward);
    const AirCombatState& ac = u.air_combat();
    w.u8v(ac.state);
    w.u32v(ac.timeout_tick);
    w.i32v(ac.sustained_turn_ticks);
    w.b(ac.flying);
    w.b(ac.circle_reverse);
    w.f32v(ac.circle_elevation);
    w.f32v(ac.circle_radius_ratio);
    w.vec3(ac.circle_anchor);
    w.f32v(u.heading_);
    w.f32v(u.pitch_);
    w.f32v(u.bank_angle_);
    w.f32v(u.current_airspeed_);
    w.f32v(u.current_altitude_);
    w.f32v(u.max_airspeed_);
    w.f32v(u.turn_rate_rad_);
    w.f32v(u.accel_rate_);
    w.f32v(u.climb_rate_);
    w.f32v(u.lift_velocity_);
    w.f32v(u.lift_ground_);
    w.b(u.lift_ground_set_);
    w.u32v(u.lift_tick_);
    w.vec3(u.air_velocity_);
    w.vec3(u.air_flight_ ? u.air_flight_->air_dv : Vector3{});
    w.vec3(u.air_spin_);
    w.vec3(u.air_flight_ ? u.air_flight_->air_facing : Vector3{});
    w.f32v(u.elevation_target_);
    w.b(u.fly_in_water_);
    enum8(w, u.vert_motion_);
    w.f32v(u.sub_elevation_);
    w.f32v(u.dive_surface_speed_);
    w.vec3(fx.dive_lean);
    w.vec3(fx.recoil_impulse);
    w.vec3(fx.body_tilt);
    w.f32v(fx.roll_damping);
    w.f32v(fx.roll_stability);
    w.str(u.vert_event());
    enum8(w, u.motion_state_);
    w.vec3(u.tumble_torque_);
    w.quat(u.fall_orientation_);
    w.vec3(u.velocity_);
    w.vec3(u.tick_velocity_);
    // motion_step_: taken by the tick's commit, zero between ticks
    w.id(u.creator_id_);
    w.b(u.lifts_off_);
    w.u32v(u.aborted_command_);
    // orders_at_: its place in the registry's orders, set as they load
    w.b(u.orders_staged_);
    w.b(u.attack_task_);
    w.u32v(u.attack_task_order_);
    w.b(u.fire_at_order_.has_value());
    w.u32v(u.fire_at_order_.value_or(0));
    w.u32v(u.capture_task_order_);
    w.b(u.auto_overcharge_);
    w.b(u.overcharge_paused_);
    w.b(u.cloaked_);
    w.b(u.radar_stealth_);
    w.b(u.sonar_stealth_);
    w.b(u.auto_mode_);
    w.b(u.repeat_queue_);
    w.b(u.auto_surface_mode_);
    w.id(u.focus_entity_id_);
    w.id(u.target_blip_id_);
    w.b(u.can_take_damage_);
    w.b(u.can_be_killed_);
    w.id(u.last_attacker_id_);
    {
        auto save_command_caps = [&](u32 bits, const std::unordered_set<std::string>* custom) {
            std::vector<std::string> sorted;
            for (size_t i = 0; i < kCommandCapCount; ++i) {
                if ((bits & (u32{1} << i)) != 0) {
                    sorted.emplace_back(kCommandCapNames[i]);
                }
            }
            if (custom) {
                for (const std::string& s : *custom) sorted.push_back(s);
            }
            std::sort(sorted.begin(), sorted.end());
            w.size(sorted.size());
            for (const auto& s : sorted) w.str(s);
        };
        save_command_caps(u.command_caps_bits_,
                          u.rare_lua_ ? u.rare_lua_->custom_command_caps.get() : nullptr);
        save_command_caps(u.original_command_caps_bits_,
                          u.rare_lua_ ? u.rare_lua_->original_custom_command_caps.get() : nullptr);
    }
    save(w, u.build_restriction());
    w.i32v(u.selection_priority_);
    w.f32v(u.elevation_);
    w.f32v(u.blueprint_elevation_);
    w.f32v(u.blueprint_elevation_target_);
    w.b(u.dying_);
    w.b(u.needs_kill_cleanup_);
    w.b(u.transferred_);
    if (u.structure_cold_) {
        w.size(u.structure_cold_->on_unit_built_callbacks.size());
        for (const Unit::UnitBuiltCallback& cb : u.structure_cold_->on_unit_built_callbacks) {
            w.i32v(cb.func_ref);
            w.i32v(cb.cat_ref);
        }
    } else {
        w.size(0);
    }
}

void StateIO::load(StateReader& r, Unit& u, SimState& sim) {
    load(r, static_cast<Entity&>(u));
    r.tag("UNIT");
    u.unit_id_ = InternedString(r.str());
    u.armor_type_ = InternedString(r.str());
    u.build_rate_ = r.f32v();
    u.cap_cost_ = r.f32v();
    u.max_build_distance_ = r.f32v();
    u.guard_scan_radius_ = r.f32v();
    u.near_enemies_.reset();
    if (r.b()) {
        u.near_enemies_ = std::make_unique<Unit::NearEnemies>();
        u.near_enemies_->looked_at = r.u32v();
        u.near_enemies_->ids.resize(r.size(8));
        for (EntityId& id : u.near_enemies_->ids) id = r.id();
    }
    u.need_unpack_ = r.b();
    u.need_to_face_target_to_build_ = r.b();
    u.guard_return_radius_ = r.f32v();
    u.attack_angle_ = r.f32v();
    u.slaved_turning_ = r.b();
    u.attack_facing_ = r.vec3();
    u.turned_in_place_ = r.b();
    u.layer_.set(r.str());
    u.motion_type_.set(r.str());
    u.economy_.set(nullptr);
    u.silo_.reset();
    u.enhance_.reset();
    u.structure_cold_.reset();
    u.transport_cold_.reset();
    u.rare_lua_.reset();
    u.air_flight_.reset();
    u.motion_fx_.reset();
    auto is_zero_v3 = [](const Vector3& v) { return v.x == 0.0f && v.y == 0.0f && v.z == 0.0f; };
    auto is_id_quat = [](const Quaternion& q) {
        return q.x == 0.0f && q.y == 0.0f && q.z == 0.0f && q.w == 1.0f;
    };
    u.layer_change_offset_ = r.f32v();
    u.layer_transition_duration_ = r.f32v();
    {
        const f32 ticks = r.f32v();
        const Vector3 from = r.vec3();
        const Quaternion from_q = r.quat();
        const Vector3 to = r.vec3();
        const Quaternion to_q = r.quat();
        const Vector3 step = r.vec3();
        if (ticks != 0.0f || !is_zero_v3(from) || !is_id_quat(from_q) || !is_zero_v3(to) ||
            !is_id_quat(to_q) || !is_zero_v3(step)) {
            auto& fx = u.ensure_motion_fx();
            fx.layer_transition_ticks = ticks;
            fx.layer_transition_from = from;
            fx.layer_transition_from_facing = from_q;
            fx.layer_transition_to = to;
            fx.layer_transition_to_facing = to_q;
            fx.layer_transition_step = step;
        }
    }
    u.terrain_type_ = r.u8v();
    {
        const size_t rp_n = r.size(4);
        if (rp_n > 0) {
            auto& rp = u.ensure_structure_cold().raised_platforms;
            rp.resize(rp_n);
            for (f32& v : rp) v = r.f32v();
        }
    }
    u.stand_upright_ = r.b();
    u.sink_lower_ = r.b();
    u.hover_physics_.banking_slope = r.f32v();
    u.hover_physics_.max_acceleration = r.f32v();
    u.hover_physics_.wobble_factor = r.f32v();
    u.hover_physics_.wobble_speed = r.f32v();
    {
        u.motion_accel_ = r.vec3();
        const Vector3 ht = r.vec3();
        const Vector3 wo = r.vec3();
        const Vector3 wv = r.vec3();
        const Vector3 wt = r.vec3();
        if (!is_zero_v3(ht) || !is_zero_v3(wo) || !is_zero_v3(wv) || !is_zero_v3(wt)) {
            auto& fx = u.ensure_motion_fx();
            fx.hover_tilt = ht;
            fx.wobble_offset = wo;
            fx.wobble_velocity = wv;
            fx.wobble_target = wt;
        }
    }
    for (blueprints::Footprint* fp : {&u.footprints_.main, &u.footprints_.alt}) {
        fp->size_x = r.u8v();
        fp->size_z = r.u8v();
        fp->caps = r.u8v();
        fp->flags = r.u8v();
        fp->max_slope = r.f32v();
        fp->min_water_depth = r.f32v();
        fp->max_water_depth = r.f32v();
    }
    u.footprints_.main_class = r.i32v();
    u.footprints_.alt_class = r.i32v();
    u.using_alt_footprint_ = r.b();
    u.force_alt_footprint_ = r.b();
    u.naval_draft_ = r.f32v();
    u.jammer_blips_ = r.u32v();
    u.jam_radius_min_ = r.f32v();
    u.jam_radius_max_ = r.f32v();
    u.recon_blips_ = r.ids();
    u.is_being_built_ = r.b();
    u.max_speed_ = r.f32v();
    load(r, u.navigator_, sim, u.army());
    u.navigator_.set_sim_state(&sim, &u);
    {
        UnitEconomy ec{};
        ec.production_mass = r.f64v();
        ec.production_energy = r.f64v();
        ec.consumption_mass = r.f64v();
        ec.consumption_energy = r.f64v();
        ec.production_active = r.b();
        ec.consumption_active = r.b();
        ec.natural_producer = r.b();
        ec.script_consumption_active = r.b();
        ec.maintenance_active = r.b();
        ec.energy_maintenance_override = r.f64v();
        ec.storage_mass = r.f64v();
        ec.storage_energy = r.f64v();
        ec.reclaim_mass = r.f32v();
        ec.reclaim_energy = r.f32v();
        ec.produced_mass = r.f64v();
        ec.produced_energy = r.f64v();
        ec.reclaimed_mass = r.f64v();
        ec.reclaimed_energy = r.f64v();
        ec.silo_mass = r.f64v();
        ec.silo_energy = r.f64v();
        ec.dock_repair_mass = r.f64v();
        ec.dock_repair_energy = r.f64v();
        ec.capture_mass = r.f64v();
        ec.capture_energy = r.f64v();
        for (EconRequest* q : {&ec.silo_request, &ec.dock_repair_request, &ec.capture_request}) {
            load(r, *q);
        }
        load(r, ec.consumption_request);
        ec.resource_consumed = r.f64v();
        ec.spent_mass = r.f64v();
        ec.spent_energy = r.f64v();
        for (EconValue* v : {&ec.maintenance_cost, &ec.script_consumption}) {
            v->mass = r.f32v();
            v->energy = r.f32v();
        }
        ec.event_cost_ends = r.b();
        ec.dock_cost_held = r.b();
        auto req_non_default = [](const EconRequest& q) {
            return q.requested.mass != 0.0f || q.requested.energy != 0.0f ||
                   q.granted.mass != 0.0f || q.granted.energy != 0.0f;
        };
        const bool ec_non_default =
            ec.production_mass != 0.0 || ec.production_energy != 0.0 ||
            ec.consumption_mass != 0.0 || ec.consumption_energy != 0.0 || ec.production_active ||
            ec.consumption_active || ec.natural_producer || ec.script_consumption_active ||
            ec.maintenance_active || ec.energy_maintenance_override != -1.0 ||
            ec.storage_mass != 0.0 || ec.storage_energy != 0.0 || ec.reclaim_mass != 0.0 ||
            ec.reclaim_energy != 0.0 || ec.produced_mass != 0.0 || ec.produced_energy != 0.0 ||
            ec.reclaimed_mass != 0.0 || ec.reclaimed_energy != 0.0 || ec.silo_mass != 0.0 ||
            ec.silo_energy != 0.0 || ec.dock_repair_mass != 0.0 || ec.dock_repair_energy != 0.0 ||
            ec.capture_mass != 0.0 || ec.capture_energy != 0.0 ||
            req_non_default(ec.silo_request) || req_non_default(ec.dock_repair_request) ||
            req_non_default(ec.capture_request) || req_non_default(ec.consumption_request) ||
            ec.resource_consumed != 0.0 || ec.spent_mass != 0.0 || ec.spent_energy != 0.0 ||
            ec.maintenance_cost.mass != 0.0f || ec.maintenance_cost.energy != 0.0f ||
            ec.script_consumption.mass != 0.0f || ec.script_consumption.energy != 0.0f ||
            ec.event_cost_ends || ec.dock_cost_held;
        if (ec_non_default) {
            u.economy_.set(std::make_unique<UnitEconomy>(ec));
        }
    }
    {
        auto cats = load_strings<std::unordered_set<std::string>>(r);
        u.category_bits_ = {};
        for (const std::string& c : cats) u.category_bits_.set(CategoryIds::intern(c));
        u.category_bits_.share();
    }
    u.command_queue_.resize(r.size(8));
    for (UnitCommand& c : u.command_queue_) load(r, c);
    u.weapons_.resize(r.size(8));
    u.has_manual_fire_weapon_ = false;
    for (auto& wp : u.weapons_) {
        wp = std::make_unique<Weapon>();
        load(r, *wp);
        if (wp->manual_fire) u.has_manual_fire_weapon_ = true;
    }
    {
        const size_t ro_n = r.size(8);
        if (ro_n > 0) {
            auto& ro = u.ensure_structure_cold().rally_orders;
            ro.resize(ro_n);
            for (UnitCommand& c : ro) load(r, c);
        }
    }
    u.build_target_id_ = r.id();
    {
        const f64 bt = r.f64v();
        const f64 bcm = r.f64v();
        const f64 bce = r.f64v();
        if (bt != 0.0 || bcm != 0.0 || bce != 0.0) {
            auto& sc = u.ensure_structure_cold();
            sc.build_time = bt;
            sc.build_cost_mass = bcm;
            sc.build_cost_energy = bce;
        }
    }
    u.work_progress_ = r.f32v();
    u.build_progress_seen_ = r.f32v();
    u.reclaim_target_id_ = r.id();
    u.reclaim_time_ = r.f32v();
    u.reclaim_wait_ = r.i32v();
    u.builder_on_target_ = r.b();
    u.arm_awaited_ = r.b();
    u.repair_target_id_ = r.id();
    {
        const f64 rbt = r.f64v();
        const f64 rcm = r.f64v();
        const f64 rce = r.f64v();
        const bool riw = r.b();
        if (rbt != 0.0 || rcm != 0.0 || rce != 0.0 || riw) {
            auto& sc = u.ensure_structure_cold();
            sc.repair_build_time = rbt;
            sc.repair_cost_mass = rcm;
            sc.repair_cost_energy = rce;
            sc.repair_inherits_work = riw;
        }
    }
    u.capture_target_id_ = r.id();
    u.capture_ticks_ = r.i32v();
    u.capture_progress_ = r.i32v();
    u.capturable_ = r.b();
    u.captor_count_ = r.i32v();
    u.paused_ = r.b();
    u.motion_horz_ = enum8<Unit::MotionHorz>(r);
    u.motion_turn_ = enum8<Unit::MotionTurn>(r);
    u.motion_turn_next_ = enum8<Unit::MotionTurn>(r);
    Unit::Drive& d = u.drive_;
    d.max_accel = r.f32v();
    d.max_brake = r.f32v();
    d.turn_rate = r.f32v();
    d.turn_radius = r.f32v();
    d.rotate_on_spot = r.b();
    d.rotate_threshold = r.f32v();
    d.max_speed_reverse = r.f32v();
    d.backup_distance = r.f32v();
    d.max_steer_force = r.f32v();
    d.turn_degrees = r.f32v();
    d.turn_facing_degrees = r.f32v();
    Unit::LifeBar& bar = u.life_bar_;
    bar.size = r.f32v();
    bar.height = r.f32v();
    bar.offset = r.f32v();
    bar.render = r.b();
    bar.hide = r.b();
    u.ground_speed_ = r.f32v();
    u.target_speed_ = r.f32v();
    u.top_speed_ = r.f32v();
    u.drove_ = r.b();
    u.jostled_ = r.b();
    u.motion_velocity_ = r.vec3();
    u.motion_pos_ = r.vec3();
    u.motion_target_ = r.vec3();
    u.common_move_ = enum8<Unit::CommonMove>(r);
    u.pushed_ = r.b();
    u.in_state_transition_ = r.b();
    u.surface_collision_ = r.b();
    {
        const size_t rc_n = r.size(4);
        if (rc_n > 0) {
            auto& rc = u.ensure_structure_cold().raised_platform_candidates;
            rc.resize(rc_n);
            for (EntityId& id : rc) id = r.id();
        }
        const EntityId rpid = r.id();
        if (rpid) u.ensure_structure_cold().raised_platform_id = rpid;
    }
    u.shield_entity_id_ = r.id();
    u.busy_ = r.b();
    u.stun_ticks_ = r.i32v();
    u.formation_lead_ = r.id();
    u.block_command_queue_ = r.b();
    u.fire_state_ = r.i32v();
    u.script_bits_ = r.u16v();
    u.creation_tick_ = r.u32v();
    {
        auto load_toggle_caps =
            [&](u16& bits,
                std::unique_ptr<std::unordered_set<std::string>> Unit::RareLuaCold::* field) {
                bits = 0;
                const size_t n = r.size(4);
                for (size_t i = 0; i < n; ++i) {
                    std::string cap = r.str();
                    if (const auto c = find_toggle_cap(cap)) {
                        bits |= static_cast<u16>(1u << static_cast<u8>(*c));
                    } else {
                        auto& custom = u.ensure_rare_lua().*field;
                        if (!custom) custom = std::make_unique<std::unordered_set<std::string>>();
                        custom->insert(std::move(cap));
                    }
                }
            };
        load_toggle_caps(u.toggle_caps_bits_, &Unit::RareLuaCold::custom_toggle_caps);
        // noted_head_ isn't saved: a loaded unit's queue head is noted afresh
        load_toggle_caps(u.original_toggle_caps_bits_,
                         &Unit::RareLuaCold::original_custom_toggle_caps);
    }
    u.surface_threat_ = r.f32v();
    u.air_threat_ = r.f32v();
    u.sub_threat_ = r.f32v();
    u.economy_threat_ = r.f32v();
    {
        Unit::ScriptTaskRun st{};
        st.serial = r.u32v();
        st.object_ref = r.i32v();
        st.wait = r.u32v();
        st.suspended = r.b();
        if (st.serial != 0 || st.object_ref != -2 || st.wait != 0 || st.suspended) {
            u.ensure_structure_cold().script_task = st;
        }
    }
    u.next_task_serial_ = r.u32v();
    u.script_task_result_ = r.i32v();
    {
        const size_t enhancements = r.size(8);
        if (enhancements > 0) {
            auto& map = u.ensure_enhance().enhancements;
            for (size_t i = 0; i < enhancements; ++i) {
                std::string slot = r.str();
                map[slot] = r.str();
            }
        }
        u.enhancing_ = r.b();
        const f64 ebt = r.f64v();
        std::string ename = r.str();
        std::string eslot = r.str();
        if (ebt != 0.0 || !ename.empty() || !eslot.empty()) {
            auto& enh = u.ensure_enhance();
            enh.enhance_build_time = ebt;
            enh.enhance_name = std::move(ename);
            enh.enhance_slot = std::move(eslot);
        }
    }
    u.immobile_ = r.b();
    u.factory_assist_build_ = r.b();
    u.nav_speed_ = r.f32v();
    u.build_command_id_ = r.u32v();
    u.build_released_with_order_ = r.b();
    u.build_repairs_ = r.b();
    {
        std::string bo = r.str();
        if (!bo.empty()) u.ensure_structure_cold().build_order = std::move(bo);
    }
    u.assist_rolloff_wait_ = r.i32v();
    {
        std::string apb = r.str();
        if (!apb.empty()) u.ensure_structure_cold().assist_pending_bp = std::move(apb);
    }
    for (size_t n = r.size(24); n > 0; --n) {
        Unit::Rebuild rebuild;
        rebuild.blueprint_id = r.str();
        rebuild.at = r.vec3();
        rebuild.fallen = r.id();
        u.ensure_structure_cold().rebuilds.push_back(std::move(rebuild));
    }
    u.sacrifice_order_ = r.u32v();
    {
        u.unit_state_bits_ = 0;
        const size_t n = r.size(4);
        for (size_t i = 0; i < n; ++i) {
            u.set_unit_state(r.str(), true);
        }
    }
    u.shield_ratio_ = r.f32v();
    {
        auto hb = load_i32_set(r);
        if (!hb.empty()) u.ensure_rare_lua().hidden_bones = std::move(hb);
    }
    u.intel_radii_.fill(0.0f);
    u.intel_present_mask_ = 0;
    u.intel_enabled_mask_ = 0;
    u.intel_states_cache_dirty_ = true;
    const size_t intel = r.size(9);
    for (size_t i = 0; i < intel; ++i) {
        std::string name = r.str();
        const f32 radius = r.f32v();
        const bool enabled = r.b();
        if (const auto t = find_unit_intel_type(name)) {
            const auto idx = static_cast<size_t>(*t);
            const u16 bit = static_cast<u16>(1u << idx);
            u.intel_present_mask_ |= bit;
            if (enabled) u.intel_enabled_mask_ |= bit;
            u.intel_radii_[idx] = radius;
        } else {
            auto& custom = u.ensure_rare_lua().custom_intel_states;
            if (!custom) {
                custom = std::make_unique<std::unordered_map<std::string, IntelState>>();
            }
            (*custom)[std::move(name)] = IntelState{radius, enabled};
        }
    }
    u.has_painted_intel_ = r.b();
    u.painted_intel_ = PaintedIntel{};
    if (u.has_painted_intel_) {
        PaintedIntel& p = u.painted_intel_;
        p.army = r.i32v();
        for (IntelHandle& h : p.handles) {
            h.radius = r.u32v();
            h.enabled = r.b();
            h.pos = r.vec3();
            h.last_tick = r.u32v();
        }
        p.last_pos = r.vec3();
        p.moved = r.b();
        p.pass = r.u32v();
    }
    u.intel_dirty_ = true;
    u.manipulators_.clear();
    const size_t manipulators = r.size(8);
    for (size_t i = 0; i < manipulators && r.ok(); ++i) {
        auto m = load_manipulator(r, u, sim);
        if (m) u.manipulators_.push_back(std::move(m));
    }
    u.pose_ = load_poses(r);
    u.pose_locals_.local = load_poses(r);
    u.pose_locals_.model_space = load_bytes(r);
    const bool pose_waits = r.b();
    u.pose_locals_.any_model_space =
        std::ranges::any_of(u.pose_locals_.model_space, [](u8 b) { return b != 0; });
    u.pose_order_.clear();
    u.rebuild_manipulator_flags();
    u.pose_order_dirty_ = true;
    u.pose_state_.store(Unit::kPoseDirty, std::memory_order_release);
    u.pose_serial_ = 1;
    u.pose_bone_data_ = nullptr;
    {
        auto cargo = r.ids();
        if (!cargo.empty()) u.ensure_transport_cold().cargo_ids = std::move(cargo);
    }
    u.storage_slots_ = r.i32v();
    {
        auto stored = r.ids();
        if (!stored.empty()) u.ensure_transport_cold().stored_ids = std::move(stored);
    }
    u.launch_index_ = r.u32v();
    {
        auto sres = r.ids();
        if (!sres.empty()) u.ensure_transport_cold().storage_reserved = std::move(sres);
    }
    u.next_generic_ = r.u32v();
    u.generic_overflow_ = r.i32v();
    u.retrieve_phase_ = enum8<Unit::RetrievePhase>(r);
    {
        auto ret = r.ids();
        if (!ret.empty()) u.ensure_transport_cold().retrieve_ids = std::move(ret);
    }
    u.retrieve_wait_ = r.i32v();
    {
        Unit::CarrierLanding l{};
        l.carrier = r.id();
        l.phase = enum8<Unit::LandPhase>(r);
        l.place.point = r.vec3();
        l.place.heading = r.f32v();
        l.place.height = r.f32v();
        l.place.delay = r.i32v();
        l.approach = r.vec3();
        l.wait = r.i32v();
        l.glided = r.b();
        l.deck_set = r.b();
        if (l.carrier || l.phase != Unit::LandPhase::None || !is_zero_v3(l.place.point) ||
            l.place.heading != 0.0f || l.place.height != 0.0f || l.place.delay != 0 ||
            !is_zero_v3(l.approach) || l.wait != 0 || l.glided || l.deck_set) {
            u.ensure_air_flight().landing = l;
        }
    }
    u.transport_id_ = r.id();
    u.speed_mult_ = r.f32v();
    u.transport_class_ = r.i32v();
    u.transport_capacity_ = r.i32v();
    TransportLayout loaded_tl{};
    loaded_tl.class_generic_up_to = r.i32v();
    loaded_tl.class2_attach_size = r.i32v();
    loaded_tl.class3_attach_size = r.i32v();
    loaded_tl.class4_attach_size = r.i32v();
    loaded_tl.class_s_attach_size = r.i32v();
    u.set_transport_layout(loaded_tl);

    // Its skeleton, as creation gave it (the bone cache, by blueprint)
    if (auto* bones = sim.bone_cache())
        u.set_bone_data(bones->get(u.blueprint_id(), sim.lua_state()));
    if (pose_waits) {
        u.pose_state_.store(Unit::kPosePendingNextTick, std::memory_order_release);
    }
    if (r.b()) {
        if (!u.bone_data()) {
            r.fail("a transport's slots, and no skeleton: " + u.blueprint_id());
            return;
        }
        auto& tslots = u.ensure_transport_cold().transport_slots;
        tslots = std::make_unique<TransportSlots>(*u.bone_data(), loaded_tl);
        auto& slots = tslots->slots_;
        slots.resize(r.size(20));
        for (TransportSlots::Slot& s : slots) {
            s.unit_id = r.id();
            s.bone = r.i32v();
            s.unit_bone = r.i32v();
            s.bones = load_i32s(r);
        }
    }
    u.size_x_ = r.f32v();
    u.size_y_ = r.f32v();
    u.size_z_ = r.f32v();
    u.average_density_ = r.f32v();
    u.inertia_tensor_ = r.vec3();
    u.vet_level_ = r.u8v();
    {
        auto loaded_stats = load_str_f64<std::unordered_map<std::string, f64>>(r);
        if (!loaded_stats.empty()) u.ensure_rare_lua().stats = std::move(loaded_stats);
    }
    {
        const i32 nuke_ammo = r.i32v();
        const i32 tac_ammo = r.i32v();
        std::deque<bool> orders(r.size(1));
        for (bool& nuke : orders) nuke = r.b();
        Unit::SiloBuild sb{};
        sb.weapon = r.i32v();
        sb.nuke = r.b();
        sb.stage = enum8<Unit::SiloStage>(r);
        sb.segments = r.f32v();
        sb.laid = r.f32v();
        sb.segment_cost.mass = r.f32v();
        sb.segment_cost.energy = r.f32v();
        sb.build_time = r.f64v();
        sb.energy = r.f64v();
        sb.mass = r.f64v();
        const Unit::SiloBuild none{};
        if (nuke_ammo != 0 || tac_ammo != 0 || !orders.empty() || sb.weapon != none.weapon ||
            sb.nuke || sb.stage != none.stage || sb.segments != none.segments ||
            sb.laid != none.laid || sb.segment_cost.mass != 0.0f ||
            sb.segment_cost.energy != 0.0f || sb.build_time != 0.0 || sb.energy != 0.0 ||
            sb.mass != 0.0) {
            auto& s = u.ensure_silo();
            s.nuke_ammo = nuke_ammo;
            s.tactical_ammo = tac_ammo;
            s.silo_orders = std::move(orders);
            s.silo_build = sb;
        }
    }
    u.silo_assist_id_ = r.id();
    u.teleporting_ = r.b();
    u.teleport_snap_ = r.u32v();
    u.overcharge_armed_ = r.b();
    u.pickup_phase_ = enum8<Unit::PickupPhase>(r);
    {
        auto pids = r.ids();
        auto pcal = r.ids();
        auto pslot = r.ids();
        auto lreq = r.ids();
        const Vector3 pc = r.vec3();
        const Quaternion pf = r.quat();
        if (!pids.empty() || !pcal.empty() || !pslot.empty() || !lreq.empty() || !is_zero_v3(pc) ||
            !is_id_quat(pf)) {
            auto& tc = u.ensure_transport_cold();
            tc.pickup_ids = std::move(pids);
            tc.pickup_called = std::move(pcal);
            tc.pickup_slotted = std::move(pslot);
            tc.load_requested = std::move(lreq);
            tc.pickup_center = pc;
            tc.pickup_facing = pf;
        }
    }
    u.pickup_ticks_ = r.i32v();
    u.transport_hover_height_ = r.f32v();
    u.auto_land_time_ = r.f32v();
    u.start_turn_distance_ = r.f32v();
    {
        Unit::IdleLanding il{};
        il.idle_since = r.u32v();
        il.descending = r.b();
        il.target = r.vec3();
        il.layer = r.str();
        il.reserved.x0 = r.i32v();
        il.reserved.z0 = r.i32v();
        il.reserved.x1 = r.i32v();
        il.reserved.z1 = r.i32v();
        if (il.idle_since != 0 || il.descending || !is_zero_v3(il.target) || !il.layer.empty() ||
            il.reserved.x0 != 0 || il.reserved.z0 != 0 || il.reserved.x1 != 0 ||
            il.reserved.z1 != 0) {
            u.ensure_air_flight().idle_landing = std::move(il);
        }
    }
    {
        Unit::OrderReservation res{};
        res.held = r.b();
        res.order = r.u32v();
        res.reserved.x0 = r.i32v();
        res.reserved.z0 = r.i32v();
        res.reserved.x1 = r.i32v();
        res.reserved.z1 = r.i32v();
        if (res.held || res.order != 0 || res.reserved.x0 != 0 || res.reserved.z0 != 0 ||
            res.reserved.x1 != 0 || res.reserved.z1 != 0) {
            u.ensure_structure_cold().order_reservation = res;
        }
    }
    {
        Unit::LandGoal lg{};
        lg.held = r.b();
        lg.order = r.u32v();
        lg.asked = r.vec3();
        lg.at = r.vec3();
        lg.arrived = r.b();
        if (lg.held || lg.order != 0 || !is_zero_v3(lg.asked) || !is_zero_v3(lg.at) || lg.arrived) {
            u.ensure_structure_cold().land_goal = lg;
        }
    }
    u.stepping_aside_ = r.b();
    u.aside_goal_ = r.vec3();
    u.beam_up_ticks_ = r.i32v();
    {
        const Vector3 bf = r.vec3();
        const Quaternion bfo = r.quat();
        if (!is_zero_v3(bf) || !is_id_quat(bfo)) {
            auto& tc = u.ensure_transport_cold();
            tc.beam_from = bf;
            tc.beam_from_orientation = bfo;
        }
    }
    u.ferry_phase_ = enum8<Unit::FerryPhase>(r);
    u.ferry_index_ = r.i32v();
    u.ferry_leg_set_ = r.b();
    u.ferry_for_ = r.id();
    {
        const size_t adjacent = r.size(8);
        if (adjacent > 0) {
            auto& adj = u.ensure_structure_cold().adjacent_unit_ids;
            for (size_t i = 0; i < adjacent; ++i) {
                adj.insert(r.id());
            }
        }
    }
    u.skirt_size_x_ = r.f32v();
    u.skirt_size_z_ = r.f32v();
    u.skirt_offset_x_ = r.f32v();
    u.skirt_offset_z_ = r.f32v();
    u.accel_mult_ = r.f32v();
    u.turn_mult_ = r.f32v();
    u.break_off_distance_mult_ = r.f32v();
    u.break_off_trigger_mult_ = r.f32v();
    u.fuel_ratio_ = r.f32v();
    u.fuel_use_time_ = r.f32v();
    u.fuel_recharge_rate_ = r.f32v();
    u.refuel_started_ = r.b();
    u.dock_repair_asked_ = r.b();
    u.holds_storage_ = r.b();
    u.held_storage_.mass = r.f32v();
    u.held_storage_.energy = r.f32v();
    u.air_class_ = r.b();
    u.docking_slots_ = r.i32v();
    {
        StagingRules st{};
        st.refuel_multiplier = r.f32v();
        st.repair_amount = r.f32v();
        st.repair_energy = r.f32v();
        st.repair_mass = r.f32v();
        st.scan_radius = r.f32v();
        const StagingRules def_st{};
        if (st.refuel_multiplier != def_st.refuel_multiplier ||
            st.repair_amount != def_st.repair_amount || st.repair_energy != def_st.repair_energy ||
            st.repair_mass != def_st.repair_mass || st.scan_radius != def_st.scan_radius) {
            u.ensure_air_flight().staging_rules = st;
        }
    }
    {
        AirCombatRules ar{};
        ar.winged = r.b();
        for (f32* v : {&ar.min_airspeed, &ar.combat_turn_speed, &ar.tight_turn_multiplier,
                       &ar.sustained_turn_threshold, &ar.engage_distance, &ar.break_off_trigger,
                       &ar.break_off_distance})
            *v = r.f32v();
        ar.break_off_if_near_new_target = r.b();
        for (f32* v : {&ar.random_break_off_distance_mult, &ar.random_min_change_combat_state_time,
                       &ar.random_max_change_combat_state_time, &ar.predict_ahead_for_bomb_drop,
                       &ar.attack_elevation, &ar.k_turn, &ar.k_turn_damping, &ar.k_move,
                       &ar.k_move_damping, &ar.k_lift, &ar.k_lift_damping, &ar.lift_factor})
            *v = r.f32v();
        ar.hover_over_attack = r.b();
        ar.circling_dir_change = r.b();
        for (f32* v : {&ar.circling_min_airspeed, &ar.circling_turn_mult, &ar.circling_radius_min,
                       &ar.circling_radius_max, &ar.circling_radius_vs_air_mult,
                       &ar.circling_elevation_ratio, &ar.circling_change_frequency, &ar.bank_factor,
                       &ar.k_roll, &ar.k_roll_damping, &ar.ground_collision_offset})
            *v = r.f32v();
        ar.bank_forward = r.b();
        const AirCombatRules def_ar{};
        if (ar != def_ar) {
            u.ensure_air_flight().air_combat_rules = ar;
        }
    }
    {
        AirCombatState ac{};
        ac.state = r.u8v();
        ac.timeout_tick = r.u32v();
        ac.sustained_turn_ticks = r.i32v();
        ac.flying = r.b();
        ac.circle_reverse = r.b();
        ac.circle_elevation = r.f32v();
        ac.circle_radius_ratio = r.f32v();
        ac.circle_anchor = r.vec3();
        if (ac.state != 0 || ac.timeout_tick != 0 || ac.sustained_turn_ticks != 0 || ac.flying ||
            ac.circle_reverse || ac.circle_elevation != 0.0f || ac.circle_radius_ratio != 1.0f ||
            !is_zero_v3(ac.circle_anchor)) {
            u.ensure_air_flight().air_combat = ac;
        }
    }
    u.heading_ = r.f32v();
    u.pitch_ = r.f32v();
    u.bank_angle_ = r.f32v();
    u.current_airspeed_ = r.f32v();
    u.current_altitude_ = r.f32v();
    u.max_airspeed_ = r.f32v();
    u.turn_rate_rad_ = r.f32v();
    u.accel_rate_ = r.f32v();
    u.climb_rate_ = r.f32v();
    u.lift_velocity_ = r.f32v();
    u.lift_ground_ = r.f32v();
    u.lift_ground_set_ = r.b();
    u.lift_tick_ = r.u32v();
    u.air_velocity_ = r.vec3();
    {
        const Vector3 dv = r.vec3();
        u.air_spin_ = r.vec3();
        const Vector3 af = r.vec3();
        if (!is_zero_v3(dv) || !is_zero_v3(af)) {
            auto& air = u.ensure_air_flight();
            air.air_dv = dv;
            air.air_facing = af;
        }
    }
    u.elevation_target_ = r.f32v();
    u.fly_in_water_ = r.b();
    u.vert_motion_ = enum8<Unit::VertMotion>(r);
    u.sub_elevation_ = r.f32v();
    u.dive_surface_speed_ = r.f32v();
    {
        const Vector3 dl = r.vec3();
        const Vector3 ri = r.vec3();
        const Vector3 bt = r.vec3();
        const f32 rd = r.f32v();
        const f32 rs = r.f32v();
        if (!is_zero_v3(dl) || !is_zero_v3(ri) || !is_zero_v3(bt) || rd != 0.5f || rs != 0.2f) {
            auto& fx = u.ensure_motion_fx();
            fx.dive_lean = dl;
            fx.recoil_impulse = ri;
            fx.body_tilt = bt;
            fx.roll_damping = rd;
            fx.roll_stability = rs;
        }
    }
    u.vert_event_ = Unit::parse_vert_event(r.str());
    u.motion_state_ = enum8<Unit::MotionState>(r);
    u.tumble_torque_ = r.vec3();
    u.fall_orientation_ = r.quat();
    u.velocity_ = r.vec3();
    u.tick_velocity_ = r.vec3();
    u.creator_id_ = r.id();
    u.lifts_off_ = r.b();
    u.aborted_command_ = r.u32v();
    u.orders_staged_ = r.b();
    u.attack_task_ = r.b();
    u.attack_task_order_ = r.u32v();
    const bool fires_at = r.b();
    const u32 fire_at_order = r.u32v();
    u.fire_at_order_ = fires_at ? std::optional<u32>(fire_at_order) : std::nullopt;
    u.capture_task_order_ = r.u32v();
    u.auto_overcharge_ = r.b();
    u.overcharge_paused_ = r.b();
    u.cloaked_ = r.b();
    u.radar_stealth_ = r.b();
    u.sonar_stealth_ = r.b();
    u.auto_mode_ = r.b();
    u.repeat_queue_ = r.b();
    u.auto_surface_mode_ = r.b();
    u.focus_entity_id_ = r.id();
    u.target_blip_id_ = r.id();
    u.can_take_damage_ = r.b();
    u.can_be_killed_ = r.b();
    u.last_attacker_id_ = r.id();
    {
        auto load_command_caps =
            [&](u32& bits,
                std::unique_ptr<std::unordered_set<std::string>> Unit::RareLuaCold::* field) {
                bits = 0;
                const size_t n = r.size(4);
                for (size_t i = 0; i < n; ++i) {
                    std::string cap = r.str();
                    if (const auto c = find_command_cap(cap)) {
                        bits |= (u32{1} << static_cast<u8>(*c));
                    } else {
                        auto& custom = u.ensure_rare_lua().*field;
                        if (!custom) custom = std::make_unique<std::unordered_set<std::string>>();
                        custom->insert(std::move(cap));
                    }
                }
            };
        load_command_caps(u.command_caps_bits_, &Unit::RareLuaCold::custom_command_caps);
        load_command_caps(u.original_command_caps_bits_,
                          &Unit::RareLuaCold::original_custom_command_caps);
    }
    {
        CategoryExpr br;
        load(r, br);
        if (!br.empty()) u.ensure_structure_cold().build_restriction = std::move(br);
    }
    u.selection_priority_ = r.i32v();
    u.elevation_ = r.f32v();
    u.blueprint_elevation_ = r.f32v();
    u.blueprint_elevation_target_ = r.f32v();
    u.dying_ = r.b();
    u.needs_kill_cleanup_ = r.b();
    u.transferred_ = r.b();
    {
        const size_t cb_n = r.size(8);
        if (cb_n > 0) {
            auto& cbs = u.ensure_structure_cold().on_unit_built_callbacks;
            cbs.resize(cb_n);
            for (Unit::UnitBuiltCallback& cb : cbs) {
                cb.func_ref = r.i32v();
                cb.cat_ref = r.i32v();
            }
        }
    }
    // EntityRegistry's derived unit indexes (command_holders_, command_holders_dirty_,
    // next_command_holder_version_, favors_water_epoch_, captors_by_target_, captors_dirty_,
    // guards_by_target_, guards_dirty_,
    // staging_platforms_, staging_platforms_dirty_, raised_platform_structures_,
    // raised_platform_structures_dirty_, max_skirt_reach_, max_skirt_reach_dirty_,
    // target_grid_width_, target_grid_height_, target_cells_, target_army_counts_,
    // active_target_armies_mask_, target_grid_dirty_, army_units_, overflow_army_units_,
    // armed_army_units_, armed_overflow_army_units_, econ_units_, econ_army_units_,
    // econ_overflow_army_units_, army_units_dirty_, army_unit_cost_total_, army_unit_cost_dirty_,
    // proj_cells_,
    // destroyed_this_tick_, live_queue_command_refs_, released_command_ids_,
    // live_queue_command_refs_dirty_,
    // rally_units_, rally_units_dirty_, pending_kill_cleanup_, pending_kill_cleanup_dirty_,
    // jammer_units_, jammer_units_dirty_,
    // gone_recon_entities_, dirty_coords_, dirty_coords_batch_,
    // dirty_coords_all_, dirty_coords_has_dead_, destroy_epoch_, proj_shooter_epoch_)
    // and Unit's transient index / recon mask caches (intel_dirty_,
    // recon_any_mask_, recon_omni_mask_, los_ever_mask_, target_grid_cell_, target_grid_slot_,
    // target_grid_army_slot_)
    // follow from the loaded units and recon state and are rebuilt lazily / in build_intel_grids.
    sim.entity_registry().invalidate_unit_indexes();
}

// ---------------------------------------------------- Projectile, Prop, Shield

void StateIO::save(StateWriter& w, const Projectile& p) {
    save(w, static_cast<const Entity&>(p));
    w.tag("PROJ");
    w.size(p.shooters.size());
    for (const EntityId unit : p.shooters) {
        w.id(unit);
    }
    w.vec3(p.velocity);
    w.id(p.target_entity_id);
    w.i32v(p.target_point);
    w.vec3(p.target_position);
    w.b(p.has_target_position);
    w.id(p.launcher_id);
    w.i32v(p.impact_listener_weapon);
    w.id(p.impact_listener_target);
    w.i32v(p.bounce_limit);
    w.i32v(p.ground_hits);
    w.f32v(p.bounce_damping);
    w.b(p.bounce_pending);
    w.vec3(p.bounce_velocity);
    w.f32v(p.damage_amount);
    w.f32v(p.damage_radius);
    w.str(p.damage_type);
    w.b(p.engine_damage);
    w.u32v(p.lifetime_end);
    w.f32v(p.max_speed);
    w.f32v(p.acceleration);
    w.f32v(p.ballistic_accel);
    w.f32v(p.turn_rate);
    w.b(p.tracking);
    w.b(p.lead_target);
    w.f32v(p.max_zig_zag);
    w.f32v(p.zig_zag_freq);
    w.vec3(p.zig_zag_offset);
    w.u32v(p.zig_zag_next_tick);
    w.b(p.keep_last_aim);
    w.f32v(p.detonate_above_height);
    w.f32v(p.detonate_below_height);
    w.f32v(p.detonate_above_override);
    w.f32v(p.detonate_below_override);
    w.b(p.destroy_on_water);
    w.b(p.stay_upright);
    w.b(p.velocity_align);
    w.vec3(p.angular_velocity);
    w.vec3(p.scale_velocity);
    w.b(p.collide_surface);
    w.b(p.collide_entity);
    w.b(p.ignores_ally);
    w.b(p.stay_underwater);
    w.f32v(p.impact_interpolation);
    w.id(p.impact_entity_id);
    w.str(p.impact_kind);
    w.f32v(p.velocity_scale);
    w.f32v(p.pending_velocity_scale);
    w.b(p.in_water);
    // info_: the sim's blueprint info, by blueprint (load_sim_state); launch_position,
    // launch_orientation, launch_tick: the display's, for the frame of its first step
}

void StateIO::load(StateReader& r, Projectile& p) {
    load(r, static_cast<Entity&>(p));
    r.tag("PROJ");
    p.shooters.resize(r.size(8));
    for (EntityId& unit : p.shooters) {
        unit = r.id();
    }
    p.velocity = r.vec3();
    p.target_entity_id = r.id();
    p.target_point = r.i32v();
    p.target_position = r.vec3();
    p.has_target_position = r.b();
    p.launcher_id = r.id();
    p.impact_listener_weapon = r.i32v();
    p.impact_listener_target = r.id();
    p.bounce_limit = r.i32v();
    p.ground_hits = r.i32v();
    p.bounce_damping = r.f32v();
    p.bounce_pending = r.b();
    p.bounce_velocity = r.vec3();
    p.damage_amount = r.f32v();
    p.damage_radius = r.f32v();
    p.damage_type = r.str();
    p.engine_damage = r.b();
    p.lifetime_end = r.u32v();
    p.max_speed = r.f32v();
    p.acceleration = r.f32v();
    p.ballistic_accel = r.f32v();
    p.turn_rate = r.f32v();
    p.tracking = r.b();
    p.lead_target = r.b();
    p.max_zig_zag = r.f32v();
    p.zig_zag_freq = r.f32v();
    p.zig_zag_offset = r.vec3();
    p.zig_zag_next_tick = r.u32v();
    p.keep_last_aim = r.b();
    p.detonate_above_height = r.f32v();
    p.detonate_below_height = r.f32v();
    p.detonate_above_override = r.f32v();
    p.detonate_below_override = r.f32v();
    p.destroy_on_water = r.b();
    p.stay_upright = r.b();
    p.velocity_align = r.b();
    p.angular_velocity = r.vec3();
    p.scale_velocity = r.vec3();
    p.collide_surface = r.b();
    p.collide_entity = r.b();
    p.ignores_ally = r.b();
    p.stay_underwater = r.b();
    p.impact_interpolation = r.f32v();
    p.impact_entity_id = r.id();
    p.impact_kind = r.str();
    p.velocity_scale = r.f32v();
    p.pending_velocity_scale = r.f32v();
    p.in_water = r.b();
}

void StateIO::save(StateWriter& w, const Prop& p) {
    save(w, static_cast<const Entity&>(p));
    w.tag("PROP");
    // untargetable, reclaimable_category, obstructs_building, reclaim_mass_max,
    // reclaim_energy_max: its blueprint's (read_prop_blueprint)
    w.f32v(p.sink_rate);
    w.b(p.fall_motor);
    w.b(p.fall_breaks);
    w.f32v(p.fall_direction);
    w.f32v(p.fall_angle);
    w.f32v(p.fall_speed);
    w.f32v(p.fall_size_x);
    w.size(p.pose.size());
    for (const auto& m : p.pose)
        for (f32 v : m) w.f32v(v);
    w.i32v(p.bounded_priority);
    w.i32v(p.bounded_tick);
    // bounded_handle: SimState's bounded_props_ gives it again
    // in_static_snapshot_, in_dynamic_props_, fall_settled_, fall_settled_ori_:
    // transient WorldSnapshot / falling fixed-point bookkeeping (reset on load)
}

void StateIO::load(StateReader& r, Prop& p) {
    load(r, static_cast<Entity&>(p));
    r.tag("PROP");
    p.sink_rate = r.f32v();
    p.fall_motor = r.b();
    p.fall_breaks = r.b();
    p.fall_direction = r.f32v();
    p.fall_angle = r.f32v();
    p.fall_speed = r.f32v();
    p.fall_size_x = r.f32v();
    p.pose.resize(r.size(64));
    for (auto& m : p.pose)
        for (f32& v : m) v = r.f32v();
    p.bounded_priority = r.i32v();
    p.bounded_tick = r.i32v();
    p.in_static_snapshot_ = false;
    p.in_dynamic_props_ = false;
}

void StateIO::save(StateWriter& w, const Shield& s) {
    save(w, static_cast<const Entity&>(s));
    w.tag("SHLD");
    w.id(s.owner_id);
    w.b(s.is_on);
    w.f32v(s.size);
    w.str(s.shield_type);
}

void StateIO::load(StateReader& r, Shield& s) {
    load(r, static_cast<Entity&>(s));
    r.tag("SHLD");
    s.owner_id = r.id();
    s.is_on = r.b();
    s.size = r.f32v();
    s.shield_type = r.str();
}

} // namespace osc::sim
