// What a patrol takes on along its route, as Moho's CUnitPatrolTask does
// (faf-re): FindTarget, EvaluatePatrolReclaimAttack, RecomputePatrolSearchBox.

#include "sim/unit.hpp"

#include "map/terrain.hpp"
#include "sim/army_brain.hpp"
#include "sim/category_set.hpp"
#include "sim/collision.hpp"
#include "sim/collision_cells.hpp"
#include "sim/entity_registry.hpp"
#include "sim/flight_math.hpp"
#include "sim/pose.hpp"
#include "sim/prop.hpp"
#include "sim/sim_state.hpp"
#include "sim/weapon.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace osc::sim {

namespace {

/// Moho's RecomputePatrolSearchBox. Its ends are the leg's point and the queue's tail when that
/// is another patrol point, each the centre of the cell CUnitCommand::GetPosition gives
/// (COORDS_ToWorldPos), else where the leg began.
OrientedBox patrol_box(const Unit& unit, const UnitCommand& leg, const SimState& sim) {
    const blueprints::Footprint& fp = unit.footprint();
    const f32 half_x = static_cast<f32>(fp.size_x) * 0.5f;
    const f32 half_z = static_cast<f32>(fp.size_z) * 0.5f;
    const auto cell_centre = [&](const Vector3& at) {
        Vector3 c{static_cast<f32>(static_cast<i32>(std::lrint(at.x - half_x))) + half_x, 0.0f,
                  static_cast<f32>(static_cast<i32>(std::lrint(at.z - half_z))) + half_z};
        if (const map::Terrain* map = sim.terrain()) {
            const bool seabed = (fp.caps & blueprints::occupancy::kSeabed) != 0;
            c.y = seabed || !map->has_water() ? map->get_terrain_height(c.x, c.z)
                                              : map->get_surface_height(c.x, c.z);
        }
        return c;
    };
    const auto& queue = unit.command_queue();
    const UnitCommand& last = queue.back();
    const Vector3 start = cell_centre(order_position(leg));
    const Vector3 end = &last != &leg && last.type == CommandType::Patrol
                            ? cell_centre(order_position(last))
                            : leg.patrol_from;
    Vector3 dir{start.x - end.x, 0.0f, start.z - end.z};
    const f32 length = std::sqrt((dir.z * dir.z + 0.0f * 0.0f) + dir.x * dir.x);
    if (!(0.001f > length)) {
        wm3_normalize(dir);
    } else {
        dir = {0.0f, 0.0f, 1.0f};
    }
    constexpr Quaternion kQuarterTurn{0.0f, 0.70710677f, 0.0f, 0.70710677f};
    OrientedBox box;
    box.centre = {(start.x + end.x) * 0.5f, (end.y * 2.0f) * 0.5f, (start.z + end.z) * 0.5f};
    box.axis[0] = mult_quad_vec(kQuarterTurn, dir);
    box.axis[1] = {0.0f, 1.0f, 0.0f};
    box.axis[2] = dir;
    box.extent[0] = unit.guard_scan_radius();
    box.extent[1] = 100.0f;
    box.extent[2] = unit.guard_scan_radius() + length * 0.5f;
    return box;
}

/// Moho's COGrid::CollectEntitiesInBox for units, and props with `props`.
template <typename F>
void for_each_meeting(const EntityRegistry& registry, const OrientedBox& box, bool props, F&& fn) {
    Vector3 lo;
    Vector3 hi;
    box_bounds(box, lo, hi);
    const auto test = [&](Entity& e) {
        if (e.destroyed() || !e.in_registry()) {
            return;
        }
        Vector3 e_lo;
        Vector3 e_hi;
        if (!e.cached_world_aabb(e_lo, e_hi) || lo.x > e_hi.x || e_lo.x > hi.x || lo.y > e_hi.y ||
            e_lo.y > hi.y || lo.z > e_hi.z || e_lo.z > hi.z) {
            return;
        }
        if (shape_meets_box(e, box)) {
            fn(e);
        }
    };
    registry.collision_cells().for_each_in_rect(CollisionCells::box_rect(lo.x, lo.z, hi.x, hi.z),
                                                true, props, false, test);
}

bool off_map(const SimState& sim, const Vector3& p, f32 margin) {
    return sim.has_playable_rect() &&
           (p.x < sim.playable_x0() + margin || p.x > sim.playable_x1() - margin ||
            p.z < sim.playable_z0() + margin || p.z > sim.playable_z1() - margin);
}

bool nearly_full(const ResourceState& r) {
    return r.stored > r.max_storage * 0.75;
}

/// Moho's CUnitPatrolTask::EvaluatePatrolReclaimAttack.
Entity* patrol_work_pick(const Unit& unit, const UnitCommand& cmd, const SimState& sim,
                         const EntityRegistry& registry, bool energy_full, bool mass_full) {
    static const CategoryName kReclaim{"RECLAIM"};
    static const CategoryName kReclaimable{"RECLAIMABLE"};
    const bool reclaims = unit.has_category(kReclaim);
    const i32 own_army = unit.army();
    const Vector3& at = unit.position();
    Entity* best = nullptr;
    f32 best_dist2 = std::numeric_limits<f32>::infinity();
    for_each_meeting(registry, patrol_box(unit, cmd, sim), reclaims, [&](Entity& e) {
        f32 weight = 1.0f;
        if (!e.is_unit() || static_cast<const Unit&>(e).is_dying()) {
            if (!e.is_prop() || !reclaims) {
                return;
            }
            const auto& prop = static_cast<const Prop&>(e);
            if (!prop.reclaimable_category) {
                return;
            }
            if ((energy_full || mass_full) && (energy_full || prop.reclaim_energy_max <= 0) &&
                (mass_full || prop.reclaim_mass_max <= 0)) {
                return;
            }
            const auto& claimed = cmd.patrol_claimed;
            if (std::find(claimed.begin(), claimed.end(), e.entity_id()) != claimed.end()) {
                return;
            }
        } else {
            const auto& other = static_cast<const Unit&>(e);
            if (&other == &unit || other.velocity().x != 0 || other.velocity().y != 0 ||
                other.velocity().z != 0 || other.is_air_unit() ||
                sim.is_neutral(own_army, other.army())) {
                return;
            }
            if (sim.is_enemy(own_army, other.army())) {
                if (!other.has_category(kReclaimable)) {
                    return;
                }
                weight = 0.5f;
            } else {
                if (!energy_full || !mass_full || !other.worth_repairing() ||
                    other.has_unit_state(UnitState::BeingReclaimed)) {
                    return;
                }
                weight = 2.0f;
            }
        }
        if (off_map(sim, e.position(), 1.0f) || sim.outside_no_rush(own_army, e.position())) {
            return;
        }
        const f32 dx = at.x - e.position().x;
        const f32 dy = at.y - e.position().y;
        const f32 dz = at.z - e.position().z;
        const f32 dist2 = (dx * dx + dy * dy + dz * dz) * weight;
        if (best_dist2 > dist2) {
            best = &e;
            best_dist2 = dist2;
        }
    });
    return best;
}

thread_local const Unit::SpeculativeOrderPlan* g_speculative_order_plan = nullptr;

} // namespace

