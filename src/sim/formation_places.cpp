// Moho's CUnitCommand and CAiFormationInstance: the formation a group order's units share.

#include "map/terrain.hpp"
#include "sim/occupancy.hpp"
#include "sim/sim_state.hpp"
#include "sim/unit.hpp"
#include "sim/unit_blocking.hpp"

extern "C" {
#include <lua.h>
}

#include <algorithm>
#include <cmath>

namespace osc::sim {

namespace {

using Holders = EntityRegistry::CommandHolderSet;

std::vector<EntityId> live_holders(const Holders* holders) {
    std::vector<EntityId> out;
    if (holders) {
        for (const Holders::Entry& entry : holders->entries) {
            if (!entry.unit->is_dying()) {
                out.push_back(entry.unit->entity_id());
            }
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool shared(const Holders* holders) {
    size_t live = 0;
    if (holders) {
        for (const Holders::Entry& entry : holders->entries) {
            if (!entry.unit->is_dying() && ++live > 1) {
                return true;
            }
        }
    }
    return false;
}

/// Whether the order after `unit`'s head keeps a place it found taken
/// (IsSpeedThroughBusyCommandType)
bool goes_on(const Unit& unit) {
    if (unit.command_queue().size() < 2) {
        return false;
    }
    switch (unit.command_queue()[1].type) {
    case CommandType::Move:
    case CommandType::Attack:
    case CommandType::Patrol:
    case CommandType::Guard: return true;
    default: return false;
    }
}

} // namespace

bool takes_formation(const UnitCommand& cmd) {
    if (cmd.formation.empty()) {
        return false;
    }
    switch (cmd.type) {
    case CommandType::Move:
    case CommandType::AggressiveMove: return true;
    case CommandType::Patrol: return cmd.form_move;
    case CommandType::Attack:
    case CommandType::WaitForFerry: return true;
    case CommandType::Guard: return !cmd.target_id;
    default: return false;
    }
}

const Vector3& order_position(const UnitCommand& cmd) {
    return cmd.goal_prepared && !cmd.formation.empty() ? cmd.prepared_goal : cmd.target_pos;
}

void SimState::lay_out(Formation& formation) {
    formation.offsets.clear();
    formation.weights.clear();
    formation.places.clear();
    formation.taken.clear();
    formation.groups.clear();
    formation.pace = 0;
    std::vector<FormationMember> members;
    for (const EntityId id : formation.units) {
        const Entity* e = entity_registry_.find(id);
        if (!e || e->destroyed() || !e->is_unit() || e->lua_table_ref() < 0) {
            continue;
        }
        const auto& u = static_cast<const Unit&>(*e);
        if (!u.is_mobile() || u.is_dying() || u.is_being_built()) {
            continue;
        }
        const bool air = u.can_fly();
        members.push_back({id, u.army(), u.position(), u.orientation(),
                           formation_size(u.footprint(), air), air, u.blueprint_id()});
        if (!u.is_air_unit() && u.effective_speed() > 0) {
            formation.pace = formation.pace > 0 ? std::min(formation.pace, u.effective_speed())
                                                : u.effective_speed();
        }
    }
    const FormationPlan plan = plan_formation(
        L_, members,
        [&](lua_State* L, const FormationMember& m) {
            const Entity* e = entity_registry_.find(m.id);
            if (e) {
                lua_rawgeti(L, LUA_REGISTRYINDEX, e->lua_table_ref());
            } else {
                lua_pushnil(L);
            }
        },
        formation.script, formation.facing, formation.max_size);
    for (const FormationSlot& slot : plan.slots) {
        formation.offsets[slot.unit_id] = {slot.x, slot.z};
        formation.weights[slot.unit_id] = slot.weight;
    }
    formation.groups = plan.groups;
    for (const EntityId id : plan.left_over) {
        std::erase(formation.units, id);
    }
}

void SimState::join_formation(const Unit& unit, const UnitCommand& cmd) {
    if (!L_ || !takes_formation(cmd)) {
        return;
    }
    const Holders* holders = entity_registry_.command_holders(cmd.command_id);
    if (!shared(holders)) {
        return;
    }
    const std::optional<f32> facing = cmd.has_facing ? std::optional(cmd.facing) : std::nullopt;
    auto it = formations_.find(cmd.command_id);
    if (it != formations_.end() &&
        (it->second.script != cmd.formation || it->second.facing != facing)) {
        formations_.erase(it);
        it = formations_.end();
    }
    if (it == formations_.end()) {
        Formation& made = formations_[cmd.command_id];
        made.script = cmd.formation;
        made.facing = facing;
        made.x = cmd.target_pos.x;
        made.z = cmd.target_pos.z;
        made.units = live_holders(holders);
        lay_out(made);
        return;
    }
    // A unit it has none for, which it lays out anew for (AddUnit)
    Formation& formation = it->second;
    auto& units = formation.units;
    if (std::find(units.begin(), units.end(), unit.entity_id()) == units.end()) {
        const std::vector<EntityId> live = live_holders(holders);
        std::erase_if(
            units, [&](EntityId id) { return !std::binary_search(live.begin(), live.end(), id); });
        units.push_back(unit.entity_id());
        lay_out(formation);
    }
}

const Formation* SimState::formation_of(const UnitCommand& cmd) const {
    const auto it = formations_.find(cmd.command_id);
    return it != formations_.end() && !cmd.formation.empty() &&
                   shared(entity_registry_.command_holders(cmd.command_id))
               ? &it->second
               : nullptr;
}

i32 SimState::formation_priority(const Unit& unit) const {
    const auto& queue = unit.command_queue();
    const auto head = std::find_if(queue.begin(), queue.end(), [](const UnitCommand& c) {
        return !c.from_patrol && !c.from_guard;
    });
    const Formation* formation = head != queue.end() ? formation_of(*head) : nullptr;
    if (!formation) {
        return 1;
    }
    const auto weight = formation->weights.find(unit.entity_id());
    if (weight == formation->weights.end() || weight->second <= 0.0f) {
        return 1;
    }
    return std::max(1, 10 * static_cast<i32>(weight->second));
}

std::optional<Vector3> SimState::formation_place(const Unit& unit, const UnitCommand& cmd,
                                                 bool under_way) {
    if (!formation_of(cmd)) {
        return std::nullopt;
    }
    const std::array<f32, 2> at =
        *formation_spot(unit, cmd, cmd.target_pos.x, cmd.target_pos.z, under_way);
    const OccupancyRect cell = footprint_rect(unit.footprint(), at[0], at[1]);
    Vector3 place{static_cast<f32>(cell.x0 + cell.x1) * 0.5f, cmd.target_pos.y,
                  static_cast<f32>(cell.z0 + cell.z1) * 0.5f};
    if (terrain_) {
        place.y = terrain_->get_surface_height(place.x, place.z);
    }
    return place;
}

std::optional<std::array<f32, 2>> SimState::formation_spot(const Unit& unit, const UnitCommand& cmd,
                                                           f32 x, f32 z, bool under_way) {
    const auto it = formations_.find(cmd.command_id);
    if (it == formations_.end()) {
        return std::nullopt;
    }
    centre_formation(cmd, x, z);
    Formation& formation = it->second;
    std::array<f32, 2> at{unit.position().x, unit.position().z};
    const EntityId id = unit.entity_id();
    if (const auto kept = formation.places.find(id); kept != formation.places.end()) {
        at = kept->second;
    } else if (const auto offset = formation.offsets.find(id); offset != formation.offsets.end()) {
        at = formation_free_place(
            formation, unit, cmd,
            {formation.x + offset->second[0], formation.z + offset->second[1]}, under_way);
        formation.places[id] = at;
    }
    return at;
}

void SimState::centre_formation(const UnitCommand& cmd, f32 x, f32 z) {
    const auto it = formations_.find(cmd.command_id);
    if (it == formations_.end() || std::isnan(x) || std::isnan(z)) {
        return;
    }
    Formation& formation = it->second;
    if (formation.x != x || formation.z != z) {
        formation.x = x;
        formation.z = z;
        formation.places.clear();
        formation.taken.clear();
    }
}

EntityId SimState::formation_leader(const Unit& unit, const UnitCommand& cmd) const {
    const auto it = formations_.find(cmd.command_id);
    if (it == formations_.end()) {
        return {};
    }
    const std::vector<FormationGroup>& groups = it->second.groups;
    const auto own = std::find_if(groups.begin(), groups.end(), [&](const FormationGroup& g) {
        return std::find(g.units.begin(), g.units.end(), unit.entity_id()) != g.units.end();
    });
    if (own == groups.end()) {
        return {};
    }
    const FormationGroup* led = &*own;
    if (own->air) {
        for (const FormationGroup& g : groups) {
            if (!g.air && !(own->x - own->extent_x > g.extent_x + g.x) &&
                !(g.x - g.extent_x > own->extent_x + own->x) &&
                !(own->z - own->extent_z > g.extent_z + g.z) &&
                !(g.z - g.extent_z > own->extent_z + own->z)) {
                led = &g;
                break;
            }
        }
    }
    for (auto u = led->units.rbegin(); u != led->units.rend(); ++u) {
        const Entity* e = entity_registry_.find(*u);
        if (!e || e->destroyed() || !e->is_unit()) {
            continue;
        }
        const auto& holder = static_cast<const Unit&>(*e);
        const auto& queue = holder.command_queue();
        if (!holder.is_dying() &&
            std::any_of(queue.begin(), queue.end(),
                        [&](const UnitCommand& c) { return c.command_id == cmd.command_id; })) {
            return *u;
        }
    }
    return {};
}

/// CAiFormationInstance::FindSlotFor
std::array<f32, 2> SimState::formation_free_place(Formation& formation, const Unit& unit,
                                                  const UnitCommand& cmd, std::array<f32, 2> at,
                                                  bool under_way) {
    if (unit.can_fly() || !terrain_) {
        return at;
    }
    const blueprints::Footprint& fp = unit.footprint();
    const i32 size = formation_size(fp, false);
    const OccupancyRect bounds = move_bounds(unit.army());
    const auto free = [&](f32 x, f32 z) {
        if (footprint_fits_at(fp, x, z) == 0) {
            return false;
        }
        const OccupancyRect cell = footprint_rect(fp, x, z);
        if (!can_form_at(*this, unit, cell.x0, cell.z0, under_way ? cmd.command_id : 0)) {
            return false;
        }
        const auto border = static_cast<f32>(size);
        if (x - border < static_cast<f32>(bounds.x0) || z - border < static_cast<f32>(bounds.z0) ||
            x + border > static_cast<f32>(bounds.x1) || z + border > static_cast<f32>(bounds.z1)) {
            return false;
        }
        return std::none_of(formation.taken.begin(), formation.taken.end(),
                            [&](const Formation::Taken& t) {
                                const auto apart = static_cast<f32>(std::max(t.size, size));
                                return apart > std::abs(x - t.x) && apart > std::abs(z - t.z);
                            });
    };
    if (free(at[0], at[1])) {
        formation.taken.push_back({at[0], at[1], size});
        return at;
    }
    i32 looked = 0;
    for (i32 ring = 1; looked < 2000; ++ring) {
        for (i32 dx = -ring; dx <= ring; ++dx) {
            const i32 step = dx == -ring || dx == ring ? 1 : 2 * ring;
            for (i32 dz = -ring; dz <= ring; dz += step) {
                ++looked;
                const f32 x = static_cast<f32>(dx) + at[0];
                const f32 z = static_cast<f32>(dz) + at[1];
                if (free(x, z)) {
                    formation.taken.push_back({x, z, size});
                    return {x, z};
                }
            }
        }
    }
    return goes_on(unit) ? at : std::array<f32, 2>{unit.position().x, unit.position().z};
}

} // namespace osc::sim
