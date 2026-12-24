// What a patrol takes on along its route, as Moho's CUnitPatrolTask does
// (faf-re): FindTarget, EvaluatePatrolReclaimAttack, RecomputePatrolSearchBox.

#include "sim/unit.hpp"

#include "sim/army_brain.hpp"
#include "sim/category_set.hpp"
#include "sim/entity_registry.hpp"
#include "sim/prop.hpp"
#include "sim/sim_state.hpp"
#include "sim/weapon.hpp"

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

namespace osc::sim {

namespace {

/// Moho's RecomputePatrolSearchBox.
struct PatrolBox {
    Vector3 center;
    f32 along_x = 0;
    f32 along_z = 1;
    f32 half_width = 0;
    f32 half_length = 0;

    bool contains(const Vector3& p) const {
        const f32 dx = p.x - center.x;
        const f32 dz = p.z - center.z;
        return std::fabs(dx * along_z - dz * along_x) <= half_width &&
               std::fabs(dx * along_x + dz * along_z) <= half_length &&
               std::fabs(p.y - center.y) <= 100.0f;
    }

    /// Each live entity in the box's bounds (the units alone if
    /// `units_only`), in no fixed order.
    template <typename F>
    void for_each(const EntityRegistry& registry, bool units_only, F&& fn) const {
        const f32 reach_x = std::fabs(along_z) * half_width + std::fabs(along_x) * half_length;
        const f32 reach_z = std::fabs(along_x) * half_width + std::fabs(along_z) * half_length;
        registry.for_each_in_rect(center.x - reach_x, center.z - reach_z, center.x + reach_x,
                                  center.z + reach_z, units_only, std::forward<F>(fn));
    }
    /// Within its bounds, the rectangle about it, as EntityRegistry::units_in_rect tests a unit.
    bool in_bounds(const Vector3& p) const {
        const f32 reach_x = std::fabs(along_z) * half_width + std::fabs(along_x) * half_length;
        const f32 reach_z = std::fabs(along_x) * half_width + std::fabs(along_z) * half_length;
        return p.x >= center.x - reach_x && p.x <= center.x + reach_x &&
               p.z >= center.z - reach_z && p.z <= center.z + reach_z;
    }
};

PatrolBox patrol_box(const Unit& unit, const UnitCommand& leg) {
    // The box runs to the leg from the queue's tail when that is another
    // patrol point, else from where the leg began. Moho reads only the tail,
    // whatever the leg: an attack-move with a patrol queued after it measures
    // from that patrol's point too (faf-re RecomputePatrolSearchBox).
    const auto& queue = unit.command_queue();
    const UnitCommand& last = queue.back();
    const Vector3 to = order_position(leg);
    const Vector3 from =
        &last != &leg && last.type == CommandType::Patrol ? order_position(last) : leg.patrol_from;
    PatrolBox box;
    const f32 dx = to.x - from.x;
    const f32 dz = to.z - from.z;
    const f32 length = std::sqrt(dx * dx + dz * dz);
    if (length >= 0.001f) {
        box.along_x = dx / length;
        box.along_z = dz / length;
    }
    box.center = {(to.x + from.x) * 0.5f, from.y, (to.z + from.z) * 0.5f};
    box.half_width = unit.guard_scan_radius();
    box.half_length = unit.guard_scan_radius() + length * 0.5f;
    return box;
}

bool off_map(const SimState& sim, const Vector3& p, f32 margin) {
    return sim.has_playable_rect() &&
           (p.x < sim.playable_x0() + margin || p.x > sim.playable_x1() - margin ||
            p.z < sim.playable_z0() + margin || p.z > sim.playable_z1() - margin);
}

bool nearly_full(const ResourceState& r) {
    return r.stored > r.max_storage * 0.75;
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
    static const CategoryName kReclaim{"RECLAIM"};
    static const CategoryName kReclaimable{"RECLAIMABLE"};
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
        const u32 enemy_mask = sim.enemy_army_mask(own_army);
        const f32 radius = guard_scan_radius();
        Entity* best = nullptr;
        if (is_patrol) {
            best = best_near_enemy(cmd, *weapon, sim, registry);
        } else {
            thread_local std::vector<Entity*> candidates;
            const auto keep = [&](const Entity& e) {
                return weapon->passes_enemy_filters(*this, static_cast<const Unit&>(e), &sim,
                                                    registry);
            };
            registry.units_in_radius_for_armies_into(position().x, position().z, radius, enemy_mask,
                                                     /*include_overflow=*/true, candidates, keep);
            best =
                weapon->find_best_enemy_filtered(*this, candidates, radius, false, &sim, registry);
        }
        out.has_enemy_scan = true;
        out.weapon_digest = weapon->query_digest();
        out.assumed_current_target = weapon->target_entity_id;
        out.best_id = best ? best->entity_id() : EntityId{};
    }