void Unit::set_speculative_order_plan(const SpeculativeOrderPlan* plan) {
    g_speculative_order_plan = plan;
}

const Unit::SpeculativeOrderPlan* Unit::speculative_order_plan() {
    return g_speculative_order_plan;
}

bool Unit::speculate_order_scan(const EntityRegistry& registry, const SimState& sim,
                                SpeculativeOrderScan& out) const {
    if (destroyed() || is_dying() || is_being_built() || transport_id_ || command_queue_.empty()) {
        return false;
    }
    const UnitCommand& cmd = command_queue_.front();
    if (!cmd.begun || cmd.patrol_scan != 0) {
        return false;
    }
    const bool is_patrol =
        cmd.type == CommandType::Patrol || cmd.type == CommandType::AggressiveMove;
    const bool is_guard = cmd.type == CommandType::Guard && !cmd.guard_returning &&
                          !is_building() && !is_reclaiming() && !is_repairing() && !silo_assist_id_;
    if (!is_patrol && !is_guard) {
        return false;
    }
    const Weapon* weapon = scan_weapon();
    const bool can_enemy_scan = weapon && !(weapon->ignore_if_disabled && !weapon->enabled);
    static const CategoryName kPatrolHelper{"PATROLHELPER"};
    static const CategoryName kCommand{"COMMAND"};
    static const CategoryName kSubcommander{"SUBCOMMANDER"};
    static const CategoryName kSacuBehavior{"SACU_BEHAVIOR"};
    const bool in_formation = cmd.type == CommandType::AggressiveMove && !cmd.formed;
    const bool can_work_scan =
        is_patrol && has_category(kPatrolHelper) &&
        !(in_formation &&
          (has_category(kCommand) || has_category(kSubcommander) || has_category(kSacuBehavior)));
    if (!can_enemy_scan && !can_work_scan) {
        return false;
    }
    const i32 own_army = army();
    if (own_army < 0 || static_cast<size_t>(own_army) >= sim.army_count()) {
        return false;
    }
    out = {};
    out.unit = this;
    out.command_id = cmd.command_id;
    out.owner_epoch = owner_weapon_epoch();
    out.is_patrol = is_patrol;

    if (can_enemy_scan) {
        EntityId best;
        if (is_patrol) {
            const Entity* found = best_near_enemy(cmd, *weapon, sim, registry);
            best = found ? found->entity_id() : EntityId();
        } else {
            best = guard_enemy(*weapon, sim, registry);
        }
        out.has_enemy_scan = true;
        out.weapon_digest = weapon->query_digest();
        out.assumed_current_target = weapon->target_key();
        out.best_id = best;
    }

    if (can_work_scan && !out.best_id) {
        const ArmyBrain* brain = sim.army_at(static_cast<size_t>(own_army));
        const bool energy_full = brain && nearly_full(brain->economy().energy);
        const bool mass_full = brain && nearly_full(brain->economy().mass);
        const Entity* best = patrol_work_pick(*this, cmd, sim, registry, energy_full, mass_full);
        out.has_work_scan = true;
        out.best_work_id = best ? best->entity_id() : EntityId{};
        out.work_energy_full = energy_full;
        out.work_mass_full = mass_full;
        out.work_claimed_size = static_cast<u32>(cmd.patrol_claimed.size());
    }
    return out.has_enemy_scan || out.has_work_scan;
}

