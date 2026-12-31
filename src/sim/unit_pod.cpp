#include "map/terrain.hpp"
#include "sim/air_combat.hpp"
#include "sim/army_brain.hpp"
#include "sim/attach_transform.hpp"
#include "sim/build_placement.hpp"
#include "sim/flight_math.hpp"
#include "sim/pose.hpp"
#include "sim/sim_state.hpp"
#include "sim/steering.hpp"
#include "sim/transport_slots.hpp"
#include "sim/unit.hpp"

#include <cmath>
#include <limits>

namespace osc::sim {

namespace {

constexpr f32 kLeadTicks = 10.0f;
constexpr f32 kOnBone = 0.5f;

Unit* live_unit(EntityRegistry& registry, EntityId id) {
    Entity* e = id ? registry.find(id) : nullptr;
    return e && !e->destroyed() && e->is_unit() ? static_cast<Unit*>(e) : nullptr;
}

Entity* focus_of(const Unit& unit, EntityRegistry& registry) {
    const EntityId id = unit.focus_id() ? unit.focus_id() : unit.focus_entity_id();
    Entity* e = id ? registry.find(id) : nullptr;
    return e && !e->destroyed() ? e : nullptr;
}

/// TransportGetAttachBonePosition.
Vector3 attach_bone_position(const Unit& host, i32 bone) {
    const Vector3 turned =
        mult_quad_vec(host.orientation(), unit_bone_local_transform(host, bone).position);
    const Vector3& at = host.position();
    return {at.x + turned.x, at.y + turned.y, at.z + turned.z};
}

/// TransportGetAttachFacing.
Vector3 attach_facing(const Unit& host, i32 bone) {
    Vector3 ahead =
        mult_quad_vec(unit_bone_local_transform(host, bone).rotation, {0.0f, 0.0f, 1.0f});
    ahead.y = 0.0f;
    return normalized_moho(mult_quad_vec(host.orientation(), ahead));
}

} // namespace

bool Unit::is_pod() const {
    static const CategoryName kPod{"POD"};
    static const CategoryName kStation{"STATIONASSISTPOD"};
    return has_category(kPod) || has_category(kStation);
}

const UnitCommand* Unit::pod_assist_order() const {
    for (const UnitCommand& c : command_queue_) {
        if (!c.from_guard) {
            return c.type == CommandType::AssistCommander && c.begun ? &c : nullptr;
        }
    }
    return nullptr;
}

void Unit::begin_pod_assist(UnitCommand& cmd, SimContext& ctx) {
    static const CategoryName kStaging{"PODSTAGINGPLATFORM"};
    set_unit_state(UnitState::AssistingCommander, true);
    const Unit* creator = live_unit(ctx.registry, creator_id());
    cmd.assigned_id =
        creator && creator->has_category(kStaging) ? creator->entity_id() : EntityId();
    cmd.pod_phase = PodPhase::Waiting;
    cmd.task_wait = 0;
}

OrderStep Unit::order_pod_assist(UnitCommand& cmd, SimContext& ctx) {
    if (waits_out_task(cmd)) {
        return OrderStep::Hold;
    }
    const u32 order_id = cmd.command_id;
    const auto end = [&] {
        end_pod_assist(cmd.assigned_id, ctx);
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        finish_order(cmd, order_id);
        return OrderStep::Next;
    };
    const auto handed_out = [&] {
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        const UnitCommand* still = pod_assist_order();
        if (still != &cmd || still->command_id != order_id) {
            return OrderStep::Next;
        }
        cmd.task_wait = 0;
        return OrderStep::Hold;
    };
    if (is_dying()) {
        return end();
    }
    Unit* host = nullptr;
    if (is_mobile()) {
        host = live_unit(ctx.registry, cmd.assigned_id);
        if (!host || host->is_dying() || !host->has_transport_ai()) {
            return end();
        }
    }
    if (command_queue_.size() > 1) {
        return end();
    }
    static const CategoryName kStation{"STATIONASSISTPOD"};
    if (has_category(kStation)) {
        if (!is_mobile()) {
            (void)pod_nearby_assist(cmd, ctx);
            return handed_out();
        }
        if (cmd.pod_phase != PodPhase::Preparing && pod_nearby_assist(cmd, ctx)) {
            return handed_out();
        }
    } else if (cmd.pod_phase != PodPhase::Preparing && pod_focused_assist(cmd, ctx)) {
        return handed_out();
    }
    if (!host) {
        return end();
    }
    switch (cmd.pod_phase) {
    case PodPhase::Preparing:
        cmd.pod_phase = PodPhase::Waiting;
        cmd.task_wait = 2;
        return OrderStep::Hold;
    case PodPhase::Waiting: {
        TransportSlots* slots = host->transport_slots();
        if (!air_class_ || !slots ||
            !slots->assign(entity_id(), transport_class_, transport_attach_bone())) {
            cmd.assigned_id = EntityId();
            return end();
        }
        cmd.pod_phase = PodPhase::Starting;
        [[fallthrough]];
    }
    case PodPhase::Starting: {
        const TransportSlots* slots = host->built_transport_slots();
        const TransportSlots::Slot* slot = slots ? slots->slot_of(entity_id()) : nullptr;
        const Vector3 bone = slot ? attach_bone_position(*host, slot->bone) : Vector3{};
        const Vector3& v = velocity_now(*host);
        const Vector3 lead{bone.x + v.x * kLeadTicks, bone.y + v.y * kLeadTicks,
                           bone.z + v.z * kLeadTicks};
        if (can_fly()) {
            set_unit_state(UnitState::MovingDown, false);
            set_unit_state(UnitState::MovingUp, false);
        }
        set_course({.kind = AirCourse::Kind::Dock,
                    .at = lead,
                    .altitude = bone.y,
                    .facing = slot ? attach_facing(*host, slot->bone) : Vector3{}});
        const Vector3& at = position();
        const f32 dx = bone.x - at.x;
        const f32 dy = bone.y - at.y;
        const f32 dz = bone.z - at.z;
        const f32 gap = std::sqrt((dz * dz + dy * dy) + dx * dx);
        if (!(kOnBone > gap) && layer_.kind() != UnitLayer::Land) {
            cmd.task_wait = 0;
            return OrderStep::Hold;
        }
        cmd.pod_phase = PodPhase::Processing;
        [[fallthrough]];
    }
    case PodPhase::Processing:
        set_course({});
        attach_to_transport(host, ctx.registry, ctx.L);
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        if (!still_heads(cmd, order_id)) {
            return OrderStep::Next;
        }
        set_air_facing({});
        cmd.pod_phase = PodPhase::Complete;
        cmd.task_wait = 0;
        return OrderStep::Hold;
    case PodPhase::Complete: cmd.task_wait = 9; return OrderStep::Hold;
    }
    return OrderStep::Hold;
}

void Unit::end_pod_assist(EntityId assist, SimContext& ctx) {
    pod_assist_kill(assist, ctx);
    set_unit_state(UnitState::AssistingCommander, false);
}

void Unit::pod_assist_kill(EntityId& assist, SimContext& ctx) {
    if (!is_mobile()) {
        return;
    }
    Unit* creator = live_unit(ctx.registry, creator_id());
    if (!creator || creator->is_dying()) {
        if (ctx.sim && !is_dying()) {
            ctx.sim->kill_unit(*this, "");
        }
        if (!in_registry()) {
            return;
        }
    } else if (Unit* host = live_unit(ctx.registry, assist); !host || host->is_dying()) {
        assist = creator->entity_id();
    } else if (transport_id_ == host->entity_id()) {
        host->detach_cargo({entity_id()}, ctx.registry, ctx.L, ctx.terrain);
        if (!in_registry()) {
            return;
        }
    } else if (host->built_transport_slots()) {
        host->transport_slots()->release(entity_id());
    }
    set_course({});
    if (is_air_unit() && !transport_id_) {
        navigator_.set_air_hold(position());
    }
}

bool Unit::pod_focused_assist(UnitCommand& cmd, SimContext& ctx) {
    if (!auto_mode_) {
        return false;
    }
    Unit* host = live_unit(ctx.registry, cmd.assigned_id);
    if (!host) {
        return false;
    }
    if (host->enhances()) {
        pod_dispatch(cmd, CommandType::Repair, host, false, ctx);
        return true;
    }
    Entity* focus = focus_of(*host, ctx.registry);
    if (!focus) {
        return false;
    }
    Unit* work = focus->is_unit() ? static_cast<Unit*>(focus) : nullptr;
    if (work && work->silo_building()) {
        pod_dispatch(cmd, CommandType::Repair, work, true, ctx);
        return true;
    }
    if ((work && host->has_unit_state(UnitState::Repairing)) || host->building_state()) {
        pod_dispatch(cmd, CommandType::Repair, work, false, ctx);
        return true;
    }
    if (host->has_unit_state(UnitState::Reclaiming)) {
        pod_dispatch(cmd, CommandType::Reclaim, focus, false, ctx);
        return true;
    }
    return false;
}

bool Unit::pod_nearby_assist(UnitCommand& cmd, SimContext& ctx) {
    static const CategoryName kStation{"STATIONASSISTPOD"};
    if (!auto_mode_ || !ctx.sim || (has_category(kStation) && get_script_bit(4))) {
        return false;
    }
    const ArmyBrain* brain = ctx.sim->get_army(army());
    const bool whole_map = brain && brain->use_whole_map();
    Unit* best = nullptr;
    f32 best_d2 = std::numeric_limits<f32>::infinity();
    for (Entity* e : units_meeting_sphere(*ctx.sim, position(), guard_scan_radius_)) {
        auto& other = static_cast<Unit&>(*e);
        if (&other == this || other.destroyed() || other.is_dying() ||
            other.has_unit_state(UnitState::BeingReclaimed) ||
            !within_map(*ctx.sim, other.position().x, other.position().z, 1.0f, whole_map) ||
            other.moved_last_tick() ||
            (other.army() != army() && !ctx.sim->is_ally(army(), other.army()))) {
            continue;
        }
        Unit* target = &other;
        if (!other.is_being_built() && other.health() >= other.max_health()) {
            Entity* focus = focus_of(other, ctx.registry);
            if (focus && focus->is_unit()) {
                target = static_cast<Unit*>(focus);
            } else if (!other.enhances() && !other.silo_building()) {
                continue;
            }
        }
        const f32 dx = position().x - target->position().x;
        const f32 dy = position().y - target->position().y;
        const f32 dz = position().z - target->position().z;
        const f32 d2 = dx * dx + dy * dy + dz * dz;
        if (d2 < best_d2) {
            best_d2 = d2;
            best = target;
        }
    }
    if (!best) {
        return false;
    }
    if (best->silo_building()) {
        pod_dispatch(cmd, CommandType::Repair, best, true, ctx);
    } else if (best->has_unit_state(UnitState::BeingReclaimed)) {
        pod_dispatch(cmd, CommandType::Reclaim, best, false, ctx);
    } else {
        pod_dispatch(cmd, CommandType::Repair, best, false, ctx);
    }
    return true;
}

void Unit::pod_dispatch(UnitCommand& cmd, CommandType type, Entity* target, bool silo,
                        SimContext& ctx) {
    const u32 order_id = cmd.command_id;
    const EntityId target_id = target ? target->entity_id() : EntityId();
    pod_assist_kill(cmd.assigned_id, ctx);
    const UnitCommand* still = pod_assist_order();
    if (order_step_ended() || still != &cmd || still->command_id != order_id) {
        return;
    }
    cmd.pod_phase = PodPhase::Preparing;
    target = target_id ? ctx.registry.find(target_id) : nullptr;
    if (target && target->destroyed()) {
        target = nullptr;
    }
    UnitCommand task;
    task.type = type;
    task.command_id = cmd.command_id;
    task.from_guard = true;
    task.silo_assist = silo;
    if (target) {
        task.target_id = target->entity_id();
        task.target_pos = target->position();
    }
    // DispatchReclaimTask's CAiTarget::UpdateTarget
    if (type == CommandType::Reclaim && target && target->is_unit()) {
        (void)static_cast<const Unit*>(target)->pick_target_point(ctx.registry.sim_random());
    }
    command_queue_.push_front(std::move(task));
    if (type == CommandType::Repair && target && target->is_unit()) {
        inherit_work(*static_cast<Unit*>(target), ctx.L);
    }
}

void Unit::dock_step(const AirCourse& course, f64 dt, SimContext& ctx) {
    SimState& sim = *ctx.sim;
    const Vector3 target = sim.keep_motion_target(course.at, army());
    const Vector3 pos = pending_position();
    const f32 dx = target.x - pos.x;
    const f32 dz = target.z - pos.z;
    const f32 dist = std::sqrt(dx * dx + dz * dz);
    // CUnitMotion::SetTarget
    Vector3 facing = course.facing;
    if (wm3_normalize(facing) == 0.0f) {
        if (dist > start_turn_distance_) {
            set_air_facing({dx / dist, 0.0f, dz / dist});
        }
    } else {
        set_air_facing(facing);
    }
    AirMove move;
    move.target = target;
    move.elevation = elevation_target_;
    if (!(dist > start_turn_distance_)) {
        set_unit_state(UnitState::MovingDown, true);
        const f32 floor = air_floor(ctx.terrain, pos.x, pos.z);
        move.elevation = course.altitude - floor;
        move.landing = true;
        move.held = true;
        if (dist < 0.5f &&
            ((pos.y - floor) - move.elevation < 0.1f || layer_.kind() == UnitLayer::Land)) {
            (void)track_lift_ground(ctx.terrain, dist, sim.tick_count(), static_cast<f32>(dt),
                                    true);
            set_unit_state(UnitState::MovingUp, false);
            set_unit_state(UnitState::MovingDown, false);
            if (layer_.kind() != UnitLayer::Land) {
                set_layer_with_callback("Land", ctx.L);
                if (!in_registry()) {
                    return;
                }
            }
            set_vert_event("Bottom", ctx.L);
            current_airspeed_ = 0.0f;
            rest_air_body();
            return;
        }
    } else {
        set_unit_state(UnitState::MovingUp, false);
        set_unit_state(UnitState::MovingDown, false);
    }
    fly_air_move(*this, move, &sim, ctx.terrain, static_cast<f32>(dt));
    if (has_unit_state(UnitState::MovingDown)) {
        set_vert_event("Down", ctx.L);
    } else if (vert_event_ != VertEvent::Hover) {
        set_vert_event("Top", ctx.L);
    }
}

} // namespace osc::sim