    if (can_work_scan && !out.best_id) {
        const ArmyBrain* brain = sim.army_at(static_cast<size_t>(own_army));
        const bool energy_full = brain && nearly_full(brain->economy().energy);
        const bool mass_full = brain && nearly_full(brain->economy().mass);
        const bool reclaims = has_category(kReclaim);
        const PatrolBox box = patrol_box(*this, cmd);
        Entity* best = nullptr;
        f32 best_dist2 = 0.0f;
        box.for_each(registry, !reclaims, [&](Entity& entity) {
            Entity* e = &entity;
            const EntityId id = e->entity_id();
            if (!box.contains(e->position())) return;
            f32 weight = 1.0f;
            if (!e->is_unit() || static_cast<const Unit&>(*e).is_dying()) {
                if (!e->is_prop() || !reclaims) return;
                const auto& prop = static_cast<const Prop&>(*e);
                if (!prop.reclaimable_category) return;
                if ((energy_full || mass_full) && (energy_full || prop.reclaim_energy_max <= 0) &&
                    (mass_full || prop.reclaim_mass_max <= 0)) {
                    return;
                }
                const auto& claimed = cmd.patrol_claimed;
                if (std::find(claimed.begin(), claimed.end(), id) != claimed.end()) return;
            } else {
                const auto& other = static_cast<const Unit&>(*e);
                if (&other == this || other.velocity().x != 0 || other.velocity().y != 0 ||
                    other.velocity().z != 0 || other.is_air_unit() ||
                    sim.is_neutral(own_army, other.army())) {
                    return;
                }
                if (sim.is_enemy(own_army, other.army())) {
                    if (!other.has_category(kReclaimable)) return;
                    weight = 0.5f;
                } else {
                    if (!energy_full || !mass_full || !other.worth_repairing() ||
                        other.has_unit_state(UnitState::BeingReclaimed)) {
                        return;
                    }
                    weight = 2.0f;
                }
            }
            if (off_map(sim, e->position(), 1.0f) || sim.outside_no_rush(own_army, e->position())) {
                return;
            }
            const f32 dx = position().x - e->position().x;
            const f32 dy = position().y - e->position().y;
            const f32 dz = position().z - e->position().z;
            const f32 dist2 = (dx * dx + dy * dy + dz * dz) * weight;
            if (!best || dist2 < best_dist2 || (dist2 == best_dist2 && id < best->entity_id())) {
                best = e;
                best_dist2 = dist2;
            }
        });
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

Entity* Unit::best_near_enemy(const UnitCommand& cmd, const Weapon& weapon, const SimState& sim,
                              const EntityRegistry& registry) const {
    if (!near_enemies_) {
        return nullptr;
    }
    // The box runs the whole leg, often across the map, but find_best_enemy takes no unit
    // farther than the scan radius from this one.
    const PatrolBox box = patrol_box(*this, cmd);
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
            (side < 32 && ((enemy_mask >> side) & 1u) == 0) || !box.in_bounds(enemy.position()) ||
            !box.contains(enemy.position()) ||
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
        weapon->target_entity_id == plan->entry->assumed_current_target &&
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
    static const CategoryName kReclaim{"RECLAIM"};
    static const CategoryName kReclaimable{"RECLAIMABLE"};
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
    const bool reclaims = has_category(kReclaim);
    const PatrolBox box = patrol_box(*this, cmd);
    // The nearest (weighted), ties to the lowest id: Moho's walk in id order
    // keeps the first nearest. The box's entities come in any order, with no
    // list made of them (a long leg's box holds thousands of props); one
    // that reclaims nothing needs only the units.
    Entity* best = nullptr;
    f32 best_dist2 = 0;
    box.for_each(ctx.registry, !reclaims, [&](Entity& entity) {
        Entity* e = &entity;
        const EntityId id = e->entity_id();
        if (!box.contains(e->position())) {
            return;
        }
        f32 weight = 1.0f;
        if (!e->is_unit() || static_cast<const Unit&>(*e).is_dying()) {
            if (!e->is_prop() || !reclaims) {
                return;
            }
            const auto& prop = static_cast<const Prop&>(*e);
            if (!prop.reclaimable_category) {
                return;
            }
            if ((energy_full || mass_full) && (energy_full || prop.reclaim_energy_max <= 0) &&
                (mass_full || prop.reclaim_mass_max <= 0)) {
                return;
            }
            const auto& claimed = cmd.patrol_claimed;
            if (std::find(claimed.begin(), claimed.end(), id) != claimed.end()) {
                return;
            }
        } else {
            const auto& other = static_cast<const Unit&>(*e);
            if (&other == this || other.velocity().x != 0 || other.velocity().y != 0 ||
                other.velocity().z != 0 || other.is_air_unit() ||
                sim->is_neutral(army(), other.army())) {
                return;
            }
            if (sim->is_enemy(army(), other.army())) {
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
        if (off_map(*sim, e->position(), 1.0f) || sim->outside_no_rush(army(), e->position())) {
            return;
        }
        const f32 dx = position().x - e->position().x;
        const f32 dy = position().y - e->position().y;
        const f32 dz = position().z - e->position().z;
        const f32 dist2 = (dx * dx + dy * dy + dz * dz) * weight;
        if (!best || dist2 < best_dist2 || (dist2 == best_dist2 && id < best->entity_id())) {
            best = e;
            best_dist2 = dist2;
        }
    });
    return best;
}

} // namespace osc::sim