const Weapon* Unit::scan_weapon() const {
    for (const auto& w : weapons_) {
        if (w->weapon_index == 0) {
            return w->dummy || w->fire_on_death || w->manual_fire ? nullptr : w.get();
        }
    }
    return nullptr;
}

bool Unit::target_exempt(const Unit& enemy, const EntityRegistry& registry) const {
    // Moho's CAiAttackerImpl::IsTargetExempt: what its own queue reclaims or
    // captures, and what its army's engineers are capturing.
    for (const UnitCommand& c : command_queue_) {
        if ((c.type == CommandType::Reclaim || c.type == CommandType::Capture) &&
            c.target_id == enemy.entity_id()) {
            return true;
        }
    }
    if (!enemy.is_being_captured()) {
        return false;
    }
    static const CategoryName kEngineer{"ENGINEER"};
    for (const Unit* u : registry.captors_of(enemy.entity_id())) {
        if (!u->destroyed() && u->army() == army() && !u->is_dying() &&
            u->capture_target_id() == enemy.entity_id() && u->has_category(kEngineer)) {
            return true;
        }
    }
    return false;
}

bool Unit::passes_over(const Unit& enemy, const SimState* sim,
                       const EntityRegistry& registry) const {
    static const CategoryName kBenign{"BENIGN"};
    if (enemy.has_category(kBenign)) {
        return true;
    }
    const bool air = enemy.is_air_unit();
    if ((enemy.parent_entity_id() && (air || enemy.is_being_built())) ||
        (air && enemy.is_being_built()) || (!air && sim && off_map(*sim, enemy.position(), 0))) {
        return true;
    }
    return target_exempt(enemy, registry);
}

Entity* Unit::best_enemy(const std::vector<Entity*>& candidates, f32 range, SimContext& ctx,
                         bool may_target_checked) {
    if (!ctx.sim || is_being_built()) {
        return nullptr;
    }
    const Weapon* weapon = scan_weapon();
    return weapon ? weapon->find_best_enemy(*this, candidates, range, false, ctx.sim, ctx.registry,
                                            may_target_checked)
                  : nullptr;
}

void Unit::look_about(u32 tick, u32 max_age) {
    if (!is_mobile()) { // it never patrols
        return;
    }
    if (!near_enemies_) {
        near_enemies_ = std::make_unique<NearEnemies>();
    }
    if (tick - near_enemies_->looked_at >= max_age) {
        near_enemies_->looked_at = tick;
        near_enemies_->due = true;
    }
}

void Unit::gather_near_enemies(const SimState& sim, const EntityRegistry& registry) {
    near_enemies_->due = false;
    near_enemies_->ids.clear();
    const i32 own_army = army();
    if (own_army < 0 || static_cast<size_t>(own_army) >= sim.army_count()) {
        return;
    }
    // Moho's Unit::UpdateBlipsInRange (Steam 0x6B36F0): within its GuardScanRadius or the reach of
    // its longest weapon (CAiAttackerImpl::GetMaxWeaponRange), those its army has a blip of
    f32 radius = guard_scan_radius_;
    for (const auto& w : weapons_) {
        if (w->enabled && !w->manual_fire) {
            radius = std::max(radius, w->max_range * std::max(1.0f, w->tracking_radius));
        }
    }
    thread_local std::vector<Entity*> found;
    registry.units_in_radius_for_armies_into(
        position().x, position().z, radius, sim.enemy_army_mask(own_army),
        /*include_overflow=*/true, found, [&](const Entity& e) {
            const auto& enemy = static_cast<const Unit&>(e);
            return !enemy.is_dying() && sim.weapons_know(enemy, static_cast<u32>(own_army));
        });
    near_enemies_->ids.reserve(found.size());
    for (const Entity* e : found) {
        near_enemies_->ids.push_back(e->entity_id());
    }
}

void Unit::jamming_blips_about(const SimState& sim, const EntityRegistry& registry,
                               std::vector<const ReconBlip*>& out) const {
    const i32 own_army = army();
    if (own_army < 0 || static_cast<size_t>(own_army) >= sim.army_count()) {
        return;
    }
    f32 radius = 0.0f;
    if (!registry.faf_exe() ||
        (!command_queue_.empty() && (moho_command_number(command_queue_.front()) & 0x30) != 0)) {
        radius = guard_scan_radius_;
    }
    if (!is_being_built()) {
        for (const auto& w : weapons_) {
            if (w->enabled && !w->manual_fire) {
                radius = std::max({radius, w->max_range, w->max_range * w->tracking_radius});
            }
        }
    }
    const auto viewer = static_cast<u32>(own_army);
    thread_local std::vector<Entity*> jammers;
    registry.units_in_radius_for_armies_into(
        position().x, position().z, radius, sim.enemy_army_mask(own_army),
        /*include_overflow=*/true, jammers, [&](const Entity& e) {
            const auto& enemy = static_cast<const Unit&>(e);
            return !enemy.is_dying() && sim.jams(enemy) && sim.weapons_know(enemy, viewer) &&
                   !sim.outside_no_rush(own_army, enemy.position());
        });
    for (const Entity* e : jammers) {
        sim.jamming_blips(static_cast<const Unit&>(*e), viewer, out);
    }
}

EntityId Unit::guard_enemy(const Weapon& weapon, const SimState& sim,
                           const EntityRegistry& registry) const {
    const auto keep = [&](const Entity& e) {
        return weapon.passes_enemy_filters(*this, static_cast<const Unit&>(e), &sim, registry);
    };
    thread_local std::vector<Entity*> candidates;
    registry.units_in_radius_for_armies_into(position().x, position().z, guard_scan_radius_,
                                             sim.enemy_army_mask(army()),
                                             /*include_overflow=*/true, candidates, keep);
    thread_local std::vector<const ReconBlip*> jammed;
    jammed.clear();
    jamming_blips_about(sim, registry, jammed);
    return weapon
        .find_best_enemy_or_blip(*this, candidates, jammed, guard_scan_radius_, false, &sim,
                                 registry)
        .key();
}

Entity* Unit::best_near_enemy(const UnitCommand& cmd, const Weapon& weapon, const SimState& sim,
                              const EntityRegistry& registry) const {
    if (!near_enemies_) {
        return nullptr;
    }
    // The box runs the whole leg, often across the map, but find_best_enemy takes no unit
    // farther than the scan radius from this one.
    const OrientedBox box = patrol_box(*this, cmd, sim);
    const f32 radius = guard_scan_radius();
    const u32 enemy_mask = sim.enemy_army_mask(army());
    thread_local std::vector<Entity*> candidates;
    candidates.clear();
    for (const EntityId id : near_enemies_->ids) {
        Entity* const e = registry.find(id);
        if (!e || e->destroyed() || !e->is_unit()) {
            continue;
        }
        const auto& enemy = static_cast<const Unit&>(*e);
        const f32 dx = enemy.position().x - position().x;
        const f32 dz = enemy.position().z - position().z;
        const auto side = static_cast<u32>(enemy.army());
        if (enemy.is_dying() || dx * dx + dz * dz > radius * radius ||
            (side < 32 && ((enemy_mask >> side) & 1u) == 0) || !shape_meets_box(enemy, box) ||
            !weapon.passes_enemy_filters(*this, enemy, &sim, registry)) {
            continue;
        }
        candidates.push_back(e);
    }
    return weapon.find_best_enemy_filtered(*this, candidates, radius, false, &sim, registry);
}

Entity* Unit::find_patrol_target(const UnitCommand& cmd, SimContext& ctx) {
    if (!ctx.sim || is_being_built()) return nullptr;
    const Weapon* weapon = scan_weapon();
    if (!weapon) return nullptr;
    const i32 own_army = army();
    if (own_army < 0 || static_cast<size_t>(own_army) >= ctx.sim->army_count() ||
        (weapon->ignore_if_disabled && !weapon->enabled)) {
        return nullptr;
    }
    if (const SpeculativeOrderPlan* plan = g_speculative_order_plan;
        plan && plan->entry && plan->world_epoch &&
        *plan->world_epoch == plan->snapshot_world_epoch && plan->entry->unit == this &&
        plan->entry->has_enemy_scan && plan->entry->is_patrol &&
        plan->entry->command_id == cmd.command_id &&
        owner_weapon_epoch() == plan->entry->owner_epoch &&
        weapon->target_key() == plan->entry->assumed_current_target &&
        weapon->query_digest() == plan->entry->weapon_digest) {
        return plan->entry->best_id ? ctx.registry.find(plan->entry->best_id) : nullptr;
    }
    return best_near_enemy(cmd, *weapon, *ctx.sim, ctx.registry);
}

Entity* Unit::find_patrol_work(const UnitCommand& cmd, SimContext& ctx) {
    static const CategoryName kPatrolHelper{"PATROLHELPER"};
    static const CategoryName kCommand{"COMMAND"};
    static const CategoryName kSubcommander{"SUBCOMMANDER"};
    // FAF's exe names it SACU_BEHAVIOR (FA-Binary-Patches hooks/CategoryRenames.cpp).
    static const CategoryName kSacuBehavior{"SACU_BEHAVIOR"};
    const SimState* sim = ctx.sim;
    if (!sim || !has_category(kPatrolHelper)) {
        return nullptr;
    }
    // In formation, as Moho makes a plain attack-move's patrol task and not a formation's,
    // a commander or support commander leaves the helping to the others.
    const bool in_formation = cmd.type == CommandType::AggressiveMove && !cmd.formed;
    if (in_formation &&
        (has_category(kCommand) || has_category(kSubcommander) || has_category(kSacuBehavior))) {
        return nullptr;
    }
    const ArmyBrain* brain = army() >= 0 ? sim->army_at(static_cast<size_t>(army())) : nullptr;
    const bool energy_full = brain && nearly_full(brain->economy().energy);
    const bool mass_full = brain && nearly_full(brain->economy().mass);
    if (const SpeculativeOrderPlan* plan = g_speculative_order_plan;
        plan && plan->entry && plan->world_epoch && plan->work_epoch &&
        *plan->world_epoch == plan->snapshot_world_epoch &&
        *plan->work_epoch == plan->snapshot_work_epoch && plan->repair_epoch &&
        *plan->repair_epoch == plan->snapshot_repair_epoch && plan->entry->unit == this &&
        plan->entry->has_work_scan && plan->entry->command_id == cmd.command_id &&
        owner_weapon_epoch() == plan->entry->owner_epoch &&
        plan->entry->work_energy_full == energy_full && plan->entry->work_mass_full == mass_full &&
        plan->entry->work_claimed_size == cmd.patrol_claimed.size()) {
        return plan->entry->best_work_id ? ctx.registry.find(plan->entry->best_work_id) : nullptr;
    }
    return patrol_work_pick(*this, cmd, *sim, ctx.registry, energy_full, mass_full);
}

} // namespace osc::sim
